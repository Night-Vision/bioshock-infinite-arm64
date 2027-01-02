/**
 * recomp_runtime.c — Open-addressed hash table mapping i386 VMAs -> ARM64 functions
 *
 * ponytail: simple fixed 524,288-slot power-of-two table (~26% load for 136k functions),
 * zero heap churn. Keeps probe-0 hit rate at ~87% and max linear probe <= 10.
 */
#include "recomp_runtime.h"
#include "recomp_stub_direct.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <pthread.h>

#define RECOMP_TABLE_CAP (1u << 19) /* 524,288 slots */
#define RECOMP_SLOT_SPECIAL     1u
#define RECOMP_SLOT_THUNK_RANGE 2u

typedef struct RecompSlot {
    uint32_t guest_addr;
    uint32_t flags;
    void*    host_fn;
} RecompSlot;

static int bs_is_special_vma(uint32_t vma) {
    switch (vma) {
        case 0x00812644u: case 0x0082c4f2u: case 0x0082c5f2u: case 0x0067e7a6u:
        case 0x00ed2c93u: case 0x00ed6112u: case 0x00ed4f3bu: case 0x0003ebc9u:
        case 0x00126569u: case 0x0063c363u: case 0x000a1062u: case 0x0063c26cu:
        case 0x007fb4e4u: case 0x00801052u: case 0x008006d8u: case 0x0080285au:
        case 0x001470d0u: case 0x00129d60u: case 0x00b1e93au: case 0x00b1e96cu:
        case 0x00b1e97cu: case 0x008df0c1u: case 0x00ae5a84u: case 0x0090f11cu:
            return 1;
        default:
            return 0;
    }
}

static RecompSlot g_table[RECOMP_TABLE_CAP];
static RecompSlot g_x86_table[RECOMP_TABLE_CAP];
#define X86_TLS_CALL_CACHE_CAP 2048u
typedef struct { uint32_t guest_addr; RecompX86Fn fn; } X86TlsCallSlot;
#define BS_X86_BOUND_CACHE_CAP 256u
#define BS_X86_BOUND_EXTRA_CAP 128u
typedef struct {
    X86Cpu*         cpu;
    X86TlsCallSlot* call_cache;
    uint32_t        call_cache_gen;
    uint32_t        _pad;
} X86BoundSlot;
/* First cache line holds slow_flags, table_gen, stack_limit, and bound_extra_count so x86_call()
 * checks all global invariants from a single cache line instead of three separate globals. */
static struct {
    uint32_t        slow_flags;
    uint32_t        table_gen;
    uint32_t        stack_limit;
    uint32_t        bound_extra_count;
    X86BoundSlot    bound_cache[BS_X86_BOUND_CACHE_CAP];
    X86Cpu*         bound_extra[BS_X86_BOUND_EXTRA_CAP];
    X86TlsCallSlot* bound_extra_cache[BS_X86_BOUND_EXTRA_CAP];
} g_x86_hot = { 1u, 1u, 0u, 0u, { { NULL, NULL, 0u, 0u } }, { NULL }, { NULL } };
void* g_recomp_stub_direct[BS_STUB_DIRECT_CAP];

static inline uint32_t hash_addr(uint32_t a) {
    a ^= a >> 16;
    a *= 0x85ebca6bu;
    a ^= a >> 13;
    return a & (RECOMP_TABLE_CAP - 1u);
}

void recomp_register(uint32_t guest_addr, void* host_fn) {
    if (guest_addr == 0 || !host_fn) return;
    int didx = bs_stub_direct_index(guest_addr);
    if (didx >= 0) g_recomp_stub_direct[didx] = host_fn;
    uint32_t idx = hash_addr(guest_addr);
    for (uint32_t probe = 0; probe < RECOMP_TABLE_CAP; probe++) {
        uint32_t s = (idx + probe) & (RECOMP_TABLE_CAP - 1u);
        if (g_table[s].guest_addr == 0 || g_table[s].guest_addr == guest_addr) {
            g_table[s].guest_addr = guest_addr;
            g_table[s].host_fn    = host_fn;
            return;
        }
    }
}

static int recomp_has_thunk(uint32_t guest_addr) {
    if (guest_addr == 0) return 0;
    uint32_t idx = hash_addr(guest_addr);
    for (uint32_t probe = 0; probe < RECOMP_TABLE_CAP; probe++) {
        uint32_t s = (idx + probe) & (RECOMP_TABLE_CAP - 1u);
        if (g_table[s].guest_addr == guest_addr) return 1;
        if (g_table[s].guest_addr == 0) break;
    }
    return 0;
}

void* recomp_lookup_quiet(uint32_t guest_addr) {
    if (__builtin_expect(guest_addr == 0u, 0)) return NULL;
    uint32_t idx = hash_addr(guest_addr);
    for (uint32_t probe = 0u; probe < RECOMP_TABLE_CAP; probe++) {
        uint32_t s = (idx + probe) & (RECOMP_TABLE_CAP - 1u);
        uint32_t k = g_table[s].guest_addr;
        if (__builtin_expect(k == guest_addr, 1)) {
            return g_table[s].host_fn;
        }
        if (k == 0u) break;
    }
    return NULL;
}

void* recomp_lookup(uint32_t guest_addr) {
    void* fn = recomp_lookup_quiet(guest_addr);
    if (!fn && guest_addr != 0u) {
        fprintf(stderr, "[recomp] MISSING target 0x%08x\n", guest_addr);
    }
    return fn;
}

void x86_register(uint32_t guest_addr, RecompX86Fn fn) {
    if (guest_addr == 0 || !fn) return;
    uint32_t flags = 0u;
    if (bs_is_special_vma(guest_addr)) flags |= RECOMP_SLOT_SPECIAL;
    if (bs_stub_direct_index(guest_addr) >= 0) flags |= RECOMP_SLOT_THUNK_RANGE;
    uint32_t idx = hash_addr(guest_addr);
    for (uint32_t probe = 0; probe < RECOMP_TABLE_CAP; probe++) {
        uint32_t s = (idx + probe) & (RECOMP_TABLE_CAP - 1u);
        if (g_x86_table[s].guest_addr == 0 || g_x86_table[s].guest_addr == guest_addr) {
            g_x86_table[s].guest_addr = guest_addr;
            g_x86_table[s].flags      = flags;
            g_x86_table[s].host_fn    = (void*)fn;
            __atomic_fetch_add(&g_x86_hot.table_gen, 1u, __ATOMIC_RELEASE);
            return;
        }
    }
}

static inline RecompX86Fn x86_lookup_inline(uint32_t guest_addr) {
    if (__builtin_expect(guest_addr == 0u, 0)) return NULL;
    uint32_t idx = hash_addr(guest_addr);
    for (uint32_t probe = 0; probe < RECOMP_TABLE_CAP; probe++) {
        uint32_t s = (idx + probe) & (RECOMP_TABLE_CAP - 1u);
        uint32_t k = g_x86_table[s].guest_addr;
        if (__builtin_expect(k == guest_addr, 1)) {
            return (RecompX86Fn)g_x86_table[s].host_fn;
        }
        if (k == 0u) break;
    }
    return NULL;
}

RecompX86Fn x86_lookup(uint32_t guest_addr) {
    return x86_lookup_inline(guest_addr);
}

/* The guest CPU whose x86_call frame is currently on the host stack.  Thunks read it to recover
 * the guest return address (MEM32(cpu->esp)) of the call they are servicing - that is how a
 * bogus/stale free() gets attributed to a guest function. */
__thread X86Cpu* g_x86_current_cpu = NULL;

/* Guest EBP-chain backtrace (not signal context: the stack guard calls it before _exit). */
void bs_guest_backtrace(X86Cpu* cpu) {
    uint32_t ebp = cpu->ebp, esp = cpu->esp;
    fprintf(stderr, "[guest] eip=0x%08x esp=0x%08x ebp=0x%08x\n", cpu->eip, esp, ebp);
    for (int i = 0; i < 16 && ebp >= 0x1000u && (size_t)ebp + 8u <= g_x86_arena.size; i++) {
        uint32_t next = MEM32(ebp);
        uint32_t ret = MEM32(ebp + 4u);
        fprintf(stderr, "[guest]   #%d ebp=0x%08x ret=0x%08x\n", i, ebp, ret);
        if (next <= ebp) break;
        ebp = next;
    }
}

/* Stack sanity guard: a wrapped/underflowed ESP (e.g. 0xfffffff0) is what turns a lifted-body
 * frame bug into an opaque SIGBUS outside the arena.  Detect it at the first call instead and name
 * the callee.  X86_STACK_GUARD=0 disables. */
static void stack_guard_fail(X86Cpu* cpu, uint32_t target_vma) {
    fprintf(stderr, "[x86] STACK VIOLATION callee=0x%08x esp=0x%08x arena=0x%zx stack_top=0x%08x\n",
            target_vma, cpu->esp, (size_t)(uintptr_t)g_x86_arena.base, g_x86_arena.stack_top);
    bs_guest_backtrace(cpu);
    fflush(NULL);
    _exit(137);
}

/* Direct-mapped lock-free bound-CPU cache: slow_flags starts at 1u (uninitialized) and drops
 * to 0u once x86_call_init_env() runs with no diagnostic/audit env vars active. bound_cache[256]
 * gives every active UE3 thread (main, FRenderingThread, PhysX workers, audio, async I/O) a
 * single-load O(1) fast-path check in x86_call() without mutex contention or 4-slot thrashing.
 * bound_extra[128] is the authoritative backing set for rare direct-map collisions and unbind. */
/* g_x86_hot defined near top of file so x86_register() and x86_call() share its hot header. */

