#define _XOPEN_SOURCE 700
#include "x86_arena.h"
#include "recomp_runtime.h"
#include "thunk_bridge.h"
#include <signal.h>
#include <sys/stat.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <ucontext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>

extern void bs_recomp_register_x86_shards(void);
extern void bs_register_x86_extra_000(void);
extern void bs_register_x86_extra_002(void);
extern void bs_fs_file_stats(void);
extern void bs_fs_carbon_stats(void);

static X86Cpu* g_crash_cpu = NULL;
static int g_crash_ctx_on = 0;
static IOPMAssertionID g_no_display_sleep = 0;

/* A sleeping display makes macOS block/throttle the first GL swap, which wedges the render thread
 * and stalls boot (observed: boot froze after exactly one swap until the display woke). A game
 * asserts "no display sleep" for the same reason; unattended soaks must not depend on ambient
 * display state. */
static void hold_display_awake(void) {
    IOReturn rc = IOPMAssertionCreateWithName(kIOPMAssertionTypeNoDisplaySleep,
                                             kIOPMAssertionLevelOn,
                                             CFSTR("BioShock Infinite ARM64 recomp runner"),
                                             &g_no_display_sleep);
    if (rc == kIOReturnSuccess) {
        fprintf(stderr, "[runner] holding display awake (IOPM assertion %u)\n", (unsigned)g_no_display_sleep);
    } else {
        fprintf(stderr, "[runner] WARNING: could not assert no-display-sleep (rc=0x%x); soak may stall\n", (unsigned)rc);
    }
}

/* ---- Async-signal-safe reporter -------------------------------------------------------------
 * A corrupt heap can kill fprintf()/backtrace() themselves and swallow the report (observed: a run
 * died with no SIGNAL line).  Everything below is write(2) on a preallocated buffer plus direct
 * reads of process/arena memory - no malloc, no locks, no stdio. */
static char   g_cbuf[8192];
static size_t g_clen = 0;

static void cb_flush(void) {
    if (g_clen) {
        ssize_t written = write(STDERR_FILENO, g_cbuf, g_clen);
        (void)written;
        g_clen = 0;
    }
}
static void cb_str(const char* s) {
    while (*s && g_clen < sizeof(g_cbuf) - 1u) g_cbuf[g_clen++] = *s++;
}
static void cb_hex(uint32_t v) {
    static const char digits[] = "0123456789abcdef";
    cb_str("0x");
    for (int shift = 28; shift >= 0; shift -= 4) {
        if (g_clen < sizeof(g_cbuf) - 1u) g_cbuf[g_clen++] = digits[(v >> shift) & 0xFu];
    }
}
static void cb_dec(uint32_t v) {
    char tmp[12];
    int i = 11;
    tmp[11] = '\0';
    if (v == 0u) { cb_str("0"); return; }
    while (v != 0u && i > 0) { tmp[--i] = (char)('0' + (v % 10u)); v /= 10u; }
    cb_str(&tmp[i]);
}
static void cb_hex64(uintptr_t v) {
    char tmp[20];
    int i = 19;
    tmp[19] = 0;
    if (v == 0u) { cb_str("0"); return; }
    while (v != 0u && i > 0) {
        unsigned d = (unsigned)(v & 0xFu);
        tmp[--i] = (char)(d < 10u ? ('0' + d) : ('a' + (int)d - 10));
        v >>= 4;
    }
    cb_str(&tmp[i]);
}

static void cb_endl(void) {
    if (g_clen < sizeof(g_cbuf) - 1u) g_cbuf[g_clen++] = '\n';
    cb_flush();
}

int main(int argc, char** argv);

