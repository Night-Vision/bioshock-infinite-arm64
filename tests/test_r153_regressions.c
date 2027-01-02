/**
 * test_r153_regressions.c — Headless regression tests for the R146–R158 real fixes:
 *   1. 3072 MiB guest arena default sizing + clean OOM rejection (cb6f588)
 *   2. Darwin IA-32 16-byte stack alignment on guest callbacks & worker threads (406f9fc)
 *   3. thunk_vswprintf x86-32 variadic double promotion ABI (88b914c)
 *   4. std::string::replace (_ZNSs7replaceEmmPKcm) ABI (3c4f669)
 *   5. BS_PKG_REMAP GameData-remapped base path resolution (2c4a36c)
 *
 * Runs completely headless without Steam GameData or a WindowServer display.
 */
#include "x86_arena.h"
#include "recomp_runtime.h"
#include <CoreFoundation/CoreFoundation.h>
#include "thunk_bridge.h"
#include "bink_stub.h"

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wchar.h>

/* ---- Test 2: Darwin IA-32 16-byte stack alignment ---- */
static volatile int g_qsort_calls = 0;
static volatile int g_qsort_misaligned = 0;

static void guest_qsort_cmp(X86Cpu* cpu) {
    /* On Darwin IA-32 cdecl entry, esp % 16 == 12 (i.e. (esp + 4) % 16 == 0). */
    if (((cpu->esp + 4u) & 15u) != 0u) {
        g_qsort_misaligned++;
    }
    g_qsort_calls++;
    uint32_t a_ptr = MEM32(cpu->esp + 4u);
    uint32_t b_ptr = MEM32(cpu->esp + 8u);
    uint32_t a = MEM32(a_ptr);
    uint32_t b = MEM32(b_ptr);
    cpu->eax = (a < b) ? (uint32_t)-1 : (a > b ? 1u : 0u);
    cpu->esp += 4u; /* simulate ret */
}

static volatile int g_thread_ran = 0;
static volatile int g_thread_aligned = 0;
static volatile uint32_t g_thread_seen_arg = 0;
static volatile uint32_t g_thread_self_tid = 0;

static void guest_thread_entry(X86Cpu* cpu) {
    if (((cpu->esp + 4u) & 15u) == 0u) {
        g_thread_aligned = 1;
    }
    g_thread_seen_arg = MEM32(cpu->esp + 4u);
    g_thread_self_tid = recomp_call0(0x013f0362u); /* _pthread_self */
    g_thread_ran = 1;
    cpu->eax = 0x1234u;
    cpu->esp += 4u; /* simulate ret */
}

static void test_arena_3gb_and_oom(void) {
    /* Verify 3072 MiB (0xC0000000) arena initialization, read/write, and clean OOM rejection. */
    assert(bs_arena_init(0xC0000000u) == 0);
    assert(g_x86_arena.size == (size_t)0xC0000000u);

    uint32_t p = bs_arena_alloc(4096u);
    assert(p != 0u);
    MEM32(p) = 0xDEADBEEFu;
    assert(MEM32(p) == 0xDEADBEEFu);
    bs_arena_free(p);

    /* Absurd allocation exceeding arena must fail cleanly with 0, not crash or wrap. */
    uint32_t oom = bs_arena_alloc(0xD0000000u);
    assert(oom == 0u);
}

static void test_darwin_ia32_stack_alignment(void) {
    /* 2a. thunk_qsort (0x013f038c) callback entry alignment + sorting correctness */
    x86_register(0x00881001u, guest_qsort_cmp);
    uint32_t arr_vma = bs_arena_alloc(4u * sizeof(uint32_t));
    assert(arr_vma != 0u);
    MEM32(arr_vma + 0u)  = 40u;
    MEM32(arr_vma + 4u)  = 10u;
    MEM32(arr_vma + 8u)  = 30u;
    MEM32(arr_vma + 12u) = 20u;

    g_qsort_calls = 0;
    g_qsort_misaligned = 0;
    recomp_call4(0x013f038cu, arr_vma, 4u, 4u, 0x00881001u);
    assert(g_qsort_calls > 0);
    assert(g_qsort_misaligned == 0);
    assert(MEM32(arr_vma + 0u)  == 10u);
    assert(MEM32(arr_vma + 4u)  == 20u);
    assert(MEM32(arr_vma + 8u)  == 30u);
    assert(MEM32(arr_vma + 12u) == 40u);
    bs_arena_free(arr_vma);

    /* 2b. pthread_create (0x013f0302) -> guest_thread_trampoline entry alignment
     * and canonical pthread_self (0x013f0362) / pthread_equal (0x013f0308) identity */
    uint32_t main_tid = recomp_call0(0x013f0362u);
    assert(main_tid != 0u);
    assert(recomp_call0(0x013f0362u) == main_tid);

    x86_register(0x00881002u, guest_thread_entry);
    uint32_t tid_vma = bs_arena_alloc(8u);
    assert(tid_vma != 0u);
    g_thread_ran = 0;
    g_thread_aligned = 0;
    g_thread_seen_arg = 0;
    g_thread_self_tid = 0;

    assert(recomp_call4(0x013f0302u, tid_vma, 0u, 0x00881002u, 0xCAFE1234u) == 0u);
    uint32_t created_tid = MEM32(tid_vma);
    assert(created_tid != 0u);
    assert(recomp_call2(0x013f031au, created_tid, 0u) == 0u); /* _pthread_join */
    assert(g_thread_ran == 1);
    assert(g_thread_aligned == 1);
    assert(g_thread_seen_arg == 0xCAFE1234u);
    assert(g_thread_self_tid == created_tid);
    assert(g_thread_self_tid != main_tid);
    assert(recomp_call2(0x013f0308u, g_thread_self_tid, created_tid) == 1u); /* _pthread_equal */
    assert(recomp_call2(0x013f0308u, g_thread_self_tid, main_tid) == 0u);
    bs_arena_free(tid_vma);
}