static pthread_mutex_t g_x86_bind_mu = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t bs_cpu_cache_slot(const X86Cpu* cpu) {
    uint32_t x = (uint32_t)((uintptr_t)cpu >> 4);
    return (x * 2654435761u) >> 24;
}

static __attribute__((noinline)) X86TlsCallSlot* x86_bound_cache_reset(X86BoundSlot* bs, uint32_t gen) {
    X86TlsCallSlot* tc = bs->call_cache;
    if (tc) {
        memset(tc, 0, X86_TLS_CALL_CACHE_CAP * sizeof(X86TlsCallSlot));
        bs->call_cache_gen = gen;
    }
    return tc;
}

void bs_x86_enable_slow_path(void) {
    __atomic_or_fetch(&g_x86_hot.slow_flags, 2u, __ATOMIC_RELEASE);
}

void bs_x86_bind_thread_cpu(X86Cpu* cpu) {
    if (!cpu) return;
    g_x86_current_cpu = cpu;
    uint32_t slot = bs_cpu_cache_slot(cpu);
    pthread_mutex_lock(&g_x86_bind_mu);
    int extra_idx = -1;
    uint32_t n = g_x86_hot.bound_extra_count;
    for (uint32_t i = 0u; i < n; i++) {
        if (g_x86_hot.bound_extra[i] == cpu) { extra_idx = (int)i; break; }
    }
    if (extra_idx < 0) {
        for (uint32_t i = 0u; i < BS_X86_BOUND_EXTRA_CAP; i++) {
            if (g_x86_hot.bound_extra[i] == NULL) {
                __atomic_store_n(&g_x86_hot.bound_extra[i], cpu, __ATOMIC_RELEASE);
                if (i + 1u > g_x86_hot.bound_extra_count) {
                    __atomic_store_n(&g_x86_hot.bound_extra_count, i + 1u, __ATOMIC_RELEASE);
                }
                extra_idx = (int)i;
                break;
            }
        }
    }
    X86BoundSlot* bs = &g_x86_hot.bound_cache[slot];
    X86Cpu* cur = __atomic_load_n(&bs->cpu, __ATOMIC_RELAXED);
    if (cur == NULL || cur == cpu) {
        X86TlsCallSlot* tc = NULL;
        if (extra_idx >= 0) {
            tc = g_x86_hot.bound_extra_cache[extra_idx];
            if (!tc) {
                tc = (X86TlsCallSlot*)calloc(X86_TLS_CALL_CACHE_CAP, sizeof(X86TlsCallSlot));
                g_x86_hot.bound_extra_cache[extra_idx] = tc;
            }
        }
        if (cur == NULL && tc != NULL) {
            bs->call_cache = tc;
            bs->call_cache_gen = 0u;
            __atomic_store_n(&bs->cpu, cpu, __ATOMIC_RELEASE);
        } else if (cur == cpu && !bs->call_cache && tc) {
            bs->call_cache = tc;
            bs->call_cache_gen = 0u;
        }
    }
    pthread_mutex_unlock(&g_x86_bind_mu);
}

void bs_x86_unbind_thread_cpu(X86Cpu* cpu) {
    if (!cpu) return;
    uint32_t slot = bs_cpu_cache_slot(cpu);
    pthread_mutex_lock(&g_x86_bind_mu);
    uint32_t n = g_x86_hot.bound_extra_count;
    for (uint32_t i = 0u; i < n; i++) {
        if (g_x86_hot.bound_extra[i] == cpu) {
            __atomic_store_n(&g_x86_hot.bound_extra[i], NULL, __ATOMIC_RELEASE);
            break;
        }
    }
    X86BoundSlot* bs = &g_x86_hot.bound_cache[slot];
    if (__atomic_load_n(&bs->cpu, __ATOMIC_RELAXED) == cpu) {
        __atomic_store_n(&bs->cpu, NULL, __ATOMIC_RELEASE);
        bs->call_cache = NULL;
        bs->call_cache_gen = 0u;
    }
    pthread_mutex_unlock(&g_x86_bind_mu);
    if (g_x86_current_cpu == cpu) g_x86_current_cpu = NULL;
}

static inline int bs_is_bound_cpu(const X86Cpu* cpu) {
    if (__atomic_load_n(&g_x86_hot.bound_cache[bs_cpu_cache_slot(cpu)].cpu, __ATOMIC_RELAXED) == cpu) {
        return 1;
    }
    uint32_t n = __atomic_load_n(&g_x86_hot.bound_extra_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0u; i < n; i++) {
        if (cpu == __atomic_load_n(&g_x86_hot.bound_extra[i], __ATOMIC_RELAXED)) return 1;
    }
    return 0;
}

/* Re-entry dispatch: a dynamic intra-function switch ("mov eax,[tbl+idx*4]; add eax,ebx;
 * jmp eax") cannot be resolved at lift time, so the emitted site stores the target in cpu->eip and
 * returns.  The function's own prologue dispatch (switch (eip) -> goto label) consumes it; this loop
 * re-enters the same lifted function until it returns without setting eip.  Loop, not recursion:
 * the native stack stays flat across any number of switch iterations, and the shared guest frame
 * unwinds exactly once (in the final ret). */
/* ---- Atomics (lock xadd / xchg / cmpxchg) ---------------------------------------------- */
static inline uint32_t* atomic_word(uint32_t ea) {
    return (uint32_t*)(void*)(g_x86_arena.base + (uint32_t)ea);
}

uint32_t bs_atomic_xadd(uint32_t ea, uint32_t v) {
    return __atomic_fetch_add(atomic_word(ea), v, __ATOMIC_SEQ_CST);
}

uint32_t bs_atomic_xchg(uint32_t ea, uint32_t v) {
    return __atomic_exchange_n(atomic_word(ea), v, __ATOMIC_SEQ_CST);
}