static void on_crash(int sig, siginfo_t* info, void* ctx) {
    /* R181: Fast-path dirty-page write-watch for large write-only GL shadow buffers.
     * Async-signal-safe: mprotect(PROT_READ|PROT_WRITE) + atomic dirty-bit set, zero locks/stdio. */
    if ((sig == SIGSEGV || sig == SIGBUS) && info && info->si_addr) {
        extern int bs_gl_watch_handle_fault(void* fault_addr);
        if (bs_gl_watch_handle_fault(info->si_addr)) return;
    }
    /* The watchdog ends most runs, so the engine's command line (set inside GuardedMain)
     * is only readable here -- after the guest stored it, before the process dies. */
    const char* sig_label = "";
    switch (sig) {
        case SIGALRM: sig_label = " (SIGALRM watchdog; set X86_ALARM=0 to disable)"; break;
        case SIGSEGV: sig_label = " (SIGSEGV)"; break;
        case SIGBUS:  sig_label = " (SIGBUS)";  break;
        case SIGABRT: sig_label = " (SIGABRT)"; break;
        case SIGILL:  sig_label = " (SIGILL)";  break;
        case SIGFPE:  sig_label = " (SIGFPE)";  break;
        case SIGTRAP: sig_label = " (SIGTRAP)"; break;
        default: break;
    }
    cb_str("[x86-trap] SIGNAL "); cb_dec((uint32_t)sig);
    cb_str(sig_label);
    cb_str(" at fault_addr="); cb_hex((uint32_t)(uintptr_t)info->si_addr);
    cb_str(" arena="); cb_hex((uint32_t)(uintptr_t)g_x86_arena.base);
    cb_str(".."); cb_hex((uint32_t)(uintptr_t)(g_x86_arena.base + g_x86_arena.size));
    cb_endl();

    /* Host PC/LR: names the lifted function whose body faulted (symbolize offline with
     * atos -o build/x86_trap_runner). Guest eip is NOT maintained per instruction, so this is
     * the only reliable "where" for a wild memory access. */
    if (ctx) {
        ucontext_t* uc = (ucontext_t*)ctx;
        cb_str("[host] pc="); cb_hex64((uintptr_t)uc->uc_mcontext->__ss.__pc);
        cb_str(" lr="); cb_hex64((uintptr_t)uc->uc_mcontext->__ss.__lr);
        cb_str(" sp="); cb_hex64((uintptr_t)uc->uc_mcontext->__ss.__sp);
        cb_str(" fp="); cb_hex64((uintptr_t)uc->uc_mcontext->__ss.__fp);
        /* ASLR slide reference so the faulting PC can be symbolized offline. */
        cb_str(" main="); cb_hex64((uintptr_t)&main);
        cb_endl();
    }

    extern __thread X86Cpu* g_x86_current_cpu;
    X86Cpu* tls_cpu = g_x86_current_cpu;
    X86Cpu* cpu = tls_cpu ? tls_cpu : g_crash_cpu;
    if (cpu) {
        static const char* names[8] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
        const uint32_t values[8] = { cpu->eax, cpu->ecx, cpu->edx, cpu->ebx,
                                     cpu->esp, cpu->ebp, cpu->esi, cpu->edi };
        cb_str("[x86-trap] src="); cb_str(tls_cpu ? "tls" : "main");
        for (int i = 0; i < 8; i++) { cb_str(" "); cb_str(names[i]); cb_str("="); cb_hex(values[i]); }
        cb_endl();

        uint32_t heap_top = 0, free_head = 0, free_count = 0, free_bytes = 0;
        bs_arena_stats(&heap_top, &free_head, &free_count, &free_bytes);
        cb_str("[x86-trap] arena heap_top="); cb_hex(heap_top);
        cb_str(" free_head="); cb_hex(free_head);
        cb_str(" free_blocks="); cb_dec(free_count);
        cb_str(" free_bytes="); cb_hex(free_bytes);
        cb_endl();

        /* Loader-progress evidence: are the completion semaphores being signaled at all? */
        {
            extern void bs_sem_stats(unsigned long* waits, unsigned long* signals, unsigned long* blocks);
            unsigned long sem_w = 0, sem_s = 0, sem_b = 0;
            bs_sem_stats(&sem_w, &sem_s, &sem_b);

            {
                extern int bs_thunk_hist_distinct(void);
                extern int bs_thunk_hist_top(uint32_t* vmas, uint32_t* counts, int n);
                extern const char* bs_thunk_name(uint32_t vma);
                uint32_t tv[10], tc[10];
                int tn = bs_thunk_hist_top(tv, tc, 10);
                cb_str("[thunks] distinct="); cb_dec((uint32_t)bs_thunk_hist_distinct());
                cb_endl();
                {
                    extern unsigned long bs_loader_create_count(void);
                    extern void bs_loader_thread_split(unsigned long*, unsigned long*);
                    unsigned long lm = 0, lw = 0;
                    bs_loader_thread_split(&lm, &lw);
                    cb_str("[loader] CreateLoader calls="); cb_dec((uint32_t)bs_loader_create_count());
                    {
                        extern void bs_outer_loop_counts(unsigned long*, unsigned long*);
                        unsigned long cl = 0, lp = 0;
                        bs_outer_loop_counts(&cl, &lp);
                        cb_str(" cfgLoader="); cb_dec((uint32_t)cl);
                        cb_str(" loadPass="); cb_dec((uint32_t)lp);
                    }
                    cb_str(" main="); cb_dec((uint32_t)lm);
                    cb_str(" worker="); cb_dec((uint32_t)lw);
                    cb_endl();
                }
                {
                    extern int bs_reader_caller_top(uint32_t* callers, uint32_t* counts, int n);
                    uint32_t rc[8], rn[8];
                    int rcount = bs_reader_caller_top(rc, rn, 8);
                    for (int ri = 0; ri < rcount; ri++) {
                        cb_str("[readercaller] "); cb_hex(rc[ri]);
                        cb_str(" n="); cb_dec(rn[ri]);
                        cb_endl();
                    }
                }
                {
                    extern int bs_tolower_caller_top(uint32_t* callers, uint32_t* counts, int n);
                    uint32_t lc[8], ln[8];
                    int lcount = bs_tolower_caller_top(lc, ln, 8);
                    for (int li = 0; li < lcount; li++) {
                        cb_str("[tolowercaller] "); cb_hex(lc[li]);
                        cb_str(" n="); cb_dec(ln[li]);
                        cb_endl();
                    }
                }
                {
                    extern int bs_guest_hist_distinct(void);
                    extern int bs_guest_hist_top(uint32_t* vmas, uint32_t* counts, int n);
                    uint32_t gv[24], gc[24];
                    int gn = bs_guest_hist_top(gv, gc, 24);
                    cb_str("[guest] sampled=1/64 distinct=");
                    cb_dec((uint32_t)bs_guest_hist_distinct());
                    cb_endl();
                    for (int gi = 0; gi < gn; gi++) {
                        cb_str("[guesttop] "); cb_hex(gv[gi]);
                        cb_str(" n="); cb_dec(gc[gi]);
                        cb_endl();
                    }
                }
                for (int ti = 0; ti < tn; ti++) {
                    cb_str("[thunktop] "); cb_hex(tv[ti]);
                    cb_str(" n="); cb_dec(tc[ti]);
                    cb_str(" "); cb_str(bs_thunk_name(tv[ti]) ? bs_thunk_name(tv[ti]) : "?");
                    cb_endl();
                }
            }            {
                extern void bs_fs_stats(unsigned long* opens, unsigned long* sizes,
                                        unsigned long* reads, unsigned long* writes);
                unsigned long fo = 0, fs = 0, fr = 0, fw = 0;
                bs_fs_stats(&fo, &fs, &fr, &fw);
                cb_str("[fs] opens="); cb_dec((uint32_t)fo);
                cb_str(" sizes="); cb_dec((uint32_t)fs);
                cb_str(" reads="); cb_dec((uint32_t)fr);
                cb_str(" writes="); cb_dec((uint32_t)fw);
                cb_endl();
            }
            cb_str("[sem] waits="); cb_dec((uint32_t)sem_w);
            cb_str(" signals="); cb_dec((uint32_t)sem_s);
            cb_str(" blocks="); cb_dec((uint32_t)sem_b);
            cb_endl();
            {
                extern int bs_sem_top(uint32_t* callers, unsigned long* tids, unsigned long* waits,
                                      unsigned long* sigs, uint32_t* sems, uint32_t* owners, int n);
                uint32_t c[8], sems[8], owners[8]; unsigned long tids[8], w[8], sg[8];
                int n = bs_sem_top(c, tids, w, sg, sems, owners, 8);
                for (int i = 0; i < n; i++) {
                    cb_str("[semtop] caller="); cb_hex(c[i]);
                    cb_str(" tid="); cb_hex((uint32_t)tids[i]);
                    cb_str(" w="); cb_dec((uint32_t)w[i]);
                    cb_str(" s="); cb_dec((uint32_t)sg[i]);
                    cb_str(" sem="); cb_hex(sems[i]);
                    cb_str(" owner="); cb_hex(owners[i]);
                    cb_endl();
                }
            }
        }

        if (cpu->esp >= 0x1000u && (size_t)cpu->esp + 4u <= g_x86_arena.size) {
            cb_str("[guest] sig="); cb_dec((uint32_t)sig);
            cb_str(sig == SIGALRM ? "(SIGALRM)" : sig == SIGSEGV ? "(SIGSEGV)" :
                   sig == SIGBUS  ? "(SIGBUS)"  : sig == SIGABRT ? "(SIGABRT)" :
                   sig == SIGILL  ? "(SIGILL)"  : sig == SIGTRAP ? "(SIGTRAP)" : "");
            cb_str(" eip="); cb_hex(cpu->eip);
            if (cpu->eip == 0u) cb_str("(untracked)");
            cb_str(" esp="); cb_hex(cpu->esp);
            cb_str(" ebp="); cb_hex(cpu->ebp);
            cb_str(" [esp]="); cb_hex(MEM32(cpu->esp));
            cb_endl();
        }
        if (g_crash_ctx_on && sig != SIGALRM) {
            cb_str("[crash-ctx] eax="); cb_hex(cpu->eax);
            cb_str(" ebx="); cb_hex(cpu->ebx);
            cb_str(" ecx="); cb_hex(cpu->ecx);
            cb_str(" edx="); cb_hex(cpu->edx);
            cb_str(" esi="); cb_hex(cpu->esi);
            cb_str(" edi="); cb_hex(cpu->edi);
            if (info && info->si_addr && g_x86_arena.base) {
                uintptr_t fa = (uintptr_t)info->si_addr;
                uintptr_t ab = (uintptr_t)g_x86_arena.base;
                if (fa >= ab && (fa - ab) < 0x100000000ULL) {
                    cb_str(" fault_vma="); cb_hex((uint32_t)(fa - ab));
                }
            }
            cb_endl();
            if (cpu->ebp >= 0x1000u && (size_t)cpu->ebp + 24u <= g_x86_arena.size) {
                cb_str("[crash-ctx] args [ebp+8]="); cb_hex(MEM32(cpu->ebp + 8u));
                cb_str(" [ebp+12]="); cb_hex(MEM32(cpu->ebp + 12u));
                cb_str(" [ebp+16]="); cb_hex(MEM32(cpu->ebp + 16u));
                cb_str(" [ebp+20]="); cb_hex(MEM32(cpu->ebp + 20u));
                cb_endl();
            }
        }
        uint32_t ebp = cpu->ebp;
        for (int i = 0; i < 16; i++) {
            if (ebp < 0x1000u || (size_t)ebp + 8u > g_x86_arena.size) break;
            uint32_t prev_frame = MEM32(ebp);
            uint32_t ret_addr   = MEM32(ebp + 4u);
            cb_str("[guest]   #"); cb_dec((uint32_t)i);
            cb_str(" ebp="); cb_hex(ebp);
            cb_str(" ret="); cb_hex(ret_addr);
            cb_endl();
            if (ret_addr < 0x1000u || prev_frame <= ebp) break;
            ebp = prev_frame;
        }
    }
    cb_str("[x86-trap] (handler is write(2)-only; file-I/O totals are printed by the arena fail-fast)\n");
    cb_endl();
    _exit(128 + sig);
}