static void test_vswprintf_double_abi(void) {
    uint32_t dst_vma = bs_arena_alloc(256u * sizeof(wchar_t));
    uint32_t fmt_vma = bs_arena_alloc(128u * sizeof(wchar_t));
    uint32_t str_vma = bs_arena_alloc(32u * sizeof(wchar_t));
    uint32_t va_vma  = bs_arena_alloc(8u * sizeof(uint32_t));
    assert(dst_vma && fmt_vma && str_vma && va_vma);

    const wchar_t* fmt = L"a=%d f=%.2f s=%s g=%.3f";
    const wchar_t* ok  = L"ok";
    memcpy(bs_arena_ptr(fmt_vma), fmt, (wcslen(fmt) + 1u) * sizeof(wchar_t));
    memcpy(bs_arena_ptr(str_vma), ok,  (wcslen(ok) + 1u) * sizeof(wchar_t));

    double d1 = 3.25;
    double d2 = -1.125;
    uint64_t b1 = 0, b2 = 0;
    memcpy(&b1, &d1, sizeof(b1));
    memcpy(&b2, &d2, sizeof(b2));

    /* i386 cdecl va_list: int(7), double(3.25) [lo, hi], wchar_t*("ok"), double(-1.125) [lo, hi] */
    MEM32(va_vma + 0u)  = 7u;
    MEM32(va_vma + 4u)  = (uint32_t)(b1 & 0xFFFFFFFFu);
    MEM32(va_vma + 8u)  = (uint32_t)(b1 >> 32);
    MEM32(va_vma + 12u) = str_vma;
    MEM32(va_vma + 16u) = (uint32_t)(b2 & 0xFFFFFFFFu);
    MEM32(va_vma + 20u) = (uint32_t)(b2 >> 32);

    uint32_t n = (uint32_t)recomp_call4(0x013f04eeu, dst_vma, 256u, fmt_vma, va_vma);
    const wchar_t* got = (const wchar_t*)bs_arena_ptr(dst_vma);
    const wchar_t* exp = L"a=7 f=3.25 s=ok g=-1.125";
    assert(n == (uint32_t)wcslen(exp));
    assert(wcscmp(got, exp) == 0);

    bs_arena_free(dst_vma);
    bs_arena_free(fmt_vma);
    bs_arena_free(str_vma);
    bs_arena_free(va_vma);
}

static void test_std_string_replace_abi(void) {
    uint32_t self_vma = bs_arena_alloc(16u);
    uint32_t init_vma = bs_arena_alloc(32u);
    uint32_t rep1_vma = bs_arena_alloc(32u);
    uint32_t rep2_vma = bs_arena_alloc(32u);
    assert(self_vma && init_vma && rep1_vma && rep2_vma);

    strcpy((char*)bs_arena_ptr(init_vma), "hello world");
    strcpy((char*)bs_arena_ptr(rep1_vma), "Columbia!");
    strcpy((char*)bs_arena_ptr(rep2_vma), "?");

    /* _ZNSsC1EPKcRKSaIcE (0x01404c36) */
    assert(recomp_call3(0x01404c36u, self_vma, init_vma, 0u) == self_vma);
    uint32_t mp = MEM32(self_vma);
    assert(strcmp((const char*)bs_arena_ptr(mp), "hello world") == 0);

    /* Grow: replace(6, 5, "Columbia!", 9) -> "hello Columbia!" via _ZNSs7replaceEmmPKcm (0x01404c18) */
    assert(recomp_call5(0x01404c18u, self_vma, 6u, 5u, rep1_vma, 9u) == self_vma);
    mp = MEM32(self_vma);
    assert(strcmp((const char*)bs_arena_ptr(mp), "hello Columbia!") == 0);
    assert(MEM32(mp - 12u) == 15u); /* libstdc++ _Rep::_M_length */

    /* Shrink: replace(0, 6, "", 0) -> "Columbia!" */
    assert(recomp_call5(0x01404c18u, self_vma, 0u, 6u, 0u, 0u) == self_vma);
    mp = MEM32(self_vma);
    assert(strcmp((const char*)bs_arena_ptr(mp), "Columbia!") == 0);
    assert(MEM32(mp - 12u) == 9u);

    /* Clamped pos/n1: replace(999, 50, "?", 1) -> "Columbia!?" */
    assert(recomp_call5(0x01404c18u, self_vma, 999u, 50u, rep2_vma, 1u) == self_vma);
    mp = MEM32(self_vma);
    assert(strcmp((const char*)bs_arena_ptr(mp), "Columbia!?") == 0);
    assert(MEM32(mp - 12u) == 10u);

    bs_arena_free(self_vma);
    bs_arena_free(init_vma);
    bs_arena_free(rep1_vma);
    bs_arena_free(rep2_vma);
}