/* cmpxchg: compares *ea with expected (EAX), stores v if equal; ZF=1 on success, EAX=old value. */
void bs_atomic_cmpxchg(X86Cpu* cpu, uint32_t ea, uint32_t expected, uint32_t v) {
    uint32_t old = expected;
    if (__atomic_compare_exchange_n(atomic_word(ea), &old, v, 0,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        cpu->zf = 1;
    } else {
        cpu->zf = 0;
        cpu->eax = old;
    }
}

/* cmpxchg8b: compares EDX:EAX with *ea; on equal stores ECX:EBX. ZF=1 on success; else EDX:EAX=observed. */
void bs_atomic_cmpxchg8b(X86Cpu* cpu, uint32_t ea) {
    uint64_t* p = (uint64_t*)(void*)(g_x86_arena.base + ea);
    uint64_t expected = ((uint64_t)cpu->edx << 32) | cpu->eax;
    uint64_t desired = ((uint64_t)cpu->ecx << 32) | cpu->ebx;
    if (__atomic_compare_exchange_n(p, &expected, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        cpu->zf = 1;
    } else {
        cpu->zf = 0;
        cpu->eax = (uint32_t)expected;
        cpu->edx = (uint32_t)(expected >> 32);
    }
}

/* Minimal CPUID: leaves 0 (vendor), 1 (features), 7 (extended features). */
void bs_cpuid(X86Cpu* cpu) {
    static const char vendor[13] = "GenuineIntel";
    uint32_t leaf = cpu->eax, sub = cpu->ecx;
    uint32_t a = 0, b = 0, c = 0, d = 0;
    if (leaf == 0) {
        a = 7;
        b = (uint32_t)vendor[0] | ((uint32_t)vendor[1] << 8) | ((uint32_t)vendor[2] << 16) | ((uint32_t)vendor[3] << 24);
        d = (uint32_t)vendor[4] | ((uint32_t)vendor[5] << 8) | ((uint32_t)vendor[6] << 16) | ((uint32_t)vendor[7] << 24);
        c = (uint32_t)vendor[8] | ((uint32_t)vendor[9] << 8) | ((uint32_t)vendor[10] << 16) | ((uint32_t)vendor[11] << 24);
    } else if (leaf == 1) {
        a = 0x000306A9u; /* family/model/stepping: a plausible Penryn-class CPU */
        b = 0x00000800u; /* guest code only checks CLFLUSH size / logical count loosely */
        d = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 8) | (1u << 15) | (1u << 24) | (1u << 25) | (1u << 26);
        c = (1u << 0) | (1u << 1) | (1u << 9) | (1u << 13) | (1u << 19) | (1u << 20) | (1u << 23);
    } else if (leaf == 7 && sub == 0) {
        b = (1u << 0) | (1u << 3) | (1u << 5) | (1u << 9);
    }
    cpu->eax = a; cpu->ebx = b; cpu->ecx = c; cpu->edx = d;
}

/* MXCSR is not emulated (SSE rounding is host default); keep the guest value so that
 * ldmxcsr/stmxcsr pairs stay consistent. ponytail: FTZ/DAZ and rounding-mode changes are dropped;
 * model them only if a game-visible precision bug points here. */
/* x87 control word: only the rounding-control bits are honoured (fistp/fist). */
uint32_t bs_x87_cw(uint32_t cw) { return cw ? cw : 0x037Fu; }
int64_t bs_x87_round(double v, uint32_t cw) {
    switch ((bs_x87_cw(cw) >> 10) & 3u) {
        case 1:  return (int64_t)floor(v);
        case 2:  return (int64_t)ceil(v);
        case 3:  return (int64_t)trunc(v);
        default: return (int64_t)nearbyint(v);
    }
}

static uint32_t g_guest_mxcsr = 0x1F80u;
void bs_set_mxcsr(uint32_t v) { g_guest_mxcsr = v; }
uint32_t bs_get_mxcsr(void) { return g_guest_mxcsr; }

/* ---- P66 BS_UD2=1: dump the guest chain at the shared UD2 assert site ---------------------
 *
 * MEASURED: build/p65_asrt2.log shows
 *   [x86] UNIMPLEMENTED guest pc=0x000524ce esp=0x77fee93c   -> EXIT=140
 * while a wrapper registered at 0x00052481 logged NOTHING. So 0x524ce is a SHARED abort target:
 * several assert helpers jump to it, and the one that fired is first in the stack chain, not
 * the one at 0x52481. The return addresses on the guest stack name it, and the first arguments
 * name the expression -- hence this dump.
 *
 * Inert unless BS_UD2=1, and it does NOT change the trap: x86_unimplemented still _exit(140).
 * Every read is arena-checked; no guest VMA is ever cast to a host pointer. */
#define BS_UD2_PC      0x000524ceu
#define BS_UD2_WORDS   12u
#define BS_UD2_CAP     4u
#define BS_UD2_STRLEN  96u
#define BS_UD2_TEXT_LO 0x00001000u
#define BS_UD2_TEXT_HI 0x01a00000u

/* Printable ASCII only, '?' otherwise -- the same policy as bs_asrt_cstr in thunk_bridge.c. */
static void bs_ud2_cstr(uint32_t vma, char* out) {
    size_t n = 0u, k;
    out[0] = '\0';
    if (vma == 0u) return;
    for (k = 0u; k + 1u < BS_UD2_STRLEN; ++k) {
        const uint64_t p = (uint64_t)vma + (uint64_t)k;
        unsigned ch;
        if (p < BS_UD2_TEXT_LO || p >= (uint64_t)g_x86_arena.size) break;
        ch = (unsigned)MEM8((uint32_t)p);
        if (ch == 0u) break;
        out[n++] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '?';
    }
    out[n] = '\0';
}

static void bs_ud2_dump(X86Cpu* cpu, uint32_t pc) {
    static int s_ud2_on = -1;
    static unsigned s_ud2_count = 0u;
    const uint64_t size = (uint64_t)g_x86_arena.size;
    const uint64_t sp = (uint64_t)cpu->esp;
    unsigned i;
    char s0[BS_UD2_STRLEN], s1[BS_UD2_STRLEN];
    if (s_ud2_on < 0) { const char* e = getenv("BS_UD2"); s_ud2_on = (e && e[0] == '1') ? 1 : 0; }
    if (!s_ud2_on || pc != BS_UD2_PC) return;
    if (s_ud2_count >= BS_UD2_CAP) return;
    ++s_ud2_count;
    fprintf(stderr, "[ud2#] pc=0x%08x esp=0x%08x\n", (unsigned)pc, (unsigned)(uint32_t)sp);
    if (sp < 0x1000u || sp >= size) { fflush(stderr); return; }
    for (i = 0u; i < BS_UD2_WORDS; ++i) {
        const uint64_t p = sp + (uint64_t)i * 4u;
        uint32_t v;
        if (p + 4u > size) break;
        v = MEM32((uint32_t)p);
        fprintf(stderr, "[ud2#]   %u: 0x%08x", i, (unsigned)v);
        if (v >= BS_UD2_TEXT_LO && v < BS_UD2_TEXT_HI && recomp_has_thunk(v)) {
            fprintf(stderr, " -> fn 0x%08x", (unsigned)v);
        }
        fprintf(stderr, "\n");
    }
    /* Name the expression: a0/a1 as passed by the aborting helper. */
    {
        const uint32_t a0 = (sp + 8u <= size) ? MEM32((uint32_t)sp + 4u) : 0u;
        const uint32_t a1 = (sp + 12u <= size) ? MEM32((uint32_t)sp + 8u) : 0u;
        bs_ud2_cstr(a0, s0);
        bs_ud2_cstr(a1, s1);
        fprintf(stderr, "[ud2#] a0=0x%08x \"%s\"\n", (unsigned)a0, s0);
        fprintf(stderr, "[ud2#] a1=0x%08x \"%s\"\n", (unsigned)a1, s1);
    }
    fflush(stderr);
}

void x86_unimplemented(X86Cpu* cpu, uint32_t pc) {
    static uint32_t seen[64];
    static int n = 0;
    for (int i = 0; i < n; i++) {
        if (seen[i] == pc) return;
    }
    if (n < 64) seen[n++] = pc;
    fprintf(stderr, "[x86] UNIMPLEMENTED guest pc=0x%08x esp=0x%08x (trap)\n", pc, cpu->esp);
    bs_ud2_dump(cpu, pc);   /* P66: BS_UD2=1 only; the trap below is unchanged */
    fflush(NULL);
    _exit(140);
}

#define BS_REENTRY_SEEN_CAP       64
#define BS_REENTRY_TRAP_EXIT_CODE 141

static void bs_log_reentry_fallback_once(uint32_t eip, uint32_t esp) {
    static uint32_t seen[BS_REENTRY_SEEN_CAP];
    static int nseen = 0;
    for (int i = 0; i < nseen; i++) {
        if (seen[i] == eip) return;
    }
    if (nseen >= BS_REENTRY_SEEN_CAP) return;
    seen[nseen++] = eip;
    fprintf(stderr, "[x86] REENTRY FALLBACK eip=0x%08x esp=0x%08x (no dispatch label; "
                    "case body not decoded - legacy call lowering)\n", eip, esp);
    fflush(stderr);
}

static int bs_reentry_trap_enabled(void) {
    static int trap_on = -1;
    if (trap_on < 0) {
        const char* e = getenv("BS_REENTRY_TRAP");
        trap_on = (e && e[0] == '1') ? 1 : 0;
    }
    return trap_on;
}

void x86_reentry_fallback(X86Cpu* cpu, uint32_t eip) {
    if ((eip >= 0x013ec000u && eip < 0x01406000u && recomp_has_thunk(eip)) ||
        x86_lookup(eip) != NULL) {
        x86_call(cpu, eip);
        return;
    }
    bs_log_reentry_fallback_once(eip, cpu->esp);
    if (bs_reentry_trap_enabled()) {
        fprintf(stderr, "[x86] REENTRY TRAP eip=0x%08x esp=0x%08x (BS_REENTRY_TRAP=1)\n",
                eip, cpu->esp);
        bs_guest_backtrace(cpu);
        fflush(NULL);
        _exit(BS_REENTRY_TRAP_EXIT_CODE);
    }
    x86_call(cpu, eip);
}

/* ---- thread-local variable (TLV) descriptors ------------------------------------------------
 * The binary's __DATA,__thread_vars section holds 12-byte descriptors {thunk, key, offset}. dyld
 * fills thunk at load time with a routine that allocates the per-thread block and returns the
 * variable address; the i386 ABI passes the descriptor in EAX. The arena loader copies the
 * zero-filled section verbatim, so every TLS access called a NULL pointer - measured as billions of
 * "[x86] MISSING target 0x00000000" from the TLS setter wrapper at 0x0003ebc9. Emulate dyld: give
 * every descriptor our thunk and a distinct per-thread slot inside a guest-VMA block, so guest code
 * can read/write TLS variables through normal MEM32 accesses.
 */
#define BS_TLV_THUNK_VMA   0x01d10000u
#define BS_TLV_SLOT_SIZE   64u
#define BS_TLV_MAX_VARS    4096u
#define BS_TLV_BLOCK_SIZE  (BS_TLV_MAX_VARS * BS_TLV_SLOT_SIZE)

static __thread uint32_t g_tls_block_vma;

static void bs_tlv_thunk(X86Cpu* cpu) {
    uint32_t descriptor_vma = cpu->eax;
    uint32_t slot_offset = MEM32(descriptor_vma + 8u);
    if (g_tls_block_vma == 0u) {
        g_tls_block_vma = bs_arena_alloc(BS_TLV_BLOCK_SIZE);
        if (g_tls_block_vma != 0u) memset(bs_arena_ptr(g_tls_block_vma), 0, BS_TLV_BLOCK_SIZE);
    }
    cpu->eax = g_tls_block_vma + slot_offset;
    cpu->esp += 4u; /* emulate the callee ret: pop the return address */
}

void bs_tlv_init(void) {
    uint32_t low_vma = 0, high_vma = 0;
    bs_arena_tlv_range(&low_vma, &high_vma);
    if (low_vma == 0u || high_vma <= low_vma) return;
    uint32_t variable_count = (high_vma - low_vma) / 12u;
    if (variable_count > BS_TLV_MAX_VARS) variable_count = BS_TLV_MAX_VARS;
    for (uint32_t i = 0; i < variable_count; i++) {
        uint32_t descriptor_vma = low_vma + i * 12u;
        MEM32(descriptor_vma + 0u) = BS_TLV_THUNK_VMA;
        MEM32(descriptor_vma + 4u) = 0u;
        MEM32(descriptor_vma + 8u) = i * BS_TLV_SLOT_SIZE;
    }
    x86_register(BS_TLV_THUNK_VMA, bs_tlv_thunk);
    fprintf(stderr, "[tlv] %u descriptors initialised (0x%08x..0x%08x), thunk=0x%08x\n",
            variable_count, low_vma, high_vma, BS_TLV_THUNK_VMA);
    fflush(NULL);
}

volatile uint64_t g_bs_tick_count = 0;
extern volatile uint32_t g_bs_swap_count;

/* FxSDK allocator slots (round-5 measurement, 2026-12-04):
 *  - 0x00126569 is the FxSDK allocation helper. It calls malloc through the pointer at 0x01ca2a7c
 *    (measured in the original binary: 'call dword ptr [ebx+0x1b7c505]' with [esp]=0x10, result
 *    stored as a linked-list node) and tail-calls the same pointer on its early-exit path, so a null
 *    slot jumps to address 0.
 *  - The 604 __mod_init_func constructors the runner executes do NOT initialise it: measured
 *    '[diag] after constructors: FxAllocator=0x00000000'. The guest therefore reaches 0x00126569
 *    with a null slot, and seeding it here is load-bearing (deleting it crashed boot with eip=0 /
 *    fault_addr=0xffffffa0).
 *  - 0x01ca2a84 is NOT a free() pointer despite the name: the guest uses it as the base of a
 *    16-entry table of 0xc-byte records ('lea edi,[esi+0x1b7c50d]'). Writing _free there corrupts
 *    entry 0, yet dropping that write made 2 of 4 runs fail (EXIT=139/140, null memcpy in the async
 *    I/O path), while keeping it is 5/5 clean - so the sentinel stays until the table's real owner is
 *    identified. Do not "fix" the semantics without a >=5-run A/B.
 *  - Still open: which initializer normally owns these slots (no literal reference exists in __text;
 *    all accesses are PIC-relative). */
static void bs_fx_ensure_allocator(void) {
    if (MEM32(0x01ca2a7cu) != 0u) return;
    static int s_reseeds = 0;
    if (s_reseeds++ < 6)
        fprintf(stderr, "[diag] FxAllocator slot 0x01ca2a7c was 0 -> seeding _malloc (reseed #%d)\n", s_reseeds);
    MEM32(0x01ca2a7cu) = 0x013f0248u; /* _malloc */
    /* 0x01ca2a84 looks like a free() slot but is the base of a 16x0xc table. Removing this write is
     * NOT safe: idle-machine A/B 2026-12-04, 5 runs each - with it 5/5 EXIT=142, without it 5/5
     * failed (4x EXIT=139, 1x EXIT=140). Keep it; find the table's real owner before trying again. */
    MEM32(0x01ca2a84u) = 0x013f018eu;
}
/* Sampling profiler for guest functions: every 64th x86_call is bucketed by target, and the top
 * entries are dumped with the other end-of-run statistics. This answers "what is the guest actually
 * spinning on while the screen looks stuck" without a debugger or a re-lift. */
#define BS_GUEST_HIST_SLOTS 4096
static struct { uint32_t vma, count; } g_guest_hist[BS_GUEST_HIST_SLOTS];
static uint32_t g_guest_hist_tick;
/* Caller histogram for the two serialize/read functions that dominate the stuck screen. Both are
 * reached through vtables, so a call graph cannot attribute them; the runtime can, because the return
 * address is on the guest stack when x86_call runs. */
#define BS_READER_SLOTS 256
static struct { uint32_t caller, count; } g_reader_callers[BS_READER_SLOTS];
static uint32_t g_reader_tick;
int bs_reader_caller_top(uint32_t* callers, uint32_t* counts, int n) {
    int found = 0;
    for (int i = 0; i < BS_READER_SLOTS; i++) {
        if (!g_reader_callers[i].caller) continue;
        int pos = found < n ? found : n - 1;
        if (found < n) found++;
        else if (g_reader_callers[i].count <= counts[pos]) continue;
        while (pos > 0 && counts[pos - 1] < g_reader_callers[i].count) {
            counts[pos] = counts[pos - 1]; callers[pos] = callers[pos - 1]; pos--;
        }
        counts[pos] = g_reader_callers[i].count; callers[pos] = g_reader_callers[i].caller;
    }
    return found;
}
static void bs_reader_note(uint32_t caller) {
    if ((++g_reader_tick & 15u) != 0u) return;
    uint32_t i = (caller * 2654435761u) >> 24;
    for (uint32_t p = 0; p < 4u; p++) {
        uint32_t s = (i + p) & (BS_READER_SLOTS - 1u);
        if (g_reader_callers[s].caller == caller) { g_reader_callers[s].count++; return; }
        if (g_reader_callers[s].caller == 0u) {
            g_reader_callers[s].caller = caller; g_reader_callers[s].count = 1u; return;
        }
    }
}
static void bs_guest_hist_sample(uint32_t vma) {
    if ((++g_guest_hist_tick & 63u) != 0u) return;
    /* Import stubs (__symbol_stub/__stub_helper) are already covered by the thunk histogram; counting
     * them here would bury the guest functions that actually matter. */
    if (vma >= 0x013ec000u && vma < 0x01406000u) return;
    uint32_t i = (vma * 2654435761u) >> 20; /* 4096 slots */
    for (uint32_t p = 0; p < 6u; p++) {
        uint32_t s = (i + p) & (BS_GUEST_HIST_SLOTS - 1u);
        if (g_guest_hist[s].vma == vma) { g_guest_hist[s].count++; return; }
        if (g_guest_hist[s].vma == 0u) { g_guest_hist[s].vma = vma; g_guest_hist[s].count = 1u; return; }
    }
}
int bs_guest_hist_distinct(void) {
    int n = 0;
    for (int i = 0; i < BS_GUEST_HIST_SLOTS; i++) if (g_guest_hist[i].vma) n++;
    return n;
}
int bs_guest_hist_top(uint32_t* vmas, uint32_t* counts, int n) {
    int found = 0;
    for (int i = 0; i < BS_GUEST_HIST_SLOTS; i++) {
        if (!g_guest_hist[i].vma) continue;
        int pos = found < n ? found : n - 1;
        if (found < n) found++;
        else if (g_guest_hist[i].count <= counts[pos]) continue;
        while (pos > 0 && counts[pos - 1] < g_guest_hist[i].count) {
            counts[pos] = counts[pos - 1]; vmas[pos] = vmas[pos - 1]; pos--;
        }
        counts[pos] = g_guest_hist[i].count; vmas[pos] = g_guest_hist[i].vma;
    }
    return found;
}
/* How many loader objects get created per run? Hundreds means packages are being re-created in a
 * cycle; a handful means the existing loaders persist and something keeps walking them. */
static unsigned long g_loader_create_calls;
static unsigned long g_loader_main_calls, g_loader_worker_calls;
/* Round 19: the preload pass is re-entered 27k times/run; attribute it to its caller directly. */
static unsigned long g_cfg_loader_entries, g_loadpass_entries;
void bs_outer_loop_counts(unsigned long* cfgLoader, unsigned long* loadPass) {
    *cfgLoader = g_cfg_loader_entries; *loadPass = g_loadpass_entries;
}
unsigned long bs_loader_create_count(void) { return g_loader_create_calls; }
void bs_loader_thread_split(unsigned long* onMain, unsigned long* onWorker) {
    *onMain = g_loader_main_calls; *onWorker = g_loader_worker_calls;
}

/* Probes live in the non-LTO x86_diag.c so a probe edit does not cost a 258 MB ThinLTO
 * relink (P0: LTO-TU edit = 1,441 cache misses / 171.9 s; non-LTO TU = 0 / 1.4 s). This
 * call site is stable; add and edit probes in bs_diag_on_call instead. */
extern int bs_diag_on;
extern void bs_diag_on_call(X86Cpu* cpu, uint32_t target_vma);


/* Entry-stack watcher: x86_call is hand-written, so cpu->esp here IS the callee's entry esp
 * (pointing at the return address) with no shard bias. Records a small ring of watches and
 * exposes them so the diag probe can dump canonical arguments. */
#define BS_WATCH_MAX 64
typedef struct { uint32_t fn, esp, tick, ret, a1, a2, a3; int used; } BsWatchRec;
BsWatchRec g_bs_watch[BS_WATCH_MAX];
int g_bs_watch_n = 0;
static uint32_t g_bs_watch_fn[8];
static int g_bs_watch_fn_n = -1;

void bs_watch_init(void) {
    g_bs_watch_fn_n = 0;
    const char* e = getenv("BS_WATCH");
    if (!e) return;
    const char* p = e;
    while (*p && g_bs_watch_fn_n < 8) {
        while (*p == ',' || *p == ' ') p++;
        if (!*p) break;
        g_bs_watch_fn[g_bs_watch_fn_n++] = (uint32_t)strtoul(p, (char**)&p, 0);
    }
    if (g_bs_watch_fn_n > 0) bs_x86_enable_slow_path();
}

static void bs_watch_maybe(X86Cpu* cpu, uint32_t target) {
    if (g_bs_watch_fn_n <= 0) return;
    int hit = 0;
    for (int i = 0; i < g_bs_watch_fn_n; ++i) if (g_bs_watch_fn[i] == target) { hit = 1; break; }
    if (!hit) return;
    if (g_bs_watch_n >= BS_WATCH_MAX) return;
    BsWatchRec* r = &g_bs_watch[g_bs_watch_n++];
    r->fn = target;
    r->esp = cpu->esp;
    r->tick = (uint32_t)g_bs_tick_count;
    r->ret = r->esp ? MEM32(r->esp) : 0u;
    r->a1 = r->esp ? MEM32(r->esp + 4u) : 0u;
    r->a2 = r->esp ? MEM32(r->esp + 8u) : 0u;
    r->a3 = r->esp ? MEM32(r->esp + 12u) : 0u;
    r->used = 1;
}
uint32_t g_bs_fade_watch_addr = 0u;
uint32_t g_bs_fade_watch_last = 0u;
int g_bs_fade_kismet_on = 0;
static void bs_wwise_read_cstr(uint32_t vma, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (vma < 0x1000u || (size_t)vma >= g_x86_arena.size) return;
    size_t i = 0;
    for (; i + 1 < cap && (size_t)vma + i < g_x86_arena.size; i++) {
        uint8_t ch = MEM8(vma + (uint32_t)i);
        if (!ch) break;
        out[i] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '?';
    }
    out[i] = '\0';
}
static void bs_wwise_read_wstr(uint32_t vma, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (vma < 0x1000u || (size_t)vma + 4u > g_x86_arena.size) return;
    size_t i = 0;
    for (; i + 1 < cap && (size_t)vma + i * 4u + 4u <= g_x86_arena.size; i++) {
        uint32_t ch = MEM32(vma + (uint32_t)i * 4u);
        if (!ch) break;
        out[i] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '?';
    }
    out[i] = '\0';
}
static void bs_wwise_read_fstr(uint32_t fstr_vma, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (fstr_vma < 0x1000u || (size_t)fstr_vma + 12u > g_x86_arena.size) return;
    uint32_t data = MEM32(fstr_vma);
    int32_t num = (int32_t)MEM32(fstr_vma + 4u);
    if (num <= 0 || data < 0x1000u) return;
    bs_wwise_read_wstr(data, out, cap);
}
/* x86_call env flags, kept file-static so outlined cold helpers share them
 * without inflating x86_call's hot-path stack frame or register spills. */
static int g_x86_call_env_init = 0;
static int g_x86_guard_on = 1;
static int g_x86_call_audit = 0;
static int g_x86_env_loader = 0, g_x86_env_async = 0, g_x86_env_stricmp = 0;
static int g_x86_env_sha = 0, g_x86_env_ser = 0, g_x86_env_wwise_io = 0;
static int g_x86_sp_probe = 0, g_x86_fix_sp = 0, g_x86_env_any = 0;

static __attribute__((noinline)) void x86_call_init_env(void) {
    const char* vg = getenv("X86_STACK_GUARD");
    const char* va = getenv("X86_CALL_AUDIT");
    g_x86_guard_on    = (vg && vg[0] == '0') ? 0 : 1;
    g_x86_call_audit  = (va && va[0] == '1') ? 1 : 0;
    g_x86_env_loader  = getenv("BS_LOADER_LOG")  != NULL;
    g_x86_env_async   = getenv("BS_ASYNC_LOG")   != NULL;
    g_x86_env_stricmp = getenv("BS_STRICMP_LOG") != NULL;
    g_x86_env_sha     = getenv("BS_SHA_LOG")     != NULL;
    g_x86_env_ser     = getenv("BS_SER_LOG")     != NULL;
    { const char* e = getenv("BS_SP_PROBE");     g_x86_sp_probe     = (e && e[0] == '1') ? 1 : 0; }
    { const char* e = getenv("BS_FIX_SP");       g_x86_fix_sp       = (e && e[0] == '1') ? 1 : 0; }
    { const char* e = getenv("BS_WWISE_IO_LOG"); g_x86_env_wwise_io = (e && e[0] == '1') ? 1 : 0; }
    g_x86_env_any = g_x86_env_loader | g_x86_env_async | g_x86_env_stricmp | g_x86_env_sha |
                    g_x86_env_ser | g_x86_sp_probe | g_x86_fix_sp | g_x86_env_wwise_io;
    g_x86_call_env_init = 1;
    uint32_t slow = 0u;
    if ((g_bs_watch_fn_n > 0) | g_bs_fade_kismet_on | (g_bs_fade_watch_addr != 0u) |
        bs_diag_on | g_x86_env_any | g_x86_call_audit | g_x86_sp_probe | g_x86_fix_sp) {
        slow = 2u;
    }
    /* Snapshot stack_limit into g_x86_hot before enabling the fast path (stack_top is immutable post-init). */
    uint32_t st = g_x86_arena.stack_top;
    __atomic_store_n(&g_x86_hot.stack_limit, st >= 0x1000u ? (st - 0x1000u) : 0u, __ATOMIC_RELEASE);
    /* Clear bit 0 (uninitialized), preserving any bit 1 set concurrently by bs_x86_enable_slow_path. */
    if (slow) __atomic_or_fetch(&g_x86_hot.slow_flags, slow, __ATOMIC_RELEASE);
    __atomic_and_fetch(&g_x86_hot.slow_flags, ~1u, __ATOMIC_RELEASE);
}

static __attribute__((noinline)) void x86_call_diag_and_env(X86Cpu* cpu, uint32_t target_vma) {
    if (g_bs_watch_fn_n > 0) bs_watch_maybe(cpu, target_vma);
    if (g_bs_fade_kismet_on != 0) {
        if (cpu && cpu->esp >= 0x1000u && (size_t)cpu->esp + 8u <= g_x86_arena.size && MEM32(cpu->esp) == 0x00c24fbcu) {
            static uint32_t s_kact = 0u;
            uint32_t n = ++s_kact;
            if (n <= 120u) {
                extern void bs_fade_uobj_desc(uint32_t obj, char* out, size_t cap);
                extern volatile uint32_t g_bs_swap_count;
                uint32_t op = MEM32(cpu->esp + 4u);
                uint32_t sw = (uint32_t)__atomic_load_n(&g_bs_swap_count, __ATOMIC_RELAXED);
                char odesc[160];
                bs_fade_uobj_desc(op, odesc, sizeof(odesc));
                fprintf(stderr, "[fade#] kismet-act#%u swap=%u op=0x%08x(%s) fn=0x%08x\n", n, sw, op, odesc, target_vma);
                fflush(stderr);
            }
        }
    }
    if (g_bs_fade_watch_addr != 0u) {
        uint32_t cur = MEM32(g_bs_fade_watch_addr);
        if (cur != g_bs_fade_watch_last) {
            uint32_t prev = g_bs_fade_watch_last;
            g_bs_fade_watch_last = cur;
            uint32_t ret = (cpu && cpu->esp >= 0x1000u && (size_t)cpu->esp + 4u <= g_x86_arena.size) ? MEM32(cpu->esp) : 0u;
            fprintf(stderr, "[fade#] WATCH addr=0x%08x 0x%08x -> 0x%08x before target=0x%08x caller=0x%08x\n",
                    g_bs_fade_watch_addr, prev, cur, target_vma, ret);
            extern void bs_fade_uobj_desc(uint32_t obj, char* out, size_t cap);
            if (cpu && cpu->ebx >= 0x1000u && (size_t)cpu->ebx + 0x20u <= g_x86_arena.size) {
                uint32_t fnode = MEM32(cpu->ebx + 0x10u);
                uint32_t fobj = MEM32(cpu->ebx + 0x14u);
                char ndesc[160], odesc[160];
                bs_fade_uobj_desc(fnode, ndesc, sizeof(ndesc));
                bs_fade_uobj_desc(fobj, odesc, sizeof(odesc));
                fprintf(stderr, "[fade#] WATCH-FFrame ebx=0x%08x node=0x%08x(%s) obj=0x%08x(%s)\n",
                        cpu->ebx, fnode, ndesc, fobj, odesc);
            }
            if (cpu) bs_guest_backtrace(cpu);
        }
    }
    if (bs_diag_on != 0) {
        bs_diag_on_call(cpu, target_vma);
        bs_guest_hist_sample(target_vma);
        if (target_vma == 0x00877974u || target_vma == 0x00891ec8u || target_vma == 0x00ad6dacu ||
            target_vma == 0x007e73dbu || target_vma == 0x007eb2a4u ||
            target_vma == 0x00ac75c8u ||
            target_vma == 0x00a884e8u || target_vma == 0x009b02b8u || target_vma == 0x0065f690u) {
            bs_reader_note(MEM32(cpu->esp));
        }
    }
    if (g_x86_env_async && target_vma == 0x00801e84u) {
        static unsigned long np = 0;
        np++;
        if (np <= 3ul || (np % 3000ul) == 0ul) {
            uint32_t T = MEM32(cpu->esp + 4u);
            uint32_t n = MEM32(cpu->esp + 8u), p = MEM32(cpu->esp + 12u);
            uint32_t idx = T ? MEM32(T + 0xe4u) : 0u;
            uint32_t A = T ? MEM32(T + 4u * idx + 0xf0u) : 0u;
            uint32_t idx2 = T ? MEM32(T + 0xe8u) : 0u;
            uint32_t B = T ? MEM32(T + 4u * idx2 + 0xf0u) : 0u;
            fprintf(stderr, "[precache#%lu] T=0x%08x n=%u p=%u idx=%u A=0x%08x B=0x%08x c0=0x%08x c4=0x%08x cc=0x%08x\n",
                    np, T, n, p, idx, A, B,
                    T ? MEM32(T + 0xc0u) : 0u, T ? MEM32(T + 0xc4u) : 0u, T ? MEM32(T + 0xccu) : 0u);
            fflush(NULL);
        }
    }
    if (g_x86_env_async && (target_vma == 0x00801052u || target_vma == 0x008006d8u)) {
        uint32_t self = MEM32(cpu->esp + 4u);
        static unsigned long nr = 0, ni = 0;
        unsigned long *pc = (target_vma == 0x00801052u) ? &nr : &ni;
        (*pc)++;
        if (*pc <= 4ul || (*pc % 200ul) == 0ul) {
            fprintf(stderr, "[async%s#%lu] this=0x%08x f5c=%d f68=%d f58=0x%08x f4c=0x%08x f54=0x%08x gate=%u\n",
                    (target_vma == 0x00801052u) ? "run" : "read", *pc, self,
                    (int)MEM32(self + 0x5cu), (int)MEM32(self + 0x68u),
                    MEM32(self + 0x58u), MEM32(self + 0x4cu), MEM32(self + 0x54u),
                    MEM32(0x01bef7b4u));
            fflush(NULL);
        }
    }
    if (g_x86_env_stricmp && target_vma == 0x0005250bu) {
        static unsigned long s_cmp_calls = 0;
        s_cmp_calls++;
        if (s_cmp_calls <= 6ul || (s_cmp_calls % 200000ul) == 0ul) {
            char a[48], b[48];
            int i;
            uint32_t pa = MEM32(cpu->esp + 4u), pb = MEM32(cpu->esp + 8u);
            for (i = 0; i < 44; i++) {
                uint8_t ch = pa ? MEM8(pa + (uint32_t)i) : 0;
                a[i] = ch ? (char)ch : 0;
                if (!ch) break;
            }
            a[(i < 44) ? i : 44] = 0;
            for (i = 0; i < 44; i++) {
                uint8_t ch = pb ? MEM8(pb + (uint32_t)i) : 0;
                b[i] = ch ? (char)ch : 0;
                if (!ch) break;
            }
            b[(i < 44) ? i : 44] = 0;
            fprintf(stderr, "[stricmp#%lu] '%s' vs '%s'\n", s_cmp_calls, a, b);
            fflush(NULL);
        }
    }
    if (g_x86_env_sha && (target_vma == 0x00893b42u || target_vma == 0x013f4652u)) {
        static unsigned long s_sha_calls = 0;
        s_sha_calls++;
        if (s_sha_calls <= 4ul || (s_sha_calls % 5000ul) == 0ul) {
            uint32_t name_vma = MEM32(cpu->esp + 20u);
            char name[96];
            int i = 0;
            if (name_vma) {
                for (; i < 90; i++) {
                    uint32_t ch = MEM32(name_vma + (uint32_t)i * 4u);
                    if (!ch) break;
                    name[i] = (ch < 128u) ? (char)ch : '?';
                }
            }
            name[i] = 0;
            fprintf(stderr, "[shareader#%lu] name='%s' this=0x%08x buf=0x%08x len=%u\n",
                    s_sha_calls, name, MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u), MEM32(cpu->esp + 12u));
            fflush(NULL);
        }
    }
    if (g_x86_env_ser && target_vma == 0x00877974u) {
        static unsigned long s_ser_calls = 0;
        s_ser_calls++;
        static int s_ser_logs = 0;
        if (s_ser_logs < 6 || (s_ser_calls % 500000ul) == 0ul) {
            s_ser_logs++;
            fprintf(stderr, "[loaderser#%d] calls=%lu caller=0x%08x this=0x%08x buf=0x%08x len=%u esp=0x%08x\n",
                    s_ser_logs, s_ser_calls, MEM32(cpu->esp), MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u),
                    MEM32(cpu->esp + 12u), cpu->esp);
            fflush(NULL);
        }
    }
    if (g_x86_env_wwise_io && cpu && cpu->esp >= 0x1000u && (size_t)cpu->esp + 24u <= g_x86_arena.size) {
        static int s_wio_n = 0;
        uint32_t caller = MEM32(cpu->esp);
        if (s_wio_n < 120) {
            if (target_vma == 0x00ec2510u) {
                char dir[256];
                bs_wwise_read_fstr(MEM32(cpu->esp + 8u), dir, sizeof(dir));
                fprintf(stderr, "[wwise-io#%d] scan_pcks caller=0x%08x a0=0x%08x dir='%s'\n",
                        ++s_wio_n, caller, MEM32(cpu->esp + 4u), dir);
                fflush(stderr);
            } else if (caller == 0x00ec2597u || caller == 0x00ec26beu) {
                char pat[256];
                bs_wwise_read_wstr(MEM32(cpu->esp + 12u), pat, sizeof(pat));
                fprintf(stderr, "[wwise-io#%d] FindFiles caller=0x%08x fn=0x%08x arr=0x%08x pat='%s'\n",
                        ++s_wio_n, caller, target_vma, MEM32(cpu->esp + 8u), pat);
                fflush(stderr);
            } else if (target_vma == 0x00ec4e94u) {
                char nm[256];
                bs_wwise_read_wstr(MEM32(cpu->esp + 8u), nm, sizeof(nm));
                fprintf(stderr, "[wwise-io#%d] LoadFilePackage caller=0x%08x this=0x%08x name='%s'\n",
                        ++s_wio_n, caller, MEM32(cpu->esp + 4u), nm);
                fflush(stderr);
            } else if (target_vma == 0x00ec6632u) {
                char nm[256];
                bs_wwise_read_cstr(MEM32(cpu->esp + 8u), nm, sizeof(nm));
                fprintf(stderr, "[wwise-io#%d] PkgIO::OpenName caller=0x%08x this=0x%08x name='%s' mode=%u flags=0x%08x\n",
                        ++s_wio_n, caller, MEM32(cpu->esp + 4u), nm, MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u));
                fflush(stderr);
            } else if (target_vma == 0x00ec678cu) {
                fprintf(stderr, "[wwise-io#%d] PkgIO::OpenID caller=0x%08x this=0x%08x id=0x%08x mode=%u flags=0x%08x\n",
                        ++s_wio_n, caller, MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u), MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u));
                fflush(stderr);
            } else if (target_vma == 0x00d036c6u) {
                uint32_t self = MEM32(cpu->esp + 4u);
                char nm[256];
                bs_wwise_read_cstr(MEM32(cpu->esp + 8u), nm, sizeof(nm));
                uint32_t sp_data = (self >= 0x1000u && (size_t)self + 0x54u <= g_x86_arena.size) ? MEM32(self + 0x48u) : 0u;
                int32_t sp_num = (self >= 0x1000u && (size_t)self + 0x54u <= g_x86_arena.size) ? (int32_t)MEM32(self + 0x4cu) : -1;
                fprintf(stderr, "[wwise-io#%d] UnrealIO::Open caller=0x%08x this=0x%08x name='%s' mode=%u searchPaths=%d\n",
                        ++s_wio_n, caller, self, nm, MEM32(cpu->esp + 12u), sp_num);
                for (int si = 0; si < sp_num && si < 6 && sp_data >= 0x1000u; si++) {
                    char sp[256];
                    bs_wwise_read_fstr(sp_data + (uint32_t)si * 12u, sp, sizeof(sp));
                    fprintf(stderr, "  [wwise-io]   SearchPath[%d]='%s'\n", si, sp);
                }
                fflush(stderr);
            } else if (target_vma == 0x00d13600u) {
                char nm[256];
                bs_wwise_read_cstr(MEM32(cpu->esp + 8u), nm, sizeof(nm));
                uint32_t gfm_ptr = MEM32(0x01a3d5b0u);
                uint32_t gfm = (gfm_ptr >= 0x1000u && (size_t)gfm_ptr + 4u <= g_x86_arena.size) ? MEM32(gfm_ptr) : 0u;
                uint32_t vt = (gfm >= 0x1000u && (size_t)gfm + 4u <= g_x86_arena.size) ? MEM32(gfm) : 0u;
                uint32_t fn5c = (vt >= 0x1000u && (size_t)vt + 0x68u <= g_x86_arena.size) ? MEM32(vt + 0x5cu) : 0u;
                uint32_t fn64 = (vt >= 0x1000u && (size_t)vt + 0x68u <= g_x86_arena.size) ? MEM32(vt + 0x64u) : 0u;
                fprintf(stderr, "[wwise-io#%d] GetFullFilePath caller=0x%08x name='%s' mode=%u gfm=0x%08x vt5c=0x%08x vt64=0x%08x\n",
                        ++s_wio_n, caller, nm, MEM32(cpu->esp + 16u), gfm, fn5c, fn64);
                fflush(stderr);
            } else if (caller == 0x00d13982u || caller == 0x00d13ab4u) {
                char path[256];
                bs_wwise_read_wstr(MEM32(cpu->esp + 8u), path, sizeof(path));
                fprintf(stderr, "[wwise-io#%d] FileExists caller=0x%08x fn=0x%08x path='%s'\n",
                        ++s_wio_n, caller, target_vma, path);
                fflush(stderr);
            } else if (target_vma == 0x00d0356au) {
                char fp[256];
                bs_wwise_read_cstr(MEM32(cpu->esp + 8u), fp, sizeof(fp));
                fprintf(stderr, "[wwise-io#%d] OpenHelper caller=0x%08x fullPath='%s'\n",
                        ++s_wio_n, caller, fp);
                fflush(stderr);
            } else if (caller == 0x00d03615u) {
                char path[256];
                bs_wwise_read_wstr(MEM32(cpu->esp + 8u), path, sizeof(path));
                fprintf(stderr, "[wwise-io#%d] FileSize caller=0x%08x fn=0x%08x path='%s'\n",
                        ++s_wio_n, caller, target_vma, path);
                fflush(stderr);
            } else if (target_vma == 0x00d03862u) {
                fprintf(stderr, "[wwise-io#%d] UnrealIO::Read caller=0x%08x this=0x%08x desc=0x%08x asyncIO=0x%08x\n",
                        ++s_wio_n, caller, MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u), MEM32(0x01a3d5e4u));
                fflush(stderr);
            }
        }
    }
}

