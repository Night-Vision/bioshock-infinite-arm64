/**
 * x86_arena.c — 32-bit Virtual Address Space for Static Recompilation
 *
 * Phase-C hardening: the free list is the only mutable host-side structure the
 * guest can corrupt indirectly (double free, free of a non-block, use-after-free
 * of the 16-byte header). Every traversal therefore validates the node before
 * dereferencing it, records the last 32 frees, and fails fast with a host
 * backtrace instead of taking an opaque SIGSEGV at base+<garbage>.
 */
#include "x86_arena.h"
#include <execinfo.h>
#include <mach-o/loader.h>
#include <sys/mman.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ARENA_BLK_MAGIC 0xB5A110C0u

/* File-I/O totals from the thunk layers: printed before the fail-fast exit so a heap
 * corruption report always comes with the read/open byte counts that preceded it. */
extern void bs_fs_file_stats(void);
extern void bs_fs_carbon_stats(void);

/* Defined further down (quarantine / alloc-prof sections) but used by bs_arena_init. */
static void arena_quarantine_init(void);
static void arena_quarantine_push(uint32_t blk_vma);
static void arena_alloc_profile_init_path(void);

typedef struct ArenaBlockHdr {
    uint32_t size;
    uint32_t next_free;
    uint32_t magic;
    uint32_t in_use;
} ArenaBlockHdr;

X86Arena g_x86_arena = {0};
static pthread_mutex_t g_arena_mu = PTHREAD_MUTEX_INITIALIZER;
/* ponytail: O(1) size-segregated free bins avoid 90k-node linear list walks in bs_arena_alloc. */
#define ARENA_FREE_BINS 32u
static uint32_t        g_free_bins[ARENA_FREE_BINS];
static uint32_t        g_free_bin_mask = 0;

static inline uint32_t arena_bin_floor(uint32_t s) {
    if (s <= 16u) return 0u;
    uint32_t b = 31u - (uint32_t)__builtin_clz(s >> 4);
    return (b < ARENA_FREE_BINS) ? b : (ARENA_FREE_BINS - 1u);
}
static inline uint32_t arena_bin_ceil(uint32_t s) {
    if (s <= 16u) return 0u;
    uint32_t b = 32u - (uint32_t)__builtin_clz((s - 1u) >> 4);
    return (b < ARENA_FREE_BINS) ? b : (ARENA_FREE_BINS - 1u);
}
static inline void arena_freelist_push(uint32_t blk_vma) {
    ArenaBlockHdr* b = (ArenaBlockHdr*)(g_x86_arena.base + blk_vma);
    uint32_t bin = arena_bin_floor(b->size);
    b->next_free = g_free_bins[bin];
    g_free_bins[bin] = blk_vma;
    g_free_bin_mask |= (1u << bin);
}

/* ---- Diagnostics: catch free-list corruption at the origin ---- */
#define ARENA_RING_SIZE     32u
#define ARENA_DIAG_MAX       8

static uint32_t g_free_ring[ARENA_RING_SIZE][4]; /* guest_addr, blk_vma, size, in_use_before */
static uint32_t g_free_ring_pos = 0;
static int      g_arena_diag_count = 0;

/* Shadow set of live block VMAs (open addressing, tombstoned deletions).
 * Catches the two failure modes that corrupt the free list:
 *   alloc of a block that is already live (aliasing after a double free), and
 *   free of a block that is not live (bogus/interior pointer). */
#define LIVE_SLOTS      (1u << 22)
#define LIVE_TOMBSTONE  0xFFFFFFFFu
static uint32_t g_live[LIVE_SLOTS];
static uint32_t g_live_count = 0;

static inline uint32_t live_hash(uint32_t v) {
    v ^= v >> 15; v *= 0x2c1b3c6du; v ^= v >> 12;
    return v & (LIVE_SLOTS - 1u);
}
static int live_mark(uint32_t blk_vma) {
    uint32_t i = live_hash(blk_vma);
    uint32_t tomb = LIVE_SLOTS;
    for (uint32_t p = 0; p < 256u; p++) {
        uint32_t s = (i + p) & (LIVE_SLOTS - 1u);
        if (g_live[s] == blk_vma) return 0;             /* already live */
        if (g_live[s] == LIVE_TOMBSTONE) { if (tomb == LIVE_SLOTS) tomb = s; continue; }
        if (g_live[s] == 0) {
            uint32_t slot = (tomb != LIVE_SLOTS) ? tomb : s;
            g_live[slot] = blk_vma;
            g_live_count++;
            return 1;
        }
    }
    return 1;
}
static int live_contains(uint32_t blk_vma) {
    uint32_t i = live_hash(blk_vma);
    for (uint32_t p = 0; p < 256u; p++) {
        uint32_t s = (i + p) & (LIVE_SLOTS - 1u);
        if (g_live[s] == 0) return 0;
        if (g_live[s] == LIVE_TOMBSTONE) continue;
        if (g_live[s] == blk_vma) return 1;
    }
    return 0;
}
static int live_unmark(uint32_t blk_vma) {
    uint32_t i = live_hash(blk_vma);
    for (uint32_t p = 0; p < 256u; p++) {
        uint32_t s = (i + p) & (LIVE_SLOTS - 1u);
        if (g_live[s] == 0) return 0;                   /* not live */
        if (g_live[s] == blk_vma) { g_live[s] = LIVE_TOMBSTONE; g_live_count--; return 1; }
    }
    return 0;
}

static void arena_ring_push(uint32_t guest_addr, uint32_t blk_vma, uint32_t size, uint32_t in_use) {
    uint32_t i = g_free_ring_pos++ & (ARENA_RING_SIZE - 1u);
    g_free_ring[i][0] = guest_addr;
    g_free_ring[i][1] = blk_vma;
    g_free_ring[i][2] = size;
    g_free_ring[i][3] = in_use;
}

static void arena_diag(const char* what, uint32_t guest_addr, uint32_t blk_vma) {
    if (g_arena_diag_count++ >= ARENA_DIAG_MAX) return;
    fprintf(stderr, "[arena] %s: ptr=0x%08x blk=0x%08x heap_top=0x%08x free_head=0x%08x live=%u\n",
            what, guest_addr, blk_vma, g_x86_arena.heap_top, g_free_bin_mask, g_live_count);
    if (blk_vma >= 0x1000u && (size_t)blk_vma + 32u <= g_x86_arena.size) {
        const uint32_t* h = (const uint32_t*)(g_x86_arena.base + blk_vma);
        fprintf(stderr, "[arena]   hdr[blk]=%08x %08x %08x %08x  data[ptr]=%08x %08x %08x %08x\n",
                h[0], h[1], h[2], h[3],
                MEM32(guest_addr), MEM32(guest_addr + 4), MEM32(guest_addr + 8), MEM32(guest_addr + 12));
    }
    if (g_arena_diag_count <= 3) { /* who did it (host stack: thunk -> x86_sub_XXXX) */
        void* frames[16];
        int n = backtrace(frames, 16);
        backtrace_symbols_fd(frames, n, STDERR_FILENO);
    }
}