static void test_pkg_remap_gamedata_base(void) {
    char orig_cwd[1024];
    assert(getcwd(orig_cwd, sizeof(orig_cwd)) != NULL);

    char tmpl[] = "/tmp/bs_r153_XXXXXX";
    char* root = mkdtemp(tmpl);
    assert(root != NULL);

    char gd[1024], xgame[1024], cooked[1024], sf_file[1024];
    snprintf(gd,      sizeof(gd),      "%s/GameData", root);
    snprintf(xgame,   sizeof(xgame),   "%s/XGame", gd);
    snprintf(cooked,  sizeof(cooked),  "%s/CookedPCConsole_FR", xgame);
    snprintf(sf_file, sizeof(sf_file), "%s/GFxFonts_INT_SF.xxx", cooked);

    assert(mkdir(gd, 0755) == 0);
    assert(mkdir(xgame, 0755) == 0);
    assert(mkdir(cooked, 0755) == 0);
    FILE* f = fopen(sf_file, "wb");
    assert(f != NULL);
    fwrite("UPK", 1, 3, f);
    fclose(f);

    /* chdir into temp GameData so bs_game_data_root() picks it up on first call. */
    assert(chdir(gd) == 0);
    unsetenv("BS_PKG_REMAP");

    uint32_t path_vma = bs_arena_alloc(512u);
    uint32_t ref_vma  = bs_arena_alloc(80u);
    uint32_t isd_vma  = bs_arena_alloc(4u);
    assert(path_vma && ref_vma && isd_vma);

    /* 1. Default-ON: Aspyr Documents .xxx path must remap to GameData + _SF.xxx. */
    const char* aspyr_path =
        "/Users/nobody_r153/Documents/Aspyr/BioShock Infinite/XGame/CookedPCConsole_FR/GFxFonts_INT.xxx";
    strcpy((char*)bs_arena_ptr(path_vma), aspyr_path);
    int32_t rc = (int32_t)recomp_call3(0x013ef8e8u, path_vma, ref_vma, isd_vma);
    assert(rc == 0); /* noErr */

    /* 2. Default-ON: Content/UI/Fonts .upk path must remap to CookedPCConsole_FR/<stem>_SF.xxx. */
    const char* upk_path =
        "/Users/nobody_r153/Documents/Aspyr/BioShock Infinite/XGame/Content/UI/Fonts/GFxFonts_INT.upk";
    strcpy((char*)bs_arena_ptr(path_vma), upk_path);
    rc = (int32_t)recomp_call3(0x013ef8e8u, path_vma, ref_vma, isd_vma);
    assert(rc == 0); /* noErr */

    /* 3. Opt-out via BS_PKG_REMAP=0 disables the remap. */
    setenv("BS_PKG_REMAP", "0", 1);
    strcpy((char*)bs_arena_ptr(path_vma), aspyr_path);
    rc = (int32_t)recomp_call3(0x013ef8e8u, path_vma, ref_vma, isd_vma);
    assert(rc == -43); /* fnfErr */

    bs_arena_free(path_vma);
    bs_arena_free(ref_vma);
    bs_arena_free(isd_vma);
    unsetenv("BS_PKG_REMAP");
    assert(chdir(orig_cwd) == 0);

    unlink(sf_file);
    rmdir(cooked);
    rmdir(xgame);
    rmdir(gd);
    rmdir(root);
}