static __attribute__((noinline)) void x86_call_special_pre(X86Cpu* cpu, uint32_t target_vma) {
    if (target_vma == 0x00812644u) g_cfg_loader_entries++;
    else if (target_vma == 0x0082c4f2u) {
        g_loadpass_entries++;
        if (__builtin_expect(g_x86_env_loader, 0)) {
            static unsigned long n = 0;
            n++;
            if (n <= 3ul || (n % 5000ul) == 0ul) {
                fprintf(stderr, "[loadpass#%lu] caller=0x%08x esp=0x%08x\n",
                        n, MEM32(cpu->esp), cpu->esp);
                fflush(NULL);
            }
        }
    } else if (target_vma == 0x0082c5f2u) {
        if (__builtin_expect(g_x86_env_loader, 0)) {
            static unsigned long n = 0;
            n++;
            if (n <= 4ul || (n % 5000ul) == 0ul) {
                uint32_t L = MEM32(cpu->esp + 4u);
                uint32_t ar = MEM32(L + 0x638u);
                uint32_t vt = ar ? MEM32(ar) : 0u;
                fprintf(stderr, "[loaderstate#%lu] L=0x%08x ar=0x%08x vt=0x%08x f664=%u f69c=%u f6a0=%u f6a4=%u\n",
                        n, L, ar, vt, MEM32(L + 0x664u), MEM32(L + 0x69cu), MEM32(L + 0x6a0u),
                        MEM32(L + 0x6a4u));
                fflush(NULL);
            }
        }
        g_loader_create_calls++;
        extern int pthread_main_np(void);
        if (pthread_main_np()) g_loader_main_calls++; else g_loader_worker_calls++;
    } else if (target_vma == 0x0067e7a6u) {
        uint64_t tc = __atomic_add_fetch(&g_bs_tick_count, 1ull, __ATOMIC_RELAXED);
        static int s_gate_log = -1;
        if (__builtin_expect(s_gate_log < 0, 0)) {
            const char* e = getenv("BS_GATE_LOG");
            s_gate_log = (e && e[0] == '1') ? 1 : 0;
        }
        if (__builtin_expect(tc <= 5ull || (s_gate_log && (tc % 60ull) == 0ull), 0)) {
            uint32_t ht = 0, fb = 0;
            bs_arena_stats(&ht, NULL, NULL, &fb);
            fprintf(stderr, "[gate] tick=%llu swaps=%u heap_top=0x%08x free_bytes=0x%08x\n",
                    (unsigned long long)tc, g_bs_swap_count, ht, fb);
            fflush(stderr);
        }
    } else if (target_vma == 0x00ed2c93u || target_vma == 0x00ed6112u || target_vma == 0x00ed4f3bu) {
        static int tl_cnt = 0;
        if (tl_cnt < 24) {
            tl_cnt++;
            uint32_t a0 = MEM32(cpu->esp + 4u), a1 = MEM32(cpu->esp + 8u), a2 = MEM32(cpu->esp + 12u);
            fprintf(stderr, "[thread-life#%d] fn=0x%08x caller=0x%08x a0=0x%08x a1=0x%08x a2=0x%08x\n",
                    tl_cnt, target_vma, MEM32(cpu->esp), a0, a1, a2);
            fflush(stderr);
        }
    } else if (target_vma == 0x0003ebc9u) {
        static struct { uint32_t caller; uint32_t count; } h[16];
        static int n = 0;
        uint32_t caller = MEM32(cpu->esp);
        int found = 0;
        for (int i = 0; i < n; i++) {
            if (h[i].caller == caller) { h[i].count++; found = 1; break; }
        }
        if (!found && n < 16) {
            h[n].caller = caller;
            h[n].count = 1;
            fprintf(stderr, "[install] callsite=0x%08x arg=0x%08x slot=0x%08x\n",
                    caller, MEM32(cpu->esp + 4u), MEM32(0x01bce4c4u));
            fflush(stderr);
            n++;
        }
    }
    /* One-shot bring-up probes tracked via bitmask (avoids O(N) seen[] scan after boot). */
    {
        static uint32_t seen_mask = 0u;
        static const struct { uint32_t addr; const char* label; } probes[] = {
            { 0x007fb4e4u, "UGameEngine::Init" },
            { 0x0067e7a6u, "FEngineLoop::Tick" },
            { 0x0082c5f2u, "ULinkerLoad::CreateLoader" },
            { 0x00801052u, "FAsyncIOSystemBase::Run" },
            { 0x008006d8u, "FAsyncIOSystemBase::InternalRead" },
            { 0x0080285au, "PlatformOpen" },
            { 0x00ed2c93u, "thread-create-helper" },
            { 0x00ed6112u, "thread-join-helper" },
            { 0x00ed4f3bu, "thread-exit-trampoline" },
            { 0x001470d0u, "worker-loop (event 0xf00024c0)" },
            { 0x00129d60u, "event-park-loop (0xf00024ca)" },
            { 0x00b1e93au, "FBinkAsyncOpener::DoWork" },
            { 0x00b1e96cu, "FBinkAsyncOpener::Abandon" },
            { 0x00b1e97cu, "FBinkAsyncOpener::Dispose" },
            { 0x008df0c1u, "Bink open wrapper (-> BinkOpen)" },
            { 0x00ae5a84u, "movie player open (-> BinkOpen)" },
            { 0x0090f11cu, "movie support: StartupMoviesWerePlayed (fallback, const 0)" },
        };
        const uint32_t all_mask = (1u << (sizeof(probes) / sizeof(probes[0]))) - 1u;
        if (__builtin_expect(seen_mask != all_mask, 0)) {
            for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
                if (target_vma != probes[i].addr) continue;
                uint32_t bit = 1u << i;
                if (!(seen_mask & bit)) {
                    seen_mask |= bit;
                    fprintf(stderr, "[probe] entered %s (0x%08x)\n", probes[i].label, target_vma);
                    if (target_vma == 0x00ed2c93u || target_vma == 0x00ed6112u ||
                        target_vma == 0x00ed4f3bu || target_vma == 0x001470d0u ||
                        target_vma == 0x00129d60u) {
                        fprintf(stderr, "[probe]   args: 0x%08x 0x%08x 0x%08x\n",
                                MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u), MEM32(cpu->esp + 12u));
                    }
                    fflush(stderr);
                }
                break;
            }
        }
    }
}