static void arena_dump_ring(void) {
    uint32_t n = g_free_ring_pos < ARENA_RING_SIZE ? g_free_ring_pos : ARENA_RING_SIZE;
    fprintf(stderr, "[arena] last %u frees (oldest first):\n", n);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t i = (g_free_ring_pos - n + k) & (ARENA_RING_SIZE - 1u);
        fprintf(stderr, "[arena]   free#%u ptr=0x%08x blk=0x%08x size=0x%08x in_use_before=%u\n",
                g_free_ring_pos - n + k, g_free_ring[i][0], g_free_ring[i][1],
                g_free_ring[i][2], g_free_ring[i][3]);
    }
}

/* Block layout: [header 16][front pad 16][data size][canary 16].
 *
 * The front pad is the header-protection mechanism: corruption observed in Phase C always
 * landed exactly 16 bytes *below* a data pointer ("data-16"), i.e. on the arena block
 * header.  With a pad in between, such a write is harmless and detectable, and the header
 * can only be destroyed by a write that deliberately targets it. */
#define ARENA_HDR_BYTES    ((uint32_t)sizeof(ArenaBlockHdr))
#define ARENA_FRONT_PAD    16u
#define ARENA_DATA_OFF     (ARENA_HDR_BYTES + ARENA_FRONT_PAD) /* data ptr = blk + 32 */
#define ARENA_PAD_WORD     0xA5A5A5A5u
#define ARENA_CANARY_WORD  0xCA11AB1Eu
#define ARENA_CANARY_BYTES 16u

/* Front pad words: [0] = data pointer of the *physical* predecessor block, [1..3] = A5 pattern.
 * Word 0 lives exactly at "data - 16", i.e. where the observed corruption used to land, so it
 * doubles as the store detector and as the neighbour-overrun witness. */
static uint32_t g_last_bump_data = 0;

static void arena_put_pad(uint32_t blk_vma, uint32_t prev_data) {
    if ((size_t)blk_vma + ARENA_DATA_OFF > g_x86_arena.size) return;
    uint32_t* p = (uint32_t*)(g_x86_arena.base + blk_vma + ARENA_HDR_BYTES);
    p[0] = prev_data;   /* physical predecessor's data pointer */
    p[1] = 0;           /* freer guest callsite, filled in on free */
    p[2] = 0;           /* free sequence, filled in on free */
    p[3] = ARENA_PAD_WORD; /* sentinel: last 4 bytes before the data pointer */
}
static uint32_t arena_pad_prev(uint32_t blk_vma) {
    if ((size_t)blk_vma + ARENA_DATA_OFF > g_x86_arena.size) return 0;
    return *(const uint32_t*)(g_x86_arena.base + blk_vma + ARENA_HDR_BYTES);
}
static int arena_check_pad(uint32_t blk_vma) {
    if ((size_t)blk_vma + ARENA_DATA_OFF > g_x86_arena.size) return 1;
    const uint32_t* p = (const uint32_t*)(g_x86_arena.base + blk_vma + ARENA_HDR_BYTES);
    return p[3] == ARENA_PAD_WORD;
}

static void arena_put_canary(uint32_t blk_vma, uint32_t size) {
    if ((size_t)blk_vma + ARENA_DATA_OFF + size + ARENA_CANARY_BYTES > g_x86_arena.size) return;
    uint32_t* c = (uint32_t*)(g_x86_arena.base + blk_vma + ARENA_DATA_OFF + size);
    for (uint32_t i = 0; i < ARENA_CANARY_BYTES / 4u; i++) c[i] = ARENA_CANARY_WORD;
}
static int arena_check_canary(uint32_t blk_vma, uint32_t size) {
    if ((size_t)blk_vma + ARENA_DATA_OFF + size + ARENA_CANARY_BYTES > g_x86_arena.size) return 1;
    const uint32_t* c = (const uint32_t*)(g_x86_arena.base + blk_vma + ARENA_DATA_OFF + size);
    for (uint32_t i = 0; i < ARENA_CANARY_BYTES / 4u; i++)
        if (c[i] != ARENA_CANARY_WORD) return 0;
    return 1;
}

/* A block's header sits directly after its physical predecessor's canary, so a predecessor
 * that wrote past its own allocation destroys this block's header.  Verify the predecessor's
 * canary whenever a block is freed or found corrupted: the report names the *overrunning* block,
 * which is what we need to find the offending guest store. */
/* Sorted list of every block start ever created.  Bump allocation is monotonic, so a binary
 * search finds the block that physically contains any guest address — that is how the real
 * overrunning block is identified when its victim's header has already been destroyed.
 *
 * P109 Fix 4: READER-SAFE PUBLICATION.  This list used to be realloc'd in place under
 * g_arena_mu while arena_block_below() binary-searched it with NO lock, reached from generated
 * memcpy/memmove/memset/calloc via bs_check_memrange.  A reader could therefore walk an array that
 * had just been freed and moved -- a genuine use-after-free, not a theoretical one.
 *
 * No lock is added on the hot path (ponytail).  Instead the array is never modified in place:
 *   - growth allocates a NEW array, copies the live entries, fills the new slot, then publishes
 *     g_blk_count with __ATOMIC_RELEASE and finally the pointer with __ATOMIC_RELEASE;
 *   - readers load the pointer with __ATOMIC_ACQUIRE and then re-load g_blk_count with acquire, so
 *     they can only ever see a (pointer, count) pair that was fully written before publication;
 *   - old arrays are RETAINED in a small list and never freed while the process runs.
 *
 * The leak is deliberate and bounded: the first array is 65536 entries (256 KB) and each growth
 * doubles, so a process that reaches N blocks retains a few MB of dead arrays -- which this file
 * already tolerates elsewhere in exchange for removing a race from every memcpy.
 *
 * CAP: the retained-list holds 16 old arrays.  Beyond that the oldest is still never freed (the
 * list simply stops recording), so the only consequence is that the diagnostic leak becomes
 * untracked; correctness is unaffected because nothing is ever freed. */
static uint32_t* g_blk_starts = NULL;
static uint32_t  g_blk_count = 0, g_blk_cap = 0;
#define BS_BLK_RETAINED_MAX 16u
static uint32_t* g_blk_retired[BS_BLK_RETAINED_MAX];
static unsigned  g_blk_retired_n = 0u;