static void test_bink_abi_and_bounds(void) {
    /* Verify i386 BINKFRAMEBUFFERS ABI size (0x78) and BINKFROMMEMORY bounds rejection. */
    assert(sizeof(BINKFRAMEBUFFERS) == 0x78u);

    uint32_t bad_vma = bs_arena_alloc(64u);
    assert(bad_vma != 0u);
    uint8_t* p = (uint8_t*)bs_arena_ptr(bad_vma);
    /* 1. Invalid magic rejected cleanly */
    memcpy(p, "NOPE", 4);
    MEM32(bad_vma + 4u) = 64u;
    assert(recomp_call2(0x013ec94eu, bad_vma, BINKFROMMEMORY) == 0u);

    /* 2. BIK magic with body_size extending past end of guest arena rejected cleanly */
    memcpy(p, "BIKi", 4);
    MEM32(bad_vma + 4u) = 0xC0000000u;
    assert(recomp_call2(0x013ec94eu, bad_vma, BINKFROMMEMORY) == 0u);

    /* 3. Header starting past arena end rejected cleanly */
    assert(recomp_call2(0x013ec94eu, (uint32_t)(g_x86_arena.size - 4u), BINKFROMMEMORY) == 0u);

    bs_arena_free(bad_vma);
}

extern uint32_t bs_gl_unmap_host_flags(uint32_t access, uint32_t offset, int partial_range);

static void test_gl_unmap_host_flags(void) {
    /* D3D11_MAP_WRITE_DISCARD (0x2a = WRITE|INVALIDATE_BUFFER|UNSYNCHRONIZED):
     * must preserve INVALIDATE_BUFFER and drop UNSYNCHRONIZED on full upload,
     * and downgrade to INVALIDATE_RANGE on partial dirty-page runs or non-zero offset. */
    assert(bs_gl_unmap_host_flags(0x002au, 0u, 0) == (0x0002u | 0x0008u));
    assert(bs_gl_unmap_host_flags(0x002au, 0u, 1) == (0x0002u | 0x0004u));
    assert(bs_gl_unmap_host_flags(0x002au, 64u, 0) == (0x0002u | 0x0004u));
    /* Explicit INVALIDATE_RANGE keeps INVALIDATE_RANGE without UNSYNCHRONIZED. */
    assert(bs_gl_unmap_host_flags(0x0026u, 0u, 0) == (0x0002u | 0x0004u));
    assert(bs_gl_unmap_host_flags(0x0006u, 0u, 0) == (0x0002u | 0x0004u));
    /* D3D11_MAP_WRITE_NO_OVERWRITE (0x22 = WRITE|UNSYNCHRONIZED) stays unsync. */
    assert(bs_gl_unmap_host_flags(0x0022u, 0u, 0) == (0x0002u | 0x0020u));
    assert(bs_gl_unmap_host_flags(0x0022u, 0u, 1) == (0x0002u | 0x0020u));
    /* Plain WRITE (0x02) falls back to glBufferSubData (0). */
    assert(bs_gl_unmap_host_flags(0x0002u, 0u, 0) == 0u);
}

extern int bs_gl_scale_present_blit_rect(int32_t* dx0, int32_t* dy0, int32_t* dx1, int32_t* dy1,
                                         uint32_t mask, uint32_t* filter,
                                         int32_t draw_fbo, int dw, int dh);

static void test_gl_present_blit_scaling(void) {
    /* Fullscreen 1366x768 present blit to FBO 0 on a 1728x1117 drawable stretches to full drawable. */
    int32_t dx0 = 0, dy0 = 0, dx1 = 1366, dy1 = 768;
    uint32_t filter = 0x2600u; /* GL_NEAREST */
    assert(bs_gl_scale_present_blit_rect(&dx0, &dy0, &dx1, &dy1, 0x4000u, &filter, 0, 1728, 1117) == 1);
    assert(dx0 == 0 && dy0 == 0 && dx1 == 1728 && dy1 == 1117);
    assert(filter == 0x2601u); /* GL_LINEAR */

    /* Y-flipped destination rect preserves flip while scaling to full drawable. */
    dx0 = 0; dy0 = 768; dx1 = 1366; dy1 = 0; filter = 0x2600u;
    assert(bs_gl_scale_present_blit_rect(&dx0, &dy0, &dx1, &dy1, 0x4000u, &filter, 0, 1728, 1117) == 1);
    assert(dx0 == 0 && dy0 == 1117 && dx1 == 1728 && dy1 == 0);
    assert(filter == 0x2601u);

    /* Already-matching dimensions and offscreen FBOs are untouched. */
    dx0 = 0; dy0 = 0; dx1 = 1280; dy1 = 720; filter = 0x2600u;
    assert(bs_gl_scale_present_blit_rect(&dx0, &dy0, &dx1, &dy1, 0x4000u, &filter, 0, 1280, 720) == 0);
    assert(bs_gl_scale_present_blit_rect(&dx0, &dy0, &dx1, &dy1, 0x4000u, &filter, 3, 1728, 1117) == 0);

    /* Color+depth blit keeps GL_NEAREST (GL_LINEAR is invalid with depth/stencil). */
    dx0 = 0; dy0 = 0; dx1 = 1366; dy1 = 768; filter = 0x2600u;
    assert(bs_gl_scale_present_blit_rect(&dx0, &dy0, &dx1, &dy1, 0x4100u, &filter, 0, 1728, 1117) == 1);
    assert(filter == 0x2600u);
}