static __attribute__((noinline)) void x86_call_special_post(X86Cpu* cpu, uint32_t target_vma) {
    if (target_vma == 0x0063c363u || target_vma == 0x000a1062u || target_vma == 0x0063c26cu) {
        fprintf(stderr, "[dxgi-trace] 0x%08x -> eax=0x%08x\n", target_vma, cpu->eax);
    }
}

static __attribute__((noinline)) void x86_call_reentry(X86Cpu* cpu, uint32_t target_vma, RecompX86Fn fn, int is_special) {
    while (cpu->eip != 0u) {
        static int disp_logs = 0;
        if (disp_logs < 8) {
            disp_logs++;
            fprintf(stderr, "[dispatch] fn=0x%08x eip=0x%08x (re-entry)\n", target_vma, cpu->eip);
            fflush(NULL);
        }
        if (is_special && target_vma == 0x00126569u) bs_fx_ensure_allocator();
        fn(cpu);
    }
}

static __attribute__((noinline)) void x86_call_audited(X86Cpu* cpu, uint32_t target_vma, RecompX86Fn fn, int is_special) {
    int sp_log_gf = 0;
    uint32_t sp_sec = 0, sp_out = 0, sp_file = 0, sp_before = 0;
    if (g_x86_sp_probe | g_x86_fix_sp) {
        if (g_x86_sp_probe && target_vma == 0x007f1a00u && MEM32(cpu->esp + 12u) == 0x16c2f14u) {
            sp_log_gf = 1;
            sp_sec = MEM32(cpu->esp + 8u);
            sp_out = MEM32(cpu->esp + 16u);
            sp_file = MEM32(cpu->esp + 20u);
            sp_before = sp_out ? MEM32(sp_out) : 0u;
        }
        if (target_vma == 0x00a990aau || target_vma == 0x00a9917cu) {
            if (g_x86_sp_probe) {
                static int s_sr_logs = 0;
                if (s_sr_logs < 4) {
                    s_sr_logs++;
                    uint32_t sp_bits = MEM32(0x01c504c4u);
                    float sp_f = 0.0f; memcpy(&sp_f, &sp_bits, 4);
                    fprintf(stderr, "[sp-probe] %s#%d SP=0x%08x(%.2f) bUpscale=%u f4dc=%u\n",
                            target_vma == 0x00a990aau ? "ScaleRect" : "UnscaleRect", s_sr_logs,
                            sp_bits, sp_f, MEM32(0x01c504c8u), MEM32(0x01c50570u));
                    fflush(NULL);
                }
            }
            if (g_x86_fix_sp && MEM32(0x01c504c4u) == 0u) {
                static int s_sp_patched = 0;
                MEM32(0x01c504c4u) = 0x42c80000u; /* 100.0f */
                if (!s_sp_patched) {
                    s_sp_patched = 1;
                    fprintf(stderr, "[sp-fix] patched GSystemSettings.ScreenPercentage 0.0 -> 100.0\n");
                    fflush(NULL);
                }
            }
        }
    }
    uint32_t ebp_in = cpu->ebp, ebx_in = cpu->ebx, esi_in = cpu->esi, edi_in = cpu->edi;
    uint32_t ret_in = MEM32(cpu->esp);
    uint32_t esp_in = cpu->esp;
    if (__builtin_expect(is_special && target_vma == 0x00126569u, 0)) bs_fx_ensure_allocator();
    fn(cpu);
    if (__builtin_expect(cpu->eip != 0u, 0)) x86_call_reentry(cpu, target_vma, fn, is_special);
    if (__builtin_expect(sp_log_gf, 0)) {
        char sec[48] = "", fnm[64] = "";
        if (sp_sec) { int i; for (i = 0; i < 47; i++) { uint32_t c = MEM32(sp_sec + (uint32_t)i * 4u); if (!c) break; sec[i] = (c < 128u) ? (char)c : '?'; } sec[i] = 0; }
        if (sp_file) { int i; for (i = 0; i < 63; i++) { uint32_t c = MEM32(sp_file + (uint32_t)i * 4u); if (!c) break; fnm[i] = (c < 128u) ? (char)c : '?'; } fnm[i] = 0; }
        uint32_t sp_after = sp_out ? MEM32(sp_out) : 0u;
        float fb = 0.0f, fa = 0.0f; memcpy(&fb, &sp_before, 4); memcpy(&fa, &sp_after, 4);
        fprintf(stderr, "[sp-probe] GetFloat(sec='%s', key='ScreenPercentage', file='%s') -> ret=%u out=0x%08x (0x%08x/%.2f -> 0x%08x/%.2f)\n",
                sec, fnm, cpu->eax, sp_out, sp_before, fb, sp_after, fa);
        fflush(NULL);
    }
    if (__builtin_expect(g_x86_sp_probe && target_vma == 0x00a970b2u, 0)) {
        uint32_t sp_bits = MEM32(0x01c504c4u);
        float sp_f = 0.0f; memcpy(&sp_f, &sp_bits, 4);
        fprintf(stderr, "[sp-probe] FSystemSettings::Initialize done: SP=0x%08x(%.2f) bUpscale=%u ResX=%u ResY=%u f4dc=%u\n",
                sp_bits, sp_f, MEM32(0x01c504c8u), MEM32(0x01c504ccu), MEM32(0x01c504d0u), MEM32(0x01c50570u));
        fflush(NULL);
    }
    if (__builtin_expect(is_special, 0)) x86_call_special_post(cpu, target_vma);
    if (g_x86_call_audit) {
        if (__builtin_expect(cpu->esp < esp_in + 4u, 0)) {
            static int esp_warns = 0;
            if (esp_warns++ < 96) {
                fprintf(stderr, "[x86] ESP IMBALANCE in callee 0x%08x: delta=%d ret=0x%08x esp=0x%08x->0x%08x\n",
                        target_vma, (int)(cpu->esp - (esp_in + 4u)), ret_in, esp_in, cpu->esp);
            }
        }
        if (__builtin_expect(ebp_in != 0 && (cpu->ebp != ebp_in || cpu->ebx != ebx_in || cpu->esi != esi_in || cpu->edi != edi_in), 0)) {
            static int ebp_warns = 0;
            if (ebp_warns++ < 10) {
                fprintf(stderr, "[x86] CALLEE-SAVED CLOBBERED by 0x%08x ret=0x%08x: ebp=%08x->%08x ebx=%08x->%08x esi=%08x->%08x edi=%08x->%08x esp=0x%08x\n",
                        target_vma, ret_in, ebp_in, cpu->ebp, ebx_in, cpu->ebx, esi_in, cpu->esi, edi_in, cpu->edi, cpu->esp);
            }
        }
    }
}