/* Resolve the guest Mach-O without baking one install path into the runner.
 * Order: argv[1] > BS_MACHO_PATH > the default Steam install for this machine. */
static const char* resolve_macho_path(int argc, char** argv) {
    static char fallback[2048];
    /* With BS_GUEST_ARGV=1, argv[1..] are guest switches, not a binary path: only treat
     * argv[1] as the Mach-O when it actually looks like a path. */
    const char* ga_env = getenv("BS_GUEST_ARGV");
    const int argv_is_guest = (ga_env && ga_env[0] == '1');
    const char* explicit_path = (argc > 1 && !argv_is_guest) ? argv[1] : getenv("BS_MACHO_PATH");
    if (explicit_path && explicit_path[0]) return explicit_path;
    const char* home = getenv("HOME");
    snprintf(fallback, sizeof(fallback),
             "%s/Library/Application Support/Steam/steamapps/common/BioShock Infinite/"
             "BioShock3.app/Contents/MacOS/BioShock3",
             home ? home : "");
    return fallback;
}

/* The engine resolves content paths relative to GameData ("..\..\XGame\..."), so derive it from
 * the executable location and enter it. Silently keeps the caller's cwd when it cannot be derived. */
static void enter_game_data_cwd(const char* macho_path) {
    const char* contents = strstr(macho_path, "/Contents/");
    if (!contents || contents == macho_path) return;
    size_t prefix_len = (size_t)(contents - macho_path);
    char game_data[2048];
    if (prefix_len > sizeof(game_data) - 20u) return;
    memcpy(game_data, macho_path, prefix_len);
    snprintf(game_data + prefix_len, sizeof(game_data) - prefix_len, "/Contents/GameData");
    struct stat st;
    if (stat(game_data, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    if (chdir(game_data) == 0) fprintf(stderr, "[runner] cwd -> %s\n", game_data);
}


/* Make Steamworks + Shift+Tab overlay active by default even when x86_trap_runner is launched
 * directly instead of via tools/run_with_steam.sh. Re-execs once with DYLD_INSERT_LIBRARIES
 * pointing at Steam's arm64 gameoverlayrenderer.dylib unless BS_STEAM_OVERLAY=0 or BS_STEAM_LIVE=0. */
static void bs_maybe_reexec_with_steam_overlay(char** argv) {
    const char* live = getenv("BS_STEAM_LIVE");
    if (live && strcmp(live, "0") == 0) return;
    setenv("SteamAppId", "8870", 0);
    setenv("SteamGameId", "8870", 0);
    const char* ov = getenv("BS_STEAM_OVERLAY");
    if (ov && strcmp(ov, "0") == 0) return;
    const char* done = getenv("BS_STEAM_OVERLAY_REEXEC");
    if (done && strcmp(done, "1") == 0) return;
    const char* cur_dyld = getenv("DYLD_INSERT_LIBRARIES");
    if (cur_dyld && strstr(cur_dyld, "gameoverlayrenderer.dylib")) return;
    char dylib_buf[1024];
    const char* dylib = getenv("BS_STEAM_OVERLAY_DYLIB");
    if (!dylib || !dylib[0]) {
        const char* home = getenv("HOME");
        if (!home || !home[0]) return;
        int n = snprintf(dylib_buf, sizeof(dylib_buf),
                         "%s/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/gameoverlayrenderer.dylib",
                         home);
        if (n <= 0 || (size_t)n >= sizeof(dylib_buf)) return;
        dylib = dylib_buf;
    }
    if (access(dylib, R_OK) != 0) return;
    char new_dyld[2048];
    if (cur_dyld && cur_dyld[0]) {
        int n = snprintf(new_dyld, sizeof(new_dyld), "%s:%s", dylib, cur_dyld);
        if (n <= 0 || (size_t)n >= sizeof(new_dyld)) return;
    } else {
        int n = snprintf(new_dyld, sizeof(new_dyld), "%s", dylib);
        if (n <= 0 || (size_t)n >= sizeof(new_dyld)) return;
    }
    char exe_buf[2048];
    uint32_t exe_sz = (uint32_t)sizeof(exe_buf);
    const char* exe_path = (_NSGetExecutablePath(exe_buf, &exe_sz) == 0) ? exe_buf : argv[0];
    setenv("DYLD_INSERT_LIBRARIES", new_dyld, 1);
    setenv("BS_STEAM_OVERLAY_REEXEC", "1", 1);
    execv(exe_path, argv);
}

int main(int argc, char** argv) {
    bs_maybe_reexec_with_steam_overlay(argv);
    /* Alternate signal stack: a corrupted/overflowed host stack must not prevent the report. */
    static char altstack[64u * 1024u];
    stack_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.ss_sp = altstack;
    ss.ss_size = sizeof(altstack);
    (void)sigaltstack(&ss, NULL);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGALRM, &sa, NULL);

    /* X86_ALARM=0 disables the watchdog; absent keeps the 5 s default; other values are seconds. */
    const char* alarm_env = getenv("X86_ALARM");
    unsigned alarm_seconds = alarm_env ? (unsigned)strtoul(alarm_env, NULL, 10) : 5u;
    if (alarm_env && alarm_seconds == 0u) {
        fprintf(stderr, "[x86-trap] watchdog=disabled (X86_ALARM=0)\n");
    } else {
        fprintf(stderr, "[x86-trap] watchdog=%us (override with X86_ALARM)\n", alarm_seconds);
        alarm(alarm_seconds);
    }
    { const char* cc = getenv("BS_CRASH_CTX"); g_crash_ctx_on = (cc && cc[0] == '1') ? 1 : 0; }
    hold_display_awake();

    /* BS_ARENA_MB overrides the arena size; default 3840 MiB (0xF0000000, 3.75 GiB) is the
     * maximum safe 32-bit guest address space below HANDLE_TAG (0xF0000000u), adding +768 MiB
     * headroom above the prior 3072 MiB default for heavy level/texture streaming. */
    size_t arena_bytes = 0xF0000000u;
    const char* arena_mb = getenv("BS_ARENA_MB");
    if (arena_mb && arena_mb[0]) {
        char* arena_end = NULL;
        unsigned long arena_mb_value = strtoul(arena_mb, &arena_end, 10);
        if (arena_end != arena_mb && *arena_end == '\0' && arena_mb_value > 0u && arena_mb_value <= 3840u) {
            arena_bytes = (size_t)arena_mb_value * 1024u * 1024u;
            fprintf(stderr, "[runner] arena size=%lu MB (BS_ARENA_MB)\n", arena_mb_value);
        }
    } else {
        fprintf(stderr, "[runner] arena size=%zu MB (default max below 0xF0000000 HANDLE_TAG)\n",
                arena_bytes / (1024u * 1024u));
    }
    bs_arena_init(arena_bytes);
    const char* bin_path = resolve_macho_path(argc, argv);
    enter_game_data_cwd(bin_path);
    bs_arena_load_macho(bin_path);
    { extern void bs_tlv_init(void); bs_tlv_init(); }
    /* ORDER MATTERS: recomp_register OVERWRITES on a duplicate guest address
     * (recomp_runtime.c:31), so the LAST registration for an address wins.
     *
     * The thunk/probe layer therefore has to come LAST: it wraps guest functions the shards
     * already registered (BS_SKIPLOAD at 0x00f76bde, BS_ASRT at 0x00052481) as well as one
     * deliberate non-probe override (0x0090f11c, the startup-movies answer, whose comment says
     * it is registered so indirect vtable dispatch hits it). With recomp_register_thunks()
     * first, every one of those wrappers was immediately overwritten by the shard body and was
     * silently dead -- which is why a wrapper that logged nothing told us nothing.
     *
     * Generated thunks are unaffected by the move: none of the 1037 addresses they register
     * collides with a shard or extra-shard target (checked), so only real wrappers change. */
    bs_recomp_register_x86_shards();
    bs_register_x86_extra_000();
    bs_register_x86_extra_002();
    recomp_register_thunks();
    { extern void bs_register_eh_wrappers(void); bs_register_eh_wrappers(); }
    /* Make the order visible in a log rather than assumed: with BS_REGORD=1 report how many
     * entries the thunk table holds after the move. Uses the registry's own counter
     * (bs_thunk_count, thunk_table_gen.c:1158) -- no new global. */
    { const char* ro = getenv("BS_REGORD");
      if (ro && ro[0] == '1') {
          extern uint32_t bs_thunk_count(void);
          fprintf(stderr, "[regord] thunks after shards: thunks=%u\n", (unsigned)bs_thunk_count());
          fflush(stderr);
      } }

    /* BS_ARGS overrides the guest command line (ASCII in, UTF-16 in the arena), so engine
     * switches and map URLs can be tried without rebuilding - each attempt otherwise costs a
     * multi-minute ThinLTO relink. */
    uint32_t cmdline_vma = bs_arena_alloc(512);
    {
        /* BS_GUEST_ARGV=1 forwards our own argv[1..] (excluding the Mach-O path) verbatim,
         * so an engine switch can be tried by typing it on the command line instead of
         * rebuilding. BS_ARGS / BS_START_MAP take precedence when set, and WITHOUT this
         * knob the guest sees exactly what it always saw -- every existing control arm
         * stays valid. */
        const char* args = getenv("BS_ARGS");
        const char* ascii = (args && *args) ? args : "BioShock3 -forcePretendUserHasDX10Card";
        static char forwarded_argv[512];
        const char* ga = getenv("BS_GUEST_ARGV");
        /* argv[1] is the FIRST guest switch (the Mach-O path comes from
         * resolve_macho_path's fallback unless explicitly given), so forward from 1. */
        if (ga && ga[0] == '1' && !(args && *args) && argc > 1) {
            size_t used = (size_t)snprintf(forwarded_argv, sizeof(forwarded_argv), "BioShock3");
            for (int i = 1; i < argc && used + 1u < sizeof(forwarded_argv); ++i) {
                const int w = snprintf(forwarded_argv + used, sizeof(forwarded_argv) - used,
                                       " %s", argv[i]);
                if (w < 0) break;
                used += (size_t)w;
                if (used >= sizeof(forwarded_argv)) { used = sizeof(forwarded_argv) - 1u; break; }
            }
            forwarded_argv[sizeof(forwarded_argv) - 1u] = '\0';
            ascii = forwarded_argv;
        }
        /* BS_START_MAP takes precedence: UE3 reads the first token after the executable as a
         * map URL (e.g. "Master_P?GoTo=S_Light_P" from shipped DefaultGame.ini). A '?' URL is
         * complete and passed verbatim; a bare map keeps the usual DX10 spoof. */
        const char* start_map = getenv("BS_START_MAP");
        if (start_map && *start_map) {
            char start_map_cmdline[512];
            int len = snprintf(start_map_cmdline, sizeof(start_map_cmdline), "BioShock3 %s%s",
                               start_map, strchr(start_map, '?') ? "" : " -forcePretendUserHasDX10Card");
            if (len > 0 && (size_t)len < sizeof(start_map_cmdline)) ascii = start_map_cmdline;
        }
        wchar_t* wide = (wchar_t*)bs_arena_ptr(cmdline_vma);
        size_t n = 0;
        for (; ascii[n] && n < 254u; n++) wide[n] = (wchar_t)(unsigned char)ascii[n];
        wide[n] = 0;
        fprintf(stderr, "[runner] guest cmdline: %ls\n", wide);
        /* R2: this reads the WIDE STRING OUT OF GUEST MEMORY (the arena), not our ASCII
         * buffer -- the conversion above can differ from what the engine parses.'
         * BS_GUEST_ARGV=1 turns it on; the knob is what makes the arm self-proving. */
        const char* gcmd0 = getenv("BS_GUEST_ARGV");
        if (gcmd0 && gcmd0[0] == '1') {
            char back0[256]; back0[0] = '\0';
            size_t k0 = 0u;
            for (; k0 + 1u < sizeof(back0) && k0 < 200u; ++k0) {
                const uint32_t ch = MEM32(cmdline_vma + (uint32_t)k0 * 4u);
                if (!ch) break;
                back0[k0] = (ch < 0x80u) ? (char)ch : '?';
            }
            back0[k0] = '\0';
            fprintf(stderr, "[argv#] guest_cmdline=\"%s\" from=arena 0x%08x\n", back0, cmdline_vma);
            fflush(stderr);
        }
    }

    extern void bs_x86_bind_thread_cpu(X86Cpu* cpu);
    extern void bs_x86_unbind_thread_cpu(X86Cpu* cpu);
    X86Cpu cpu = {0};
    g_crash_cpu = &cpu;
    bs_x86_bind_thread_cpu(&cpu);
    /* Leave 64 KB of mapped space above the initial ESP: guest frames legitimately read slots
     * above ESP, and an 8/16-byte access at the arena's last bytes used to SIGBUS. */
    const uint32_t guest_stack_start = (g_x86_arena.stack_top - 0x10000u) & ~15u;
    cpu.esp = guest_stack_start;

    printf("[x86-trap] Running 604 __mod_init_func constructors...\n");
    fflush(stdout);
    for (uint32_t p = 0x01a56028u; p < 0x01a56998u; p += 4u) {
        uint32_t fn = MEM32(p);
        if (!fn) continue;
        /* Darwin IA-32 ABI: esp % 16 == 0 before CALL, so esp % 16 == 12 at function entry
         * (after push ebp; mov ebp,esp, ebp % 16 == 8, which Clang relies on for 16-byte-aligned
         * stack locals and OR-instead-of-ADD address optimizations). */
        cpu.esp = guest_stack_start - 20u;
        MEM32(cpu.esp) = 0xDEAD0000u;
        x86_call(&cpu, fn);
    }

    fprintf(stderr, "[diag] after constructors: FxAllocator(malloc slot)=0x%08x FxTableBase=0x%08x\n",
            MEM32(0x01ca2a7cu), MEM32(0x01ca2a84u));
    /* Darwin IA-32 ABI: arg0 at [esp+4] must be 16-byte aligned, so esp % 16 == 12 at entry. */
    cpu.esp = guest_stack_start - 16u;
    MEM32(cpu.esp) = cmdline_vma;
    cpu.esp -= 4u; MEM32(cpu.esp) = 0xDEAD0001u;

    /* Set GIsStarted / GIsGuarded (0x01bef788) and GIsRunning (0x01a3d50c) normally set by main() before GuardedMain */
    MEM32(0x01bef788u) = 1u;
    if (MEM32(0x01a3d50cu) >= 0x1000u) MEM32(MEM32(0x01a3d50cu)) = 1u;

    /* Always write the seconds-per-tick factor before GuardedMain. Measured to persist
     * through the guest's own platform-time init (x86_sub_00863e06): build/p2_tb_verify.log
     * shows the override bits at tick dispatch, not 0/0. The host timebase is 125/3 s/tick,
     * so the correct factor is 125/(3e9) = 4.166666666666667e-8 s/tick; the old 1e-9 default
     * made game time 41.67x too slow (measured 163.146 ms wall / 3.915483 ms game,
     * 41.666 +/- 0.002). BS_NO_TIMEBASE_FIX (any value) skips the fix;
     * BS_FORCE_TIMEBASE=<number> overrides for A/B. */
    if (!getenv("BS_NO_TIMEBASE_FIX")) {
        double factor = 4.166666666666667e-8;
        const char* force_tb = getenv("BS_FORCE_TIMEBASE");
        if (force_tb && force_tb[0]) {
            char* endp = NULL;
            double override_value = strtod(force_tb, &endp);
            if (endp != force_tb && *endp == '\0') factor = override_value;
        }
        double* seconds_per_tick = (double*)bs_arena_ptr(0x01bef768u);
        if (seconds_per_tick) *seconds_per_tick = factor;
        fprintf(stderr, "[runner] timebase factor=%.17g\n", factor);
    }

    printf("[x86-trap] Entering x86_sub_0067a570 (GuardedMain)...\n");
    fflush(stdout);
    x86_call(&cpu, 0x0067a570u);
    bs_x86_unbind_thread_cpu(&cpu);
    /* R2: read the command line back out of GUEST MEMORY through the engine's own storage,
     * not from our own copy. GuardedMain (0x0067a570) takes the wchar_t* as its parameter
     * and keeps it via PTR_DAT_01a3d574 -> 0x01bdd138, which is what its switch parser
     * reads; sampling here (after the call) is when that slot is populated. */
    {
        const char* gcmd = getenv("BS_GUEST_ARGV");
        if (gcmd && gcmd[0] == '1') {
            const uint32_t slot = MEM32(0x01a3d574u);
            const uint32_t strv = (slot && slot < g_x86_arena.size) ? MEM32(slot) : 0u;
            char back[256]; back[0] = '\0';
            if (strv && (size_t)strv + 4u <= g_x86_arena.size) {
                size_t k = 0u;
                for (; k + 1u < sizeof(back) && k < 200u; ++k) {
                    const uint32_t ch = MEM32(strv + (uint32_t)k * 4u);
                    if (!ch) break;
                    back[k] = (ch < 0x80u) ? (char)ch : '?';
                }
                back[k] = '\0';
            }
            fprintf(stderr, "[argv#] guest_cmdline=\"%s\" slot=0x%08x str=0x%08x\n",
                    back, slot, strv);
            fflush(stderr);
        }
    }
    printf("[x86-trap] Exited cleanly eax=%u\n", cpu.eax);
    bs_fs_file_stats();
    bs_fs_carbon_stats();
    bs_arena_shutdown();
    if (g_no_display_sleep) IOPMAssertionRelease(g_no_display_sleep);
    return 0;
}

/* P0 arm-2 probe: non-LTO TU touch 01:24:07 */