extern int bs_gl_unmap_coalesce_span(const uint64_t* dirty_words, uint32_t num_pages,
                                     uint32_t page_shift, uint32_t length,
                                     uint32_t* out_boff, uint32_t* out_bend,
                                     uint32_t* out_pstart, uint32_t* out_pend);

static void test_gl_unmap_coalesce_span(void) {
    uint32_t boff = 0, bend = 0, ps = 0, pe = 0;
    /* Empty bitmap -> no coalesce */
    uint64_t empty[1] = { 0ull };
    assert(bs_gl_unmap_coalesce_span(empty, 8u, 14u, 8u * 16384u, &boff, &bend, &ps, &pe) == 0);

    /* Dense run with a 1-page gap (pages 1, 2, 4 -> span 4 <= 16) coalesces into [1..5) */
    uint64_t dense[1] = { (1ull << 1) | (1ull << 2) | (1ull << 4) };
    assert(bs_gl_unmap_coalesce_span(dense, 8u, 14u, 8u * 16384u, &boff, &bend, &ps, &pe) == 1);
    assert(ps == 1u && pe == 5u && boff == 16384u && bend == 5u * 16384u);

    /* Clamps bend to buffer length when last page is partial */
    uint64_t tail[1] = { (1ull << 0) | (1ull << 1) };
    assert(bs_gl_unmap_coalesce_span(tail, 2u, 14u, 20000u, &boff, &bend, &ps, &pe) == 1);
    assert(ps == 0u && pe == 2u && boff == 0u && bend == 20000u);

    /* Sparse two-page write far apart (page 0 and page 40 -> span 41 > 16 and > 2*2) does NOT coalesce */
    uint64_t sparse[1] = { (1ull << 0) | (1ull << 40) };
    assert(bs_gl_unmap_coalesce_span(sparse, 64u, 14u, 64u * 16384u, &boff, &bend, &ps, &pe) == 0);
}

extern void bs_perf_compute_percentiles(const uint32_t* samples_us, size_t n,
                                        double* out_avg_ms, double* out_p95_ms, double* out_p99_ms);

static void test_perf_percentiles(void) {
    double avg = -1.0, p95 = -1.0, p99 = -1.0;
    bs_perf_compute_percentiles(NULL, 0u, &avg, &p95, &p99);
    assert(avg == 0.0 && p95 == 0.0 && p99 == 0.0);

    /* 100 unsorted frame samples: 95 at 10ms, 4 at 20ms, 1 at 50ms -> avg=10.8ms, p95=20ms, p99=50ms */
    uint32_t samples[100];
    for (int i = 0; i < 100; i++) samples[i] = 10000u;
    samples[3] = 50000u;
    samples[11] = 20000u;
    samples[27] = 20000u;
    samples[55] = 20000u;
    samples[88] = 20000u;
    bs_perf_compute_percentiles(samples, 100u, &avg, &p95, &p99);
    assert(avg > 10.79 && avg < 10.81);
    assert(p95 > 19.99 && p95 < 20.01);
    assert(p99 > 49.99 && p99 < 50.01);
}

extern __thread X86Cpu* g_x86_current_cpu;
static X86Cpu* g_test_inner_seen_cpu = NULL;
static int g_test_inner_calls = 0;

static void test_fast_inner_fn(X86Cpu* cpu) {
    g_test_inner_seen_cpu = g_x86_current_cpu;
    g_test_inner_calls++;
    cpu->eax = 0x12345678u;
    cpu->esp += 4u;
}

static void test_fast_outer_fn(X86Cpu* cpu) {
    assert(g_x86_current_cpu == cpu);
    cpu->esp -= 4u;
    MEM32(cpu->esp) = 0xdeadbeefu;
    x86_call(cpu, 0x00009004u);
    assert(g_x86_current_cpu == cpu);
    cpu->eax ^= 0x00000001u;
    cpu->esp += 4u;
}

extern void bs_x86_bind_thread_cpu(X86Cpu* cpu);
extern void bs_x86_unbind_thread_cpu(X86Cpu* cpu);