static __attribute__((noinline)) void x86_call_missing(X86Cpu* cpu, uint32_t target_vma) {
    if (x86_thunk_cdecl_dispatch(cpu, target_vma)) return;
    static unsigned missing_warns = 0;
    if (missing_warns < 8u) {
        missing_warns++;
        fprintf(stderr, "[x86] MISSING target 0x%08x callsite=0x%08x esp=0x%08x eax=0x%08x ebx=0x%08x esi=0x%08x [%u/8] ecx=0x%08x edx=0x%08x edi=0x%08x ebp=0x%08x\n",
                target_vma, MEM32(cpu->esp), cpu->esp, cpu->eax, cpu->ebx, cpu->esi, missing_warns,
                cpu->ecx, cpu->edx, cpu->edi, cpu->ebp);
        if (missing_warns == 8u) fprintf(stderr, "[x86] (further MISSING suppressed)\n");
    }
    cpu->eax = 0;
    cpu->esp += 4u; /* pop pushed return address */
}

static __attribute__((noinline)) void x86_call_slow(X86Cpu* cpu, uint32_t target_vma) {
    if (__builtin_expect(!g_x86_call_env_init, 0)) x86_call_init_env();

    if (__builtin_expect((g_bs_watch_fn_n > 0) | g_bs_fade_kismet_on | (g_bs_fade_watch_addr != 0u) | bs_diag_on | g_x86_env_any, 0)) {
        x86_call_diag_and_env(cpu, target_vma);
    }

    if (__builtin_expect(g_x86_guard_on && ((size_t)cpu->esp < 0x1000u || cpu->esp > g_x86_arena.stack_top), 0)) {
        stack_guard_fail(cpu, target_vma);
    }

    const int is_special = bs_is_special_vma(target_vma);
    if (__builtin_expect(is_special, 0)) {
        x86_call_special_pre(cpu, target_vma);
    }

    X86Cpu* prev_cpu = NULL;
    int restore_cpu = 0;
    if (!bs_is_bound_cpu(cpu)) {
        prev_cpu = g_x86_current_cpu;
        restore_cpu = (prev_cpu != cpu);
        if (__builtin_expect(restore_cpu, 0)) g_x86_current_cpu = cpu;
    } else if (__builtin_expect(g_x86_hot.slow_flags == 0u, 0)) {
        uint32_t slot = bs_cpu_cache_slot(cpu);
        if (__atomic_load_n(&g_x86_hot.bound_cache[slot].cpu, __ATOMIC_RELAXED) == NULL) {
            bs_x86_bind_thread_cpu(cpu);
        }
    }

    if (__builtin_expect((target_vma - 0x013ec000u) < 0x0001a000u, 0)) {
        if (x86_thunk_cdecl_dispatch(cpu, target_vma)) {
            if (__builtin_expect(restore_cpu, 0)) g_x86_current_cpu = prev_cpu;
            return;
        }
    }

    RecompX86Fn fn = x86_lookup_inline(target_vma);
    if (__builtin_expect(fn != NULL, 1)) {
        if (__builtin_expect(g_x86_call_audit | g_x86_sp_probe | g_x86_fix_sp, 0)) {
            x86_call_audited(cpu, target_vma, fn, is_special);
        } else {
            if (__builtin_expect(is_special && target_vma == 0x00126569u, 0)) bs_fx_ensure_allocator();
            fn(cpu);
            if (__builtin_expect(cpu->eip != 0u, 0)) x86_call_reentry(cpu, target_vma, fn, is_special);
            if (__builtin_expect(is_special, 0)) x86_call_special_post(cpu, target_vma);
        }
        if (__builtin_expect(restore_cpu, 0)) g_x86_current_cpu = prev_cpu;
        return;
    }

    x86_call_missing(cpu, target_vma);
    if (__builtin_expect(restore_cpu, 0)) g_x86_current_cpu = prev_cpu;
}