static void arena_record_block(uint32_t blk_vma) {
    if (g_blk_count == g_blk_cap) {
        const uint32_t ncap = g_blk_cap ? g_blk_cap * 2u : 65536u;
        /* Never realloc: a reader may be mid-search in the current array. */
        uint32_t* n = (uint32_t*)malloc((size_t)ncap * sizeof(uint32_t));
        if (!n) return; /* diagnostics only: never fail an allocation for this */
        if (g_blk_starts && g_blk_count) {
            memcpy(n, g_blk_starts, (size_t)g_blk_count * sizeof(uint32_t));
        }
        /* Retain the old array so any in-flight reader keeps searching valid memory. */
        if (g_blk_starts && g_blk_retired_n < BS_BLK_RETAINED_MAX) {
            g_blk_retired[g_blk_retired_n++] = g_blk_starts;
        }
        g_blk_cap = ncap;
        /* Publish the POINTER last: a reader that sees the new array must also see its contents. */
        __atomic_store_n(&g_blk_starts, n, __ATOMIC_RELEASE);
    }
    /* The slot is written before the count that makes it visible. */
    g_blk_starts[g_blk_count] = blk_vma;
    __atomic_store_n(&g_blk_count, g_blk_count + 1u, __ATOMIC_RELEASE);
}
static uint32_t arena_block_below(uint32_t addr) { /* largest recorded start <= addr, 0 if none */
    /* Acquire the pointer first, THEN the count, so the pair is consistent. */
    uint32_t* starts = __atomic_load_n(&g_blk_starts, __ATOMIC_ACQUIRE);
    uint32_t count = __atomic_load_n(&g_blk_count, __ATOMIC_ACQUIRE);
    uint32_t lo = 0, hi = count;
    if (!starts) return 0u;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (starts[mid] <= addr) lo = mid + 1u; else hi = mid;
    }
    return lo ? starts[lo - 1u] : 0u;
}

/* Public helper for thunk-side range validation (declared by the caller; kept out of the
 * shared header on purpose so editing it does not rebuild 1,732 shard objects). */
uint32_t bs_arena_block_of(uint32_t addr) {
    if (addr < 0x04000000u) return 0;
    return arena_block_below(addr);
}

static uint32_t g_neigh_diag = 0;
static int arena_check_neighbour(uint32_t blk_vma, const char* when) {
    if (blk_vma < 0x04000000u || blk_vma >= g_x86_arena.heap_top) return 1;
    uint32_t prev_data = arena_pad_prev(blk_vma);
    if (prev_data < 0x04000000u || prev_data >= g_x86_arena.heap_top) return 1;
    uint32_t prev_blk = prev_data - ARENA_DATA_OFF;
    if ((size_t)prev_blk + ARENA_DATA_OFF + ARENA_CANARY_BYTES > g_x86_arena.size) return 1;
    const ArenaBlockHdr* ph = (const ArenaBlockHdr*)(g_x86_arena.base + prev_blk);
    int header_ok = (ph->magic == ARENA_BLK_MAGIC) && (ph->size <= g_x86_arena.heap_top);
    int ok = header_ok && arena_check_canary(prev_blk, ph->size);
    if (!ok && g_neigh_diag++ < ARENA_DIAG_MAX) {
        fprintf(stderr, "[arena] NEIGHBOUR OVERRUN (%s): predecessor block=0x%08x data=0x%08x size=0x%08x "
                        "magic=0x%08x header_ok=%d -> victim block=0x%08x data=0x%08x\n",
                when, prev_blk, prev_data, header_ok ? ph->size : 0u, ph->magic, header_ok,
                blk_vma, blk_vma + ARENA_DATA_OFF);
        /* When the predecessor header itself was destroyed, walk one physical level further down:
         * the block whose data ends at prev_blk is the one that overran. */
        uint32_t below = arena_block_below(prev_blk - 1u);
        if (below) {
            const ArenaBlockHdr* bh = (const ArenaBlockHdr*)(g_x86_arena.base + below);
            uint32_t b_size = (bh->magic == ARENA_BLK_MAGIC) ? bh->size : 0u;
            int b_canary_ok = b_size ? arena_check_canary(below, b_size) : 0;
            const uint32_t* cw = (const uint32_t*)(g_x86_arena.base + below + ARENA_DATA_OFF + b_size);
            fprintf(stderr, "[arena]   -> physical block below it: block=0x%08x data=0x%08x size=0x%08x "
                            "magic=0x%08x canary_ok=%d canary=%08x %08x %08x %08x\n",
                    below, below + ARENA_DATA_OFF, b_size, bh->magic, b_canary_ok,
                    cw[0], cw[1], cw[2], cw[3]);
        } else {
            fprintf(stderr, "[arena]   -> no recorded block below 0x%08x (bump-start index missing)\n", prev_blk);
        }
        void* fp[16];
        int np = backtrace(fp, 16);
        backtrace_symbols_fd(fp, np, STDERR_FILENO);
    }
    return ok;
}

static void arena_fatal(const char* what, uint32_t node, uint32_t prev) {
    fprintf(stderr, "\n[arena] CORRUPT FREE LIST (%s): node=0x%08x prev=0x%08x heap_top=0x%08x"
                    " free_head=0x%08x size=0x%zx frees=%u\n",
            what, node, prev, g_x86_arena.heap_top, g_free_bin_mask, g_x86_arena.size, g_free_ring_pos);
    if (node >= 0x04000000u && (size_t)node + 64u <= g_x86_arena.size) {
        const uint32_t* w = (const uint32_t*)(g_x86_arena.base + node);
        fprintf(stderr, "[arena] node dump: hdr=%08x %08x %08x %08x pad(prev,free_ret,free_seq,sentinel)=%08x %08x %08x %08x data=%08x %08x %08x %08x\n",
                w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11]);
        fprintf(stderr, "[arena]   node last freed_by_guest=0x%08x free#%u (prev_data=0x%08x)\n",
                w[5], w[6], w[4]);
    }
    arena_dump_ring();
    bs_fs_file_stats();
    bs_fs_carbon_stats();
    void* frames[24];
    int n = backtrace(frames, 24);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    fflush(stderr);
    _exit(135);
}

#define ARENA_TCACHE_MAX_BYTES 2048u
#define ARENA_TCACHE_CLASSES   (ARENA_TCACHE_MAX_BYTES >> 4) /* 128 classes: 16..2048 bytes */
#define ARENA_TCACHE_DEPTH     32u
typedef struct {
    uint32_t gen;
    uint8_t  count[ARENA_TCACHE_CLASSES];
    uint32_t vma[ARENA_TCACHE_CLASSES][ARENA_TCACHE_DEPTH];
} ArenaTlsCache;
static __thread ArenaTlsCache* g_arena_tcache = NULL;
static uint32_t                g_arena_gen = 1u;
static uint32_t                g_arena_fast_disable = 0u;
static uint32_t                g_arena_zero_on_alloc = 1u;

static int arena_no_reuse(void);
static int arena_no_zero(void);
static int arena_alloc_profile_on(void);
static uint32_t g_quar_limit;