static void test_x86_call_fast_path_and_tls(void) {
    x86_register(0x00009000u, test_fast_outer_fn);
    x86_register(0x00009004u, test_fast_inner_fn);

    X86Cpu cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp = g_x86_arena.stack_top - 64u;
    MEM32(cpu.esp) = 0xdead0001u;

    /* 1. Unbound thread CPU: x86_call must set and restore g_x86_current_cpu. */
    assert(g_x86_current_cpu == NULL);
    g_test_inner_seen_cpu = NULL;
    g_test_inner_calls = 0;
    x86_call(&cpu, 0x00009000u);
    assert(g_x86_current_cpu == NULL);
    assert(g_test_inner_seen_cpu == &cpu);
    assert(g_test_inner_calls == 1);
    assert(cpu.eax == 0x12345679u);

    /* 2. Bound thread CPU (Slice 2 fast path): g_x86_current_cpu stays bound across calls. */
    bs_x86_bind_thread_cpu(&cpu);
    assert(g_x86_current_cpu == &cpu);
    cpu.esp = g_x86_arena.stack_top - 64u;
    MEM32(cpu.esp) = 0xdead0002u;
    g_test_inner_seen_cpu = NULL;
    g_test_inner_calls = 0;
    x86_call(&cpu, 0x00009000u);
    assert(g_x86_current_cpu == &cpu);
    assert(g_test_inner_seen_cpu == &cpu);
    assert(g_test_inner_calls == 1);
    assert(cpu.eax == 0x12345679u);

    /* 3. Nested unbound temporary CPU (e.g. qsort callback) inside a bound thread restores outer CPU. */
    X86Cpu temp_cpu;
    memset(&temp_cpu, 0, sizeof(temp_cpu));
    temp_cpu.esp = g_x86_arena.stack_top - 128u;
    MEM32(temp_cpu.esp) = 0xdead0003u;
    g_test_inner_seen_cpu = NULL;
    x86_call(&temp_cpu, 0x00009004u);
    assert(g_test_inner_seen_cpu == &temp_cpu);
    assert(g_x86_current_cpu == &cpu);

    /* 4. Thunk dispatch still takes priority on a bound CPU. */
    cpu.esp = g_x86_arena.stack_top - 64u;
    MEM32(cpu.esp) = 0xdead0004u;
    x86_call(&cpu, 0x013ef4bcu); /* _GetCurrentEventQueue */
    assert(cpu.eax == 1u);
    assert(g_x86_current_cpu == &cpu);

    /* 4b. Hash-collided lifted functions stay on x86_call fast path (probe > 0). */
    uint32_t col_a = 0x00009100u;
    uint32_t h_a = col_a ^ (col_a >> 16); h_a *= 0x85ebca6bu; h_a ^= h_a >> 13; h_a &= ((1u << 19) - 1u);
    uint32_t col_b = col_a + 4u;
    for (;; col_b += 4u) {
        uint32_t h_b = col_b ^ (col_b >> 16); h_b *= 0x85ebca6bu; h_b ^= h_b >> 13; h_b &= ((1u << 19) - 1u);
        if (h_b == h_a) break;
    }
    x86_register(col_a, test_fast_outer_fn);
    x86_register(col_b, test_fast_inner_fn);
    cpu.esp = g_x86_arena.stack_top - 64u;
    MEM32(cpu.esp) = 0xdead0005u;
    g_test_inner_seen_cpu = NULL;
    g_test_inner_calls = 0;
    x86_call(&cpu, col_b);
    assert(g_test_inner_seen_cpu == &cpu);
    assert(g_test_inner_calls == 1);
    assert(cpu.eax == 0x12345678u);

    bs_x86_unbind_thread_cpu(&cpu);
    assert(g_x86_current_cpu == NULL);

    /* 5. Multi-thread bound-CPU cache (24 simultaneous CPUs, well past old 4-slot cap):
     * all bound CPUs stay on x86_call fast path, handle special-ABI + registered thunks,
     * reject unregistered thunk-range VMAs cleanly, and unbind without losing siblings. */
    X86Cpu pool[24];
    for (int i = 0; i < 24; i++) {
        memset(&pool[i], 0, sizeof(pool[i]));
        pool[i].esp = g_x86_arena.stack_top - 64u;
        MEM32(pool[i].esp) = 0xdead0100u + (uint32_t)i;
        bs_x86_bind_thread_cpu(&pool[i]);
    }
    for (int i = 0; i < 24; i++) {
        g_x86_current_cpu = &pool[i];
        pool[i].esp = g_x86_arena.stack_top - 64u;
        MEM32(pool[i].esp) = 0xdead0200u + (uint32_t)i;
        g_test_inner_seen_cpu = NULL;
        g_test_inner_calls = 0;
        x86_call(&pool[i], 0x00009000u);
        assert(g_x86_current_cpu == &pool[i]);
        assert(g_test_inner_seen_cpu == &pool[i]);
        assert(g_test_inner_calls == 1);
        assert(pool[i].eax == 0x12345679u);
    }
    /* Special-ABI thunk (mach_absolute_time) and unregistered thunk-range VMA on bound CPU. */
    g_x86_current_cpu = &pool[12];
    pool[12].esp = g_x86_arena.stack_top - 64u;
    MEM32(pool[12].esp) = 0xdead0400u;
    x86_call(&pool[12], 0x013f0236u); /* _mach_absolute_time */
    assert((pool[12].eax | pool[12].edx) != 0u);
    assert(x86_thunk_cdecl_dispatch(&pool[12], 0x013ffffeu) == 0);

    for (int i = 0; i < 24; i++) {
        bs_x86_unbind_thread_cpu(&pool[i]);
    }
    g_x86_current_cpu = NULL;
}