static __attribute__((noinline)) void x86_call_reentry_fast(X86Cpu* cpu, uint32_t target_vma) {
    x86_call_reentry(cpu, target_vma, x86_lookup_inline(target_vma), 0);
}

extern RecompX86Fn x86_thunk_fast_fn(uint32_t stub_vma);
extern int         x86_thunk_cdecl_dispatch_fast(X86Cpu* cpu, uint32_t stub_vma, int didx);

static __attribute__((noinline)) void x86_call_miss(
    X86Cpu* cpu, uint32_t target_vma, X86TlsCallSlot* tc, uint32_t cidx) {
    if (__builtin_expect((target_vma - 0x013ec800u) < 0x00018900u, 0)) {
        const int didx = bs_stub_direct_index(target_vma);
        if (didx >= 0) {
            RecompX86Fn fast = x86_thunk_fast_fn(target_vma);
            if (fast) {
                if (tc) {
                    tc[cidx].guest_addr = target_vma;
                    tc[cidx].fn         = fast;
                }
                fast(cpu);
                return;
            }
            if (x86_thunk_cdecl_dispatch_fast(cpu, target_vma, didx)) {
                return;
            }
        }
    }
    uint32_t idx = hash_addr(target_vma);
    for (uint32_t probe = 0u; probe < RECOMP_TABLE_CAP; probe++) {
        const RecompSlot* slot = &g_x86_table[(idx + probe) & (RECOMP_TABLE_CAP - 1u)];
        const uint32_t k = slot->guest_addr;
        if (__builtin_expect(k == target_vma, 1)) {
            if (__builtin_expect(slot->flags != 0u, 0)) break;
            RecompX86Fn fn = (RecompX86Fn)slot->host_fn;
            if (tc) {
                tc[cidx].guest_addr = target_vma;
                tc[cidx].fn         = fn;
            }
            fn(cpu);
            if (__builtin_expect(cpu->eip != 0u, 0)) {
                x86_call_reentry(cpu, target_vma, fn, 0);
            }
            return;
        }
        if (k == 0u) break;
    }
    x86_call_slow(cpu, target_vma);
}