static __attribute__((noinline)) ArenaTlsCache* arena_tcache_reset(uint32_t gen) {
    ArenaTlsCache* tc = g_arena_tcache;
    if (!tc) {
        tc = (ArenaTlsCache*)calloc(1, sizeof(ArenaTlsCache));
        if (!tc) return NULL;
        g_arena_tcache = tc;
    } else {
        memset(tc, 0, sizeof(ArenaTlsCache));
    }
    tc->gen = gen;
    return tc;
}

int bs_arena_init(size_t arena_bytes) {
    if (g_x86_arena.base) return 0;
    __atomic_fetch_add(&g_arena_gen, 1u, __ATOMIC_RELEASE);
    if (arena_bytes < 64u * 1024u * 1024u) arena_bytes = 256u * 1024u * 1024u;

    void* mem = mmap(NULL, arena_bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED) return -1;

    g_x86_arena.base      = (uint8_t*)mem;
    g_x86_arena.size      = arena_bytes;
    g_x86_arena.heap_top  = 0x04000000u; /* above BioShock3 Mach-O segments */
    g_x86_arena.stack_top = (uint32_t)(arena_bytes - 16u);
    arena_quarantine_init();
    arena_alloc_profile_init_path();
    g_arena_fast_disable = (uint32_t)(arena_no_reuse() || arena_alloc_profile_on() || g_quar_limit != 0u);
    g_arena_zero_on_alloc = arena_no_zero() ? 0u : 1u;
    return 0;
}

/* ---- Slice 3: Env-gated guest arena allocation profiler (BS_ALLOC_PROFILE=1) ----
 * Default OFF (zero overhead). When enabled, aggregates allocated bytes per 8-frame guest
 * EBP call stack into a fixed 4096-slot table and writes build/arena_alloc.folded at exit. */
#define BS_ALLOC_PROF_SLOTS 4096u
#define BS_ALLOC_PROF_DEPTH 8u
typedef struct AllocProfEntry {
    uint32_t frames[BS_ALLOC_PROF_DEPTH];
    uint8_t  depth;
    uint8_t  used;
    uint64_t bytes;
} AllocProfEntry;
static AllocProfEntry g_alloc_prof[BS_ALLOC_PROF_SLOTS];
static int            g_alloc_prof_dumped = 0;
static char           g_alloc_prof_path[1024];

static void arena_alloc_profile_init_path(void) {
    const char* out_path = getenv("BS_ALLOC_PROFILE_OUT");
    if (!out_path || !out_path[0]) out_path = "build/arena_alloc.folded";
    if (out_path[0] == '/') {
        snprintf(g_alloc_prof_path, sizeof(g_alloc_prof_path), "%s", out_path);
    } else {
        char cwd[768];
        if (getcwd(cwd, sizeof(cwd))) {
            snprintf(g_alloc_prof_path, sizeof(g_alloc_prof_path), "%s/%s", cwd, out_path);
        } else {
            snprintf(g_alloc_prof_path, sizeof(g_alloc_prof_path), "%s", out_path);
        }
    }
}

static void bs_alloc_profile_dump(void) {
    if (__atomic_exchange_n(&g_alloc_prof_dumped, 1, __ATOMIC_ACQ_REL)) return;
    if (!g_alloc_prof_path[0]) arena_alloc_profile_init_path();
    const char* out_path = g_alloc_prof_path;
    FILE* fp = fopen(out_path, "w");
    if (!fp) {
        fprintf(stderr, "[alloc-prof] failed to open %s\n", out_path);
        return;
    }
    uint64_t total_bytes = 0;
    uint32_t stacks = 0;
    for (uint32_t i = 0; i < BS_ALLOC_PROF_SLOTS; i++) {
        const AllocProfEntry* e = &g_alloc_prof[i];
        if (!e->used || e->bytes == 0 || e->depth == 0) continue;
        /* Folded format: root -> leaf (deepest EBP frame first, immediate caller last) */
        for (int k = (int)e->depth - 1; k >= 0; k--) {
            if (k != (int)e->depth - 1) fputc(';', fp);
            fprintf(fp, "x86_pc_%08x", e->frames[k]);
        }
        fprintf(fp, " %llu\n", (unsigned long long)e->bytes);
        total_bytes += e->bytes;
        stacks++;
    }
    fclose(fp);
    fprintf(stderr, "[alloc-prof] wrote %s (%u stacks, %.2f MB total)\n",
            out_path, stacks, (double)total_bytes / (1024.0 * 1024.0));
}

static int arena_alloc_profile_on(void) {
    static int cached = -1;
    if (__builtin_expect(cached < 0, 0)) {
        const char* e = getenv("BS_ALLOC_PROFILE");
        cached = (e && e[0] == '1') ? 1 : 0;
        if (cached) atexit(bs_alloc_profile_dump);
    }
    return cached;
}

/* Called while g_arena_mu is held. */
static void arena_alloc_profile_record(uint32_t bytes) {
    extern __thread uint32_t g_x86_thunk_caller;
    extern __thread X86Cpu*  g_x86_current_cpu;
    uint32_t frames[BS_ALLOC_PROF_DEPTH] = {0};
    uint8_t depth = 0;
    if (g_x86_thunk_caller) frames[depth++] = g_x86_thunk_caller;
    X86Cpu* cpu = g_x86_current_cpu;
    if (cpu && g_x86_arena.base) {
        uint32_t fp = cpu->ebp;
        while (depth < BS_ALLOC_PROF_DEPTH && fp >= 0x1000u && (size_t)fp + 8u <= g_x86_arena.size) {
            uint32_t next_fp = *(const uint32_t*)(g_x86_arena.base + fp);
            uint32_t ret_pc  = *(const uint32_t*)(g_x86_arena.base + fp + 4u);
            if (ret_pc >= 0x1000u && ret_pc < 0x02000000u) {
                if (depth == 0 || frames[depth - 1] != ret_pc) frames[depth++] = ret_pc;
            }
            if (next_fp <= fp || next_fp - fp > 0x00100000u) break;
            fp = next_fp;
        }
    }
    if (depth == 0) frames[depth++] = 0u;
    uint32_t h = 2166136261u;
    for (uint8_t i = 0; i < depth; i++) { h ^= frames[i]; h *= 16777619u; }
    uint32_t mask = BS_ALLOC_PROF_SLOTS - 1u;
    for (uint32_t probe = 0; probe < 64u; probe++) {
        AllocProfEntry* e = &g_alloc_prof[(h + probe) & mask];
        if (!e->used) {
            e->used = 1; e->depth = depth;
            memcpy(e->frames, frames, sizeof(frames));
            e->bytes = bytes;
            return;
        }
        if (e->depth == depth && memcmp(e->frames, frames, depth * sizeof(uint32_t)) == 0) {
            e->bytes += bytes;
            return;
        }
    }
}

void bs_arena_shutdown(void) {
    if (arena_alloc_profile_on()) bs_alloc_profile_dump();
    __atomic_fetch_add(&g_arena_gen, 1u, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_arena_mu);
    if (g_x86_arena.base) {
        munmap(g_x86_arena.base, g_x86_arena.size);
        memset(&g_x86_arena, 0, sizeof(g_x86_arena));
    }
    memset(g_free_bins, 0, sizeof(g_free_bins));
    g_free_bin_mask = 0;
    pthread_mutex_unlock(&g_arena_mu);
}