extern void x86_reentry_fallback(X86Cpu* cpu, uint32_t eip);

static void test_carbon_event_queue_and_reentry_trap(void) {
    /* _GetCurrentEventQueue (0x013ef4bc) returns non-null queue token matching _GetMainEventQueue */
    assert(recomp_call0(0x013ef4bcu) == 1u);
    assert(recomp_call0(0x013ef504u) == 1u);

    /* x86_reentry_fallback with BS_REENTRY_TRAP=1 must fail fast with exit status 141 */
    fflush(NULL);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("BS_REENTRY_TRAP", "1", 1);
        X86Cpu cpu;
        memset(&cpu, 0, sizeof(cpu));
        cpu.esp = g_x86_arena.stack_top - 64u;
        x86_reentry_fallback(&cpu, 0x0013daccu);
        _exit(0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 141);
}

typedef struct BsGlByteRange {
    uint32_t start;
    uint32_t end;
} BsGlByteRange;

extern int bs_gl_mirror_record_range(BsGlByteRange* ranges, uint32_t* io_count,
                                     uint32_t max_ranges, uint32_t start, uint32_t len);

static void test_gl_mirror_record_range(void) {
    BsGlByteRange r[4];
    uint32_t cnt = 0u;
    /* Invalid / zero-length rejected */
    assert(bs_gl_mirror_record_range(r, &cnt, 4u, 100u, 0u) == 0);
    assert(cnt == 0u);
    /* Single range */
    assert(bs_gl_mirror_record_range(r, &cnt, 4u, 100u, 50u) == 1);
    assert(cnt == 1u && r[0].start == 100u && r[0].end == 150u);
    /* Adjacent range coalesces cleanly */
    assert(bs_gl_mirror_record_range(r, &cnt, 4u, 150u, 30u) == 1);
    assert(cnt == 1u && r[0].start == 100u && r[0].end == 180u);
    /* Disjoint range stays separate (never bridges unwritten gap) */
    assert(bs_gl_mirror_record_range(r, &cnt, 4u, 300u, 40u) == 1);
    assert(cnt == 2u && r[1].start == 300u && r[1].end == 340u);
    /* Bridging write merges both ranges into one */
    assert(bs_gl_mirror_record_range(r, &cnt, 4u, 180u, 120u) == 1);
    assert(cnt == 1u && r[0].start == 100u && r[0].end == 340u);
    /* Overflow past max_ranges returns 0 cleanly */
    assert(bs_gl_mirror_record_range(r, &cnt, 4u, 500u, 10u) == 1);
    assert(bs_gl_mirror_record_range(r, &cnt, 4u, 600u, 10u) == 1);
    assert(bs_gl_mirror_record_range(r, &cnt, 4u, 700u, 10u) == 1);
    assert(cnt == 4u);
    assert(bs_gl_mirror_record_range(r, &cnt, 4u, 800u, 10u) == 0);
    assert(cnt == 4u);
}

static void test_cfdata_cache_and_release(void) {
    /* Slice 5: O(1) CFDataGetBytePtr cache supports >64 simultaneous handles and frees
     * the guest arena copy when CFRelease drops the handle refcount to 0. */
    enum { kCount = 80 };
    uint32_t handles[kCount];
    uint32_t vmas[kCount];
    for (int i = 0; i < kCount; i++) {
        uint8_t payload[64];
        memset(payload, (uint8_t)(0x20 + i), sizeof(payload));
        CFDataRef d = CFDataCreate(kCFAllocatorDefault, payload, (CFIndex)sizeof(payload));
        assert(d != NULL);
        handles[i] = bs_handle_intern((void*)d);
        assert(handles[i] != 0u);
        uint32_t p1 = recomp_call1(0x01404decu, handles[i]); /* CFDataGetBytePtr */
        uint32_t p2 = recomp_call1(0x01404decu, handles[i]); /* must hit O(1) cache */
        assert(p1 != 0u && p1 == p2);
        assert(((uint8_t*)bs_arena_ptr(p1))[0] == (uint8_t)(0x20 + i));
        assert(((uint8_t*)bs_arena_ptr(p1))[63] == (uint8_t)(0x20 + i));
        vmas[i] = p1;
    }
    uint32_t fc_before = 0u, fb_before = 0u, fc_after = 0u, fb_after = 0u;
    bs_arena_stats(NULL, NULL, &fc_before, &fb_before);
    for (int i = 0; i < kCount; i++) {
        recomp_call1(0x01404ecau, handles[i]); /* CFRelease -> must free arena copy */
    }
    bs_arena_stats(NULL, NULL, &fc_after, &fb_after);
    assert(fc_after >= fc_before + (uint32_t)kCount);
    assert(fb_after >= fb_before + (uint32_t)(kCount * 64));
    /* Verify recycled handle id gets fresh bytes (reusing freed arena block), never stale data */
    uint8_t fresh[64];
    memset(fresh, 0xA5, sizeof(fresh));
    CFDataRef d2 = CFDataCreate(kCFAllocatorDefault, fresh, (CFIndex)sizeof(fresh));
    assert(d2 != NULL);
    uint32_t h2 = bs_handle_intern((void*)d2);
    uint32_t p3 = recomp_call1(0x01404decu, h2);
    assert(p3 != 0u && ((uint8_t*)bs_arena_ptr(p3))[0] == 0xA5u);
    recomp_call1(0x01404ecau, h2);
    uint32_t fc_end = 0u;
    bs_arena_stats(NULL, NULL, &fc_end, NULL);
    assert(fc_end == fc_after);
}