void x86_call(X86Cpu* cpu, uint32_t target_vma) {
    X86BoundSlot* bs = &g_x86_hot.bound_cache[bs_cpu_cache_slot(cpu)];
    if (__builtin_expect(
            g_x86_hot.slow_flags == 0u &&
            __atomic_load_n(&bs->cpu, __ATOMIC_RELAXED) == cpu &&
            target_vma != 0u &&
            (uint32_t)(cpu->esp - 0x1000u) <= g_x86_hot.stack_limit, 1)) {
        /* L1d-resident per-thread direct-mapped cache (32 KB) on X86BoundSlot: all global invariants
         * live in g_x86_hot's first cache line, and bs->cpu == cpu guarantees bs->call_cache != NULL. */
        const uint32_t gen = __atomic_load_n(&g_x86_hot.table_gen, __ATOMIC_RELAXED);
        X86TlsCallSlot* tc = bs->call_cache;
        if (__builtin_expect(bs->call_cache_gen != gen, 0)) {
            tc = x86_bound_cache_reset(bs, gen);
        }
        const uint32_t cidx = ((target_vma >> 2) ^ (target_vma >> 13)) & (X86_TLS_CALL_CACHE_CAP - 1u);
        if (__builtin_expect(tc[cidx].guest_addr == target_vma, 1)) {
            RecompX86Fn fn = tc[cidx].fn;
            fn(cpu);
            if (__builtin_expect(cpu->eip != 0u, 0)) {
                x86_call_reentry_fast(cpu, target_vma);
            }
            return;
        }
        x86_call_miss(cpu, target_vma, tc, cidx);
        return;
    }
    x86_call_slow(cpu, target_vma);
}