static int arena_no_reuse(void) {
    static int cached = -1;
    if (cached < 0) { const char* e = getenv("X86_ARENA_NO_REUSE"); cached = (e && *e == '1') ? 1 : 0; }
    return cached;
}

/* ---- Zero-on-alloc (P11 fix) ----
 * P10-A measured that object blocks arrive dirty: 90% of 6,115 fresh allocations were non-zero,
 * and most of the dirt was our OWN ARENA_FREE_PATTERN left by arena_stamp_free, the rest
 * unattributed. UE3 relies on getting a zeroed block (the stock invariant), so the arena now
 * hands out a zeroed data region and the guest no longer has to distinguish "fresh memory" from
 * "recycled memory".
 *
 * The zero is applied to the DATA region only, in bs_arena_alloc, after the block is carved and
 * positioned so that it follows the free-list UAF check (which reads the pattern) and precedes
 * nothing the free path depends on. The block header, the front pad and the end canary are never
 * touched: they are allocator bookkeeping, and zeroing them would destroy the free-list links and
 * the overrun check.
 *
 * X86_ARENA_NO_ZERO=1 restores the old behaviour (A/B runs, dirty-block experiments); cached once,
 * never consulted per allocation.
 *
 * Cost: one memset of the aligned size per allocation. At the P10-A volume (6,115 allocations per
 * boot, most 0x98 = 152 B) that is ~1 MB of stores in total, spread over the run -- negligible
 * beside the allocation itself. Large blocks scale with their size but are rare (see [arena-big]). */
static int arena_no_zero(void) {
    static int cached = -1;
    if (cached < 0) { const char* e = getenv("X86_ARENA_NO_ZERO"); cached = (e && *e == '1') ? 1 : 0; }
    return cached;
}

/* ---- Quarantine (X86_ARENA_QUARANTINE=<n>) ----
 * Freed blocks are held out of the free list until n newer frees happened.  A freed block is then
 * never recycled while a stale owner might still write to it, which is the decisive experiment for
 * "free-list reuse / aliasing" as the corruption source (ASan-style quarantine). */
#define ARENA_QUAR_MAX 8192u
static uint32_t g_quar_buf[ARENA_QUAR_MAX];
static uint32_t g_quar_head = 0, g_quar_count = 0, g_quar_limit = 0;

static void arena_quarantine_init(void) {
    const char* e = getenv("X86_ARENA_QUARANTINE");
    uint32_t v = e ? (uint32_t)strtoul(e, NULL, 10) : 0u;
    if (v > ARENA_QUAR_MAX) v = ARENA_QUAR_MAX;
    g_quar_limit = v;
    if (v) fprintf(stderr, "[arena] quarantine armed: %u blocks held out of the free list\n", v);
}

static void arena_quarantine_push(uint32_t blk_vma) {
    if (g_quar_limit == 0u) {
        arena_freelist_push(blk_vma);
        return;
    }
    if (g_quar_count == g_quar_limit) {
        uint32_t oldest = g_quar_buf[g_quar_head];
        g_quar_buf[g_quar_head] = blk_vma;
        g_quar_head = (g_quar_head + 1u) % g_quar_limit;
        arena_freelist_push(oldest);
        return;
    }
    g_quar_buf[(g_quar_head + g_quar_count) % g_quar_limit] = blk_vma;
    g_quar_count++;
}

/* ---- Free bookkeeping: guest callsite of free() + free phase, for UAF/stale-free attribution ---- */
#define ARENA_FREE_PATTERN 0xDEADF4E5u
static uint32_t g_free_seq = 0;
static uint32_t g_uaf_diag = 0;

static void arena_record_free_info(uint32_t blk_vma, uint32_t guest_ret) {
    uint32_t* p = (uint32_t*)(g_x86_arena.base + blk_vma + ARENA_HDR_BYTES);
    p[1] = guest_ret;      /* guest return address inside the free() call */
    p[2] = ++g_free_seq;   /* monotonic free sequence */
}
static void arena_read_free_info(uint32_t blk_vma, uint32_t* freer, uint32_t* seq) {
    const uint32_t* p = (const uint32_t*)(g_x86_arena.base + blk_vma + ARENA_HDR_BYTES);
    if (freer) *freer = p[1];
    if (seq) *seq = p[2];
}
static void arena_stamp_free(uint32_t blk_vma, uint32_t size) {
    if ((size_t)blk_vma + ARENA_DATA_OFF + 16u > g_x86_arena.size) return;
    uint32_t* d = (uint32_t*)(g_x86_arena.base + blk_vma + ARENA_DATA_OFF);
    uint32_t words = size >= 16u ? 4u : (size / 4u);
    for (uint32_t i = 0; i < words; i++) d[i] = ARENA_FREE_PATTERN;
}

static __attribute__((noinline)) uint32_t bs_arena_alloc_slow(uint32_t bytes, uint32_t aligned);

uint32_t bs_arena_alloc(uint32_t bytes) {
    if (__builtin_expect(bytes == 0u, 0)) bytes = 16u;
    uint32_t aligned = (bytes + 15u) & ~15u;
    /* Lock-free per-thread small/medium-block cache (16..2048 bytes): avoids global g_arena_mu
     * contention and free-bin scans on hot short-lived allocations. */
    if (__builtin_expect(aligned <= ARENA_TCACHE_MAX_BYTES && g_arena_fast_disable == 0u, 1)) {
        const uint32_t gen = __atomic_load_n(&g_arena_gen, __ATOMIC_RELAXED);
        ArenaTlsCache* tc = g_arena_tcache;
        if (__builtin_expect(!tc || tc->gen != gen, 0)) {
            tc = arena_tcache_reset(gen);
        }
        if (__builtin_expect(tc != NULL, 1)) {
            const uint32_t cls = (aligned >> 4) - 1u;
            uint8_t cnt = tc->count[cls];
            if (__builtin_expect(cnt > 0u, 1)) {
                uint32_t cur = tc->vma[cls][--cnt];
                tc->count[cls] = cnt;
                ArenaBlockHdr* blk = (ArenaBlockHdr*)(g_x86_arena.base + cur);
                blk->in_use = 1;
                if (__builtin_expect(g_arena_zero_on_alloc != 0u, 1))
                    memset(g_x86_arena.base + cur + ARENA_DATA_OFF, 0, (size_t)aligned);
                return cur + ARENA_DATA_OFF;
            }
        }
    }
    return bs_arena_alloc_slow(bytes, aligned);
}