static void test_handle_table_no_leak(void) {
    /* 1. glDeleteSync (0x013efcae) must release its interned handle slot. */
    int dummy_sync = 1;
    uint32_t sh1 = bs_handle_intern(&dummy_sync);
    assert(sh1 != 0u && bs_handle_get(sh1) == &dummy_sync);
    recomp_call1(0x013efcaeu, sh1);
    assert(bs_handle_get(sh1) == NULL);
    uint32_t sh2 = bs_handle_intern(&dummy_sync);
    assert(sh2 == sh1);
    bs_handle_free(sh2);

    /* 2. inflateInit_ (0x013ec9ba) + inflateEnd (0x013ec9ae) must recycle handle slots. */
    uint32_t zs_vma = bs_arena_alloc(64u);
    assert(zs_vma != 0u);
    memset(bs_arena_ptr(zs_vma), 0, 64u);
    uint32_t first_zh = 0u;
    for (int i = 0; i < 64; i++) {
        assert(recomp_call3(0x013ec9bau, zs_vma, 0u, 44u) == 0u);
        uint32_t zh = ((uint32_t*)bs_arena_ptr(zs_vma))[7]; /* GuestZStream::state */
        assert(zh != 0u && bs_handle_get(zh) != NULL);
        if (i == 0) first_zh = zh;
        else assert(zh == first_zh);
        assert(recomp_call1(0x013ec9aeu, zs_vma) == 0u);
        assert(bs_handle_get(zh) == NULL);
    }
    bs_arena_free(zs_vma);

    /* 3. gen_fclose (0x013f014c) must release its interned FILE* handle slot. */
    FILE* f1 = fopen("/dev/null", "rb");
    assert(f1 != NULL);
    uint32_t fh1 = bs_handle_intern(f1);
    assert(fh1 != 0u && bs_handle_get(fh1) == f1);
    assert(recomp_call1(0x013f014cu, fh1) == 0u);
    assert(bs_handle_get(fh1) == NULL);
    FILE* f2 = fopen("/dev/null", "rb");
    assert(f2 != NULL);
    uint32_t fh2 = bs_handle_intern(f2);
    assert(fh2 == fh1);
    assert(recomp_call1(0x013f014cu, fh2) == 0u);

    /* 4. Get-rule CF singletons must cache and reuse one handle slot. */
    uint32_t mb1 = recomp_call0(0x01404dceu); /* CFBundleGetMainBundle */
    uint32_t mb2 = recomp_call0(0x01404dceu);
    assert(mb1 != 0u && mb1 == mb2);
    uint32_t rl1 = recomp_call0(0x01404ee8u); /* CFRunLoopGetMain */
    uint32_t rl2 = recomp_call0(0x01404ee8u);
    assert(rl1 != 0u && rl1 == rl2);
}

int main(void) {
    test_arena_3gb_and_oom();
    recomp_register_thunks();
    test_darwin_ia32_stack_alignment();
    test_vswprintf_double_abi();
    test_std_string_replace_abi();
    test_pkg_remap_gamedata_base();
    test_bink_abi_and_bounds();
    test_gl_unmap_host_flags();
    test_gl_present_blit_scaling();
    test_gl_unmap_coalesce_span();
    test_perf_percentiles();
    test_x86_call_fast_path_and_tls();
    test_carbon_event_queue_and_reentry_trap();
    test_gl_mirror_record_range();
    test_cfdata_cache_and_release();
    test_handle_table_no_leak();

    printf("[r153_regressions] 3GB arena + Darwin IA-32 alignment + vswprintf double ABI + std::string::replace + BS_PKG_REMAP + Bink bounds + glUnmapBuffer flags/coalesce + gl_mirror ranges + present blit scaling + perf percentiles + x86_call fast path + GetCurrentEventQueue + BS_REENTRY_TRAP + CFData O(1) cache/release + handle table reuse OK\n");
    bs_arena_shutdown();
    return 0;
}