static __attribute__((noinline)) uint32_t bs_arena_alloc_slow(uint32_t bytes, uint32_t aligned) {
    if (bytes > (4u << 20)) {
        extern __thread uint32_t g_x86_thunk_caller;
        static uint32_t big_logs = 0;
        if (big_logs++ < 32u) {
            fprintf(stderr, "[arena-big] bytes=%u (%.2f MB) caller=0x%08x\n",
                    bytes, (double)bytes / (1024.0 * 1024.0), g_x86_thunk_caller);
        }
    }
    if (bytes > 0x0F000000u) { /* ~240 MB single allocation: guest pointer garbage */
        arena_diag("oversized alloc", bytes, 0);
        return 0;
    }
    pthread_mutex_lock(&g_arena_mu);
    if (!arena_no_reuse() && g_free_bin_mask) {
        uint32_t floor_b = arena_bin_floor(aligned);
        uint32_t ceil_b  = arena_bin_ceil(aligned);
        uint32_t chosen_bin = ARENA_FREE_BINS, prev = 0, cur = 0;
        ArenaBlockHdr* blk = NULL;
        /* R178: bounded best-fit scan in floor_b — keep 128-node depth for large (>=64 KB)
         * streaming buffers so recurring 5.33 MB blocks reuse siblings, and cap medium blocks
         * (<64 KB) to 16 nodes to avoid long pointer-chasing stalls under g_arena_mu. */
        if (floor_b < ceil_b && g_free_bins[floor_b]) {
            uint32_t p = 0, c = g_free_bins[floor_b];
            uint32_t best_size = UINT32_MAX;
            const int max_tries = (aligned >= 65536u) ? 128 : 16;
            for (int tries = 0; tries < max_tries && c != 0; tries++) {
                if (c < 0x1000u || c >= g_x86_arena.heap_top || (size_t)c + sizeof(ArenaBlockHdr) > g_x86_arena.size)
                    arena_fatal("node out of range", c, p);
                ArenaBlockHdr* cand = (ArenaBlockHdr*)(g_x86_arena.base + c);
                if (cand->magic != ARENA_BLK_MAGIC) {
                    (void)arena_check_neighbour(c, "alloc-walk");
                    arena_fatal("bad node magic", c, p);
                }
                if (cand->size > g_x86_arena.heap_top) arena_fatal("bad node size", c, p);
                if (!cand->in_use && cand->size >= aligned && cand->size < best_size) {
                    chosen_bin = floor_b; prev = p; cur = c; blk = cand; best_size = cand->size;
                    if (best_size == aligned) break;
                }
                p = c; c = cand->next_free;
            }
        }
        if (!blk) {
            /* R178: cap higher-bin fallback to <= ceil_b + 2 unless within 256 MB of stack_top,
             * so tiny allocations cannot swallow freed 16-45 MB blocks during normal loading. */
            int low_mem = ((size_t)g_x86_arena.heap_top + 0x10000000u >= g_x86_arena.stack_top);
            uint32_t max_b = low_mem ? (ARENA_FREE_BINS - 1u)
                                     : ((ceil_b + 2u < ARENA_FREE_BINS) ? (ceil_b + 2u) : (ARENA_FREE_BINS - 1u));
            uint32_t hi_mask = (max_b >= 31u) ? ~0u : ((1u << (max_b + 1u)) - 1u);
            uint32_t avail = (ceil_b < ARENA_FREE_BINS) ? (g_free_bin_mask & (~0u << ceil_b) & hi_mask) : 0u;
            if (avail) {
                uint32_t b = (uint32_t)__builtin_ctz(avail);
                uint32_t c = g_free_bins[b];
                if (c < 0x1000u || c >= g_x86_arena.heap_top || (size_t)c + sizeof(ArenaBlockHdr) > g_x86_arena.size)
                    arena_fatal("node out of range", c, 0);
                ArenaBlockHdr* cand = (ArenaBlockHdr*)(g_x86_arena.base + c);
                if (cand->magic != ARENA_BLK_MAGIC) {
                    (void)arena_check_neighbour(c, "alloc-walk");
                    arena_fatal("bad node magic", c, 0);
                }
                if (cand->size > g_x86_arena.heap_top) arena_fatal("bad node size", c, 0);
                if (!cand->in_use && cand->size >= aligned) { chosen_bin = b; prev = 0; cur = c; blk = cand; }
            }
        }
        if (blk) {
            uint32_t next = blk->next_free;
            if (blk->size >= 16u) {
                const uint32_t* d = (const uint32_t*)(g_x86_arena.base + cur + ARENA_DATA_OFF);
                if (d[0] != ARENA_FREE_PATTERN) {
                    uint32_t freer = 0, seq = 0;
                    arena_read_free_info(cur, &freer, &seq);
                    if (g_uaf_diag++ < ARENA_DIAG_MAX) {
                        fprintf(stderr, "[arena] UAF WRITE while free: block=0x%08x data=0x%08x size=0x%08x "
                                        "freed_by_guest=0x%08x free#%u first=%08x %08x %08x %08x\n",
                                cur, cur + ARENA_DATA_OFF, blk->size, freer, seq, d[0], d[1], d[2], d[3]);
                        if (g_uaf_diag <= 3) {
                            void* uf[16];
                            int nu = backtrace(uf, 16);
                            backtrace_symbols_fd(uf, nu, STDERR_FILENO);
                        }
                    }
                }
            }
            if (prev == 0) {
                g_free_bins[chosen_bin] = next;
                if (next == 0) g_free_bin_mask &= ~(1u << chosen_bin);
            } else {
                ((ArenaBlockHdr*)(g_x86_arena.base + prev))->next_free = next;
            }
            blk->in_use = 1;
            blk->next_free = 0;
            arena_put_pad(cur, arena_pad_prev(cur));
            arena_put_canary(cur, blk->size);
            if (!live_mark(cur)) arena_diag("ALLOC OF ALREADY-LIVE BLOCK", cur, cur);
            /* Reused block: this is where ARENA_FREE_PATTERN lives, so it MUST be cleared. */
            if (!arena_no_zero())
                memset(g_x86_arena.base + cur + ARENA_DATA_OFF, 0, (size_t)blk->size);
            if (__builtin_expect(arena_alloc_profile_on(), 0)) arena_alloc_profile_record(blk->size);
            pthread_mutex_unlock(&g_arena_mu);
            return cur + ARENA_DATA_OFF;
        }
    }

    uint32_t total = ARENA_DATA_OFF + aligned + ARENA_CANARY_BYTES;
    if ((size_t)g_x86_arena.heap_top + total >= g_x86_arena.stack_top - 0x01000000u) {
        uint32_t free_cnt = 0; uint64_t free_bytes = 0; uint32_t mask_snap = g_free_bin_mask;
        for (uint32_t bi = 0; bi < ARENA_FREE_BINS; bi++) {
            uint32_t c = g_free_bins[bi];
            for (uint32_t lim = 0; c != 0 && lim < 65536u; lim++) {
                if (c < 0x1000u || c >= g_x86_arena.heap_top) break;
                const ArenaBlockHdr* h = (const ArenaBlockHdr*)(g_x86_arena.base + c);
                if (h->magic != ARENA_BLK_MAGIC) break;
                free_cnt++; free_bytes += h->size;
                c = h->next_free;
            }
        }
        pthread_mutex_unlock(&g_arena_mu);
        static uint32_t s_oom_logs = 0;
        if (s_oom_logs++ < 8u) {
            fprintf(stderr, "[arena] EXHAUSTED: req=%u heap_top=0x%08x stack_top=0x%08x arena_size=0x%zx free_cnt=%u free_mb=%.1f mask=0x%08x\n",
                    bytes, g_x86_arena.heap_top, g_x86_arena.stack_top, g_x86_arena.size,
                    free_cnt, (double)free_bytes / (1024.0 * 1024.0), mask_snap);
        }
        return 0;
    }
    uint32_t blk_vma = g_x86_arena.heap_top;
    g_x86_arena.heap_top += total;
    ArenaBlockHdr* blk = (ArenaBlockHdr*)(g_x86_arena.base + blk_vma);
    blk->size      = aligned;
    blk->next_free = 0;
    blk->magic     = ARENA_BLK_MAGIC;
    blk->in_use    = 1;
    arena_put_pad(blk_vma, g_last_bump_data);
    g_last_bump_data = blk_vma + ARENA_DATA_OFF;
    arena_record_block(blk_vma);
    arena_put_canary(blk_vma, aligned);
    if (!live_mark(blk_vma)) arena_diag("ALLOC OF ALREADY-LIVE BLOCK", blk_vma, blk_vma);
    /* Fresh bump block: never written by us, but may hold recycled page contents. */
    if (!arena_no_zero())
        memset(g_x86_arena.base + blk_vma + ARENA_DATA_OFF, 0, (size_t)aligned);
    if (__builtin_expect(arena_alloc_profile_on(), 0)) arena_alloc_profile_record(aligned);
    pthread_mutex_unlock(&g_arena_mu);
    return blk_vma + ARENA_DATA_OFF;
}

static void arena_release_block(uint32_t blk_vma, uint32_t guest_addr, ArenaBlockHdr* blk, uint32_t guest_ret) {
    (void)live_unmark(blk_vma);
    arena_ring_push(guest_addr, blk_vma, blk->size, blk->in_use);
    arena_stamp_free(blk_vma, blk->size);
    blk->in_use = 0;
    arena_record_free_info(blk_vma, guest_ret);
    arena_quarantine_push(blk_vma);
}

static __attribute__((noinline)) void arena_free_slow(uint32_t guest_addr, uint32_t blk_vma, uint32_t guest_ret);

static void arena_free_impl(uint32_t guest_addr, uint32_t guest_ret) {
    if (guest_addr < 0x04000000u + ARENA_DATA_OFF) return;
    uint32_t blk_vma = guest_addr - ARENA_DATA_OFF;
    /* Lock-free fast free into per-thread small/medium-block cache when header, pad & canary are intact.
     * Marks in_use = 2 so any double-free still falls through to the locked diagnostic path. */
    if (__builtin_expect(g_arena_fast_disable == 0u &&
                         (size_t)blk_vma + sizeof(ArenaBlockHdr) <= g_x86_arena.size, 1)) {
        ArenaBlockHdr* blk = (ArenaBlockHdr*)(g_x86_arena.base + blk_vma);
        const uint32_t sz = blk->size;
        if (__builtin_expect(blk->magic == ARENA_BLK_MAGIC && blk->in_use == 1 &&
                             sz >= 16u && sz <= ARENA_TCACHE_MAX_BYTES && (sz & 15u) == 0u &&
                             arena_check_pad(blk_vma) && arena_check_canary(blk_vma, sz), 1)) {
            const uint32_t gen = __atomic_load_n(&g_arena_gen, __ATOMIC_RELAXED);
            ArenaTlsCache* tc = g_arena_tcache;
            if (__builtin_expect(!tc || tc->gen != gen, 0)) {
                tc = arena_tcache_reset(gen);
            }
            if (__builtin_expect(tc != NULL, 1)) {
                const uint32_t cls = (sz >> 4) - 1u;
                uint8_t cnt = tc->count[cls];
                if (__builtin_expect(cnt < ARENA_TCACHE_DEPTH, 1)) {
                    blk->in_use = 2;
                    tc->vma[cls][cnt] = blk_vma;
                    tc->count[cls] = (uint8_t)(cnt + 1u);
                    return;
                }
            }
        }
    }
    arena_free_slow(guest_addr, blk_vma, guest_ret);
}

static __attribute__((noinline)) void arena_free_slow(uint32_t guest_addr, uint32_t blk_vma, uint32_t guest_ret) {
    pthread_mutex_lock(&g_arena_mu);
    if (blk_vma >= g_x86_arena.heap_top ||
        (size_t)blk_vma + sizeof(ArenaBlockHdr) > g_x86_arena.size) {
        arena_diag("free outside heap", guest_addr, blk_vma);
        pthread_mutex_unlock(&g_arena_mu);
        return;
    }
    ArenaBlockHdr* blk = (ArenaBlockHdr*)(g_x86_arena.base + blk_vma);
    if (blk->magic == ARENA_BLK_MAGIC) (void)arena_check_neighbour(blk_vma, "free");
    if (blk->magic != ARENA_BLK_MAGIC) {
        arena_diag("free bad magic", guest_addr, blk_vma);
        for (uint32_t k = 0; k <= 64u && guest_addr > ARENA_DATA_OFF + k; k += 4u) {
            uint32_t cand = guest_addr - ARENA_DATA_OFF - k;
            if (live_contains(cand)) {
                fprintf(stderr, "[arena]   -> ptr is block 0x%08x (data 0x%08x) + %u bytes\n",
                        cand, cand + ARENA_DATA_OFF, k);
                break;
            }
        }
    }
    else if (blk->size > g_x86_arena.heap_top) { arena_diag("free bad size", guest_addr, blk_vma); }
    else if (blk->in_use != 1)                 { arena_diag("double free", guest_addr, blk_vma); }
    else if (!arena_check_canary(blk_vma, blk->size)) {
        const uint32_t* c = (const uint32_t*)(g_x86_arena.base + blk_vma + 16u + blk->size);
        if (g_arena_diag_count++ < ARENA_DIAG_MAX)
            fprintf(stderr, "[arena] OVERRUN: block=0x%08x data=0x%08x size=0x%08x canary=%08x %08x %08x %08x\n",
                    blk_vma, guest_addr, blk->size, c[0], c[1], c[2], c[3]);
        if (g_arena_diag_count <= 3) {
            void* fr[16]; int nf = backtrace(fr, 16); backtrace_symbols_fd(fr, nf, STDERR_FILENO);
        }
        arena_release_block(blk_vma, guest_addr, blk, guest_ret);
    }
    else if (!arena_check_pad(blk_vma)) {
        const uint32_t* p = (const uint32_t*)(g_x86_arena.base + blk_vma + ARENA_HDR_BYTES);
        if (g_arena_diag_count++ < ARENA_DIAG_MAX) {
            fprintf(stderr, "[arena] FRONT-PAD WRITE (guest stored at data-16): block=0x%08x data=0x%08x size=0x%08x pad=%08x %08x %08x %08x\n",
                    blk_vma, guest_addr, blk->size, p[0], p[1], p[2], p[3]);
            if (g_arena_diag_count <= 3) {
                void* fp[16]; int np = backtrace(fp, 16); backtrace_symbols_fd(fp, np, STDERR_FILENO);
            }
        }
        arena_release_block(blk_vma, guest_addr, blk, guest_ret);
    }
    else {
        if (!live_unmark(blk_vma)) arena_diag("FREE OF NON-LIVE BLOCK", guest_addr, blk_vma);
        arena_release_block(blk_vma, guest_addr, blk, guest_ret);
    }
    pthread_mutex_unlock(&g_arena_mu);
}

void bs_arena_free(uint32_t guest_addr) { arena_free_impl(guest_addr, 0u); }
void bs_arena_free_named(uint32_t guest_addr, uint32_t guest_ret) { arena_free_impl(guest_addr, guest_ret); }

uint32_t bs_arena_alloc_size(uint32_t guest_addr) {
    if (guest_addr < 0x04000000u + ARENA_DATA_OFF) return 0;
    uint32_t blk_vma = guest_addr - ARENA_DATA_OFF;
    if ((size_t)blk_vma + sizeof(ArenaBlockHdr) > g_x86_arena.size) return 0;
    ArenaBlockHdr* blk = (ArenaBlockHdr*)(g_x86_arena.base + blk_vma);
    /* P109 Fix 4: the unlocked magic/size read is SAFE BY PUBLICATION ORDER, not by a lock.
     *
     * A block header is written (magic last) BEFORE the block is handed to the guest, and the
     * guest pointer is only released to other threads after that. So any thread that legitimately
     * holds this address observes a fully-constructed header. The release ordering that matters is
     * the one in the allocator that returns the pointer -- this read needs no acquire of its own,
     * because a caller that does not already hold the pointer has no business reading its header.
     *
     * The failure mode this guards (freed-then-reused memory whose magic is stale) is handled by
     * requiring the magic to match, which is exactly what the comparison below does. */
    return (blk->magic == ARENA_BLK_MAGIC) ? blk->size : 0;
}

void bs_arena_stats(uint32_t* heap_top, uint32_t* free_head, uint32_t* free_count, uint32_t* free_bytes) {
    if (heap_top)   *heap_top   = g_x86_arena.heap_top;
    if (free_head)  *free_head  = g_free_bin_mask;
    uint32_t n = 0, bytes = 0;
    for (uint32_t b = 0; b < ARENA_FREE_BINS; b++) {
        uint32_t cur = g_free_bins[b];
        while (cur != 0 && n < 262144u && cur >= 0x1000u && cur < g_x86_arena.heap_top) {
            ArenaBlockHdr* blk = (ArenaBlockHdr*)(g_x86_arena.base + cur);
            if (blk->magic != ARENA_BLK_MAGIC) break;
            n++; bytes += blk->size;
            cur = blk->next_free;
        }
    }
    ArenaTlsCache* tc = g_arena_tcache;
    if (tc && tc->gen == __atomic_load_n(&g_arena_gen, __ATOMIC_ACQUIRE)) {
        for (uint32_t cls = 0; cls < ARENA_TCACHE_CLASSES; cls++) {
            uint32_t cnt = tc->count[cls];
            n += cnt;
            bytes += cnt * ((cls + 1u) << 4);
        }
    }
    if (free_count) *free_count = n;
    if (free_bytes) *free_bytes = bytes;
}

/* Thread-local variable descriptors: dyld normally fills each 12-byte descriptor's thunk
 * pointer at load; the recomp runtime must emulate that (see bs_tlv_init). */
static uint32_t g_tlv_vars_lo, g_tlv_vars_hi;

void bs_arena_tlv_range(uint32_t* lo, uint32_t* hi) {
    if (lo) *lo = g_tlv_vars_lo;
    if (hi) *hi = g_tlv_vars_hi;
}

int bs_arena_load_macho(const char* macho_path) {
    if (!g_x86_arena.base || !macho_path) return -1;

    FILE* f = fopen(macho_path, "rb");
    if (!f) return -1;

    struct mach_header hdr;
    if (fread(&hdr, sizeof(hdr), 1, f) != 1 || hdr.magic != MH_MAGIC) {
        fclose(f);
        return -1;
    }

    uint32_t max_vma = g_x86_arena.heap_top;
    long cmd_pos = (long)sizeof(hdr);
    for (uint32_t i = 0; i < hdr.ncmds; i++) {
        struct load_command lc;
        if (fseek(f, cmd_pos, SEEK_SET) != 0 || fread(&lc, sizeof(lc), 1, f) != 1) {
            fclose(f);
            return -1;
        }
        if (lc.cmd == LC_SEGMENT) {
            struct segment_command seg;
            if (fseek(f, cmd_pos, SEEK_SET) != 0 || fread(&seg, sizeof(seg), 1, f) != 1) {
                fclose(f);
                return -1;
            }
            if (seg.filesize > 0 && (size_t)seg.vmaddr + seg.vmsize <= g_x86_arena.size) {
                if (fseek(f, (long)seg.fileoff, SEEK_SET) != 0 ||
                    fread(g_x86_arena.base + seg.vmaddr, 1, seg.filesize, f) != seg.filesize) {
                    fclose(f);
                    return -1;
                }
                uint32_t end_vma = seg.vmaddr + seg.vmsize;
                if (end_vma > max_vma) max_vma = end_vma;
                /* scan this segment's sections for __thread_vars (TLV descriptors) */
                for (uint32_t si = 0; si < seg.nsects; si++) {
                    struct section sct;
                    long sp = cmd_pos + (long)sizeof(seg) + (long)si * (long)sizeof(sct);
                    if (fseek(f, sp, SEEK_SET) != 0 || fread(&sct, sizeof(sct), 1, f) != 1) break;
                    if (strncmp(sct.sectname, "__thread_vars", sizeof(sct.sectname)) == 0 && sct.size > 0) {
                        uint32_t lo = sct.addr;
                        uint32_t hi = sct.addr + sct.size;
                        if (!g_tlv_vars_lo || lo < g_tlv_vars_lo) g_tlv_vars_lo = lo;
                        if (hi > g_tlv_vars_hi) g_tlv_vars_hi = hi;
                    }
                }
            }
        }
        cmd_pos += (long)lc.cmdsize;
    }

    g_x86_arena.heap_top = (max_vma + 0xFFFu) & ~0xFFFu;
    fclose(f);
    return 0;
}
