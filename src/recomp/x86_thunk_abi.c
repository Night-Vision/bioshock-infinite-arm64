/**
 * x86_thunk_abi.c — cdecl Stack-to-ARM64 Thunk Bridge for X86Cpu Static Recompilation
 *
 * Reads 32-bit cdecl arguments from MEM32(cpu->esp + 4..24), invokes the
 * registered thunk in recomp_runtime, stores the return value in cpu->eax,
 * and pops the 4-byte return address (cpu->esp += 4).
 */
#include "recomp_runtime.h"
#include "recomp_stub_direct.h"
#include "thunk_table_gen.h"
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

__thread uint32_t g_x86_thunk_caller = 0;

static inline void x86_push_st0(X86Cpu* cpu, double val) {
    cpu->st_top = (cpu->st_top - 1) & 7;
    cpu->st[cpu->st_top] = val;
}

/* Exposed for thunk_bridge.c's _GetEventTime (0x013ef4ec): a registered thunk returns through the
 * uint32_t ABI, so the one thunk that must hand back a double pushes it here instead of moving
 * the dispatch chain. */
void x86_push_st0_result(X86Cpu* cpu, double val) {
    if (cpu) x86_push_st0(cpu, val);
}

/* ---- Thunk execution histogram ------------------------------------------------------------
 * Measures what the earlier "95% of executed thunks are real" hand-wave never did: which import
 * stubs actually execute and how often.  Stub/unregistered executions are still identified by their
 * own one-shot log lines ("[thunk] unimpl ...", "[recomp] MISSING ..."), so no class table is
 * needed here. */
#define THUNK_HIST_CAP 1024
static struct { uint32_t vma; uint32_t count; } g_thunk_hist[THUNK_HIST_CAP];
static uint32_t g_thunk_hist_distinct;

static void thunk_hist_bump(uint32_t vma) {
    uint32_t h = (vma * 2654435761u) % THUNK_HIST_CAP;
    for (uint32_t i = 0; i < THUNK_HIST_CAP; i++) {
        uint32_t s = (h + i) % THUNK_HIST_CAP;
        if (g_thunk_hist[s].vma == vma) { g_thunk_hist[s].count++; return; }
        if (g_thunk_hist[s].vma == 0) {
            g_thunk_hist[s].vma = vma;
            g_thunk_hist[s].count = 1;
            g_thunk_hist_distinct++;
            return;
        }
    }
}

int bs_thunk_hist_distinct(void) { return (int)g_thunk_hist_distinct; }

/* FS boundary counters: does the loader's open()/size() sequence ever reach a read()? */
static unsigned long g_fs_opens, g_fs_sizes, g_fs_reads, g_fs_writes;
void bs_fs_stats(unsigned long* opens, unsigned long* sizes, unsigned long* reads, unsigned long* writes) {
    if (opens)  *opens  = g_fs_opens;
    if (sizes)  *sizes  = g_fs_sizes;
    if (reads)  *reads  = g_fs_reads;
    if (writes) *writes = g_fs_writes;
}

int bs_thunk_hist_top(uint32_t* vmas, uint32_t* counts, int n) {
    int out = 0;
    uint32_t used_cap[32] = {0}, used_vma[32] = {0};
    for (uint32_t i = 0; i < THUNK_HIST_CAP; i++) {
        uint32_t v = g_thunk_hist[i].vma;
        if (!v) continue;
        uint32_t c = g_thunk_hist[i].count;
        int pos = out;
        while (pos > 0 && used_cap[pos - 1] < c) pos--;
        for (int k = (out < n - 1 ? out : n - 2); k >= pos; k--) {
            if (k + 1 < 32) { used_cap[k + 1] = used_cap[k]; used_vma[k + 1] = used_vma[k]; }
        }
        if (pos < 32 && pos < n) { used_cap[pos] = c; used_vma[pos] = v; if (out < n) out++; }
    }
    for (int i = 0; i < out; i++) { vmas[i] = used_vma[i]; counts[i] = used_cap[i]; }
    return out;
}

extern void* recomp_lookup_quiet(uint32_t guest_addr);

/* 4 KiB direct-indexed flag table marking the 65 stubs that need special ABI handling
 * (x87 ST(0) returns, 64-bit returns, sret pop-8, OSAtomic, varargs, FS counters). Normal
 * thunks bypass the 50-case switch and the 8 MiB g_table hash probe completely. */
static uint8_t g_abi_special[BS_STUB_DIRECT_CAP];

__attribute__((constructor))
static void bs_thunk_abi_init_special_table(void) {
    static const uint32_t k_special_vmas[] = {
        0x013ef75cu, 0x013ef7feu, 0x013ef804u, 0x013ef822u, 0x013ef8cau, 0x013ef8dcu,
        0x013ef8eeu, 0x013ef90cu, 0x013f0026u, 0x013f002cu, 0x013f0032u, 0x013f0038u,
        0x013f003eu, 0x013f0074u, 0x013f00aau, 0x013f00b0u, 0x013f00c8u, 0x013f00ceu,
        0x013f00d4u, 0x013f00dau, 0x013f00e0u, 0x013f00e6u, 0x013f00ecu, 0x013f00f2u,
        0x013f00f8u, 0x013f0110u, 0x013f0122u, 0x013f0128u, 0x013f0134u, 0x013f013au,
        0x013f0140u, 0x013f0146u, 0x013f0164u, 0x013f016au, 0x013f0170u, 0x013f0206u,
        0x013f021eu, 0x013f0224u, 0x013f022au, 0x013f0230u, 0x013f0236u, 0x013f0272u,
        0x013f0284u, 0x013f028au, 0x013f02f6u, 0x013f02fcu, 0x013f030eu, 0x013f032cu,
        0x013f0368u, 0x013f03feu, 0x013f0404u, 0x013f0422u, 0x013f0488u, 0x013f04a6u,
        0x013f04acu, 0x013f04b8u, 0x013f04beu, 0x013f0536u, 0x01404ba6u, 0x01404d3eu,
        0x01404d44u, 0x01404d50u, 0x01404e46u, 0x01404fc0u, 0x01405050u,
    };
    for (size_t i = 0; i < sizeof(k_special_vmas) / sizeof(k_special_vmas[0]); i++) {
        int idx = bs_stub_direct_index(k_special_vmas[i]);
        if (idx >= 0) g_abi_special[idx] = 1u;
    }
}

static __attribute__((noinline)) int x86_thunk_cdecl_dispatch_special(X86Cpu* cpu, uint32_t stub_vma) {
    switch (stub_vma) {
        /* FS boundary counters (fall through to registered thunk) */
        case 0x013ef8dcu: g_fs_opens++;  break;
        case 0x013ef8cau: g_fs_sizes++;  break;
        case 0x013ef8eeu: g_fs_reads++;  break;
        case 0x013ef90cu: g_fs_writes++; break;

        /* ---- thread-attr / naming imports ---- */
        case 0x013f02fcu: /* pthread_condattr_init */
        case 0x013f02f6u: { /* pthread_condattr_destroy */
            uint32_t attr_vma = MEM32(cpu->esp + 4u);
            if (stub_vma == 0x013f02fcu && attr_vma) MEM32(attr_vma) = 0x1u;
            cpu->eax = 0;
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f0368u: { /* int pthread_setname_np(const char* name) */
            uint32_t name_vma = MEM32(cpu->esp + 4u);
            const char* name = name_vma ? (const char*)bs_arena_ptr(name_vma) : NULL;
            char buf[64];
            if (name) {
                size_t i = 0;
                while (i < sizeof(buf) - 1u && name[i]) { buf[i] = name[i]; i++; }
                buf[i] = 0;
            } else {
                buf[0] = 0;
            }
            cpu->eax = (uint32_t)pthread_setname_np(buf);
            cpu->esp += 4u;
            return 1;
        }

        /* ---- OSAtomic family (libkern atomics) ---- */
        case 0x013f0032u: { /* int64_t OSAtomicAdd64(int64_t amount, volatile int64_t* ptr) */
            int64_t amount = (int64_t)(((uint64_t)MEM32(cpu->esp + 8u) << 32) | MEM32(cpu->esp + 4u));
            int64_t* ptr = (int64_t*)bs_arena_ptr(MEM32(cpu->esp + 12u));
            int64_t val = __atomic_add_fetch(ptr, amount, __ATOMIC_SEQ_CST);
            cpu->eax = (uint32_t)(uint64_t)val;
            cpu->edx = (uint32_t)((uint64_t)val >> 32);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f003eu: { /* bool OSAtomicCompareAndSwap64Barrier */
            int64_t expected = (int64_t)(((uint64_t)MEM32(cpu->esp + 8u) << 32) | MEM32(cpu->esp + 4u));
            int64_t desired = (int64_t)(((uint64_t)MEM32(cpu->esp + 16u) << 32) | MEM32(cpu->esp + 12u));
            int64_t* ptr = (int64_t*)bs_arena_ptr(MEM32(cpu->esp + 20u));
            cpu->eax = __atomic_compare_exchange_n(ptr, &expected, desired, 0,
                                                   __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1u : 0u;
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f0026u: /* OSAtomicAdd32 */
        case 0x013f002cu: { /* OSAtomicAdd32Barrier */
            int32_t amount = (int32_t)MEM32(cpu->esp + 4u);
            int32_t* ptr = (int32_t*)bs_arena_ptr(MEM32(cpu->esp + 8u));
            cpu->eax = (uint32_t)__atomic_add_fetch(ptr, amount, __ATOMIC_SEQ_CST);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f0038u: { /* bool OSAtomicCompareAndSwap32Barrier */
            int32_t expected = (int32_t)MEM32(cpu->esp + 4u);
            int32_t desired = (int32_t)MEM32(cpu->esp + 8u);
            int32_t* ptr = (int32_t*)bs_arena_ptr(MEM32(cpu->esp + 12u));
            cpu->eax = __atomic_compare_exchange_n(ptr, &expected, desired, 0,
                                                   __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1u : 0u;
            cpu->esp += 4u;
            return 1;
        }

        /* ---- x87 ST(0)-returning cdecl functions ---- */
        case 0x01404d44u: { /* _CFAbsoluteTimeGetCurrent */
            struct timeval tv;
            gettimeofday(&tv, NULL);
            double abs_time = (double)tv.tv_sec + (double)tv.tv_usec * 1e-6 - 978307200.0;
            x86_push_st0(cpu, abs_time);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f0272u: { /* _modf(double x, double* iptr) */
            uint64_t x_bits = MEM64(cpu->esp + 4u);
            double x = 0.0;
            memcpy(&x, &x_bits, sizeof(x));
            uint32_t iptr_vma = MEM32(cpu->esp + 12u);
            double ipart = 0.0;
            double frac = modf(x, &ipart);
            if (iptr_vma != 0) {
                uint64_t ip_bits = 0;
                memcpy(&ip_bits, &ipart, sizeof(ip_bits));
                MEM64(iptr_vma) = ip_bits;
            }
            x86_push_st0(cpu, frac);
            cpu->esp += 4u;
            return 1;
        }
        case 0x01404fc0u: { /* CFTimeInterval _CFTimeZoneGetSecondsFromGMT */
            uint64_t at_bits = MEM64(cpu->esp + 8u); double at = 0.0; memcpy(&at, &at_bits, 8);
            time_t t = (time_t)(at + 978307200.0);
            struct tm lt; memset(&lt, 0, sizeof(lt));
            double off = localtime_r(&t, &lt) ? (double)lt.tm_gmtoff : 0.0;
            x86_push_st0(cpu, off);
            cpu->esp += 4u;
            return 1;
        }
        case 0x01404d3eu: { /* CFAbsoluteTime _CFAbsoluteTimeAddGregorianUnits */
            uint64_t at_bits = MEM64(cpu->esp + 4u); double at = 0.0; memcpy(&at, &at_bits, 8);
            uint32_t tz_h = MEM32(cpu->esp + 12u);
            int32_t u_years   = (int32_t)MEM32(cpu->esp + 16u);
            int32_t u_months  = (int32_t)MEM32(cpu->esp + 20u);
            int32_t u_days    = (int32_t)MEM32(cpu->esp + 24u);
            int32_t u_hours   = (int32_t)MEM32(cpu->esp + 28u);
            int32_t u_minutes = (int32_t)MEM32(cpu->esp + 32u);
            uint64_t sec_bits = MEM64(cpu->esp + 36u); double u_seconds = 0.0; memcpy(&u_seconds, &sec_bits, 8);
            double unix_t = at + 978307200.0;
            time_t whole = (time_t)floor(unix_t);
            double frac = unix_t - (double)whole;
            struct tm lt; memset(&lt, 0, sizeof(lt));
            double res = at + u_seconds;
            if ((tz_h ? localtime_r(&whole, &lt) : gmtime_r(&whole, &lt)) != NULL) {
                lt.tm_year += u_years;
                lt.tm_mon  += u_months;
                lt.tm_mday += u_days;
                lt.tm_hour += u_hours;
                lt.tm_min  += u_minutes;
                lt.tm_isdst = -1;
                time_t out_t = tz_h ? mktime(&lt) : timegm(&lt);
                if (out_t != (time_t)-1) res = (double)out_t + frac + u_seconds - 978307200.0;
            }
            x86_push_st0(cpu, res);
            cpu->esp += 4u;
            return 1;
        }
        case 0x01404e46u: { /* CFAbsoluteTime _CFGregorianDateGetAbsoluteTime */
            int32_t year   = (int32_t)MEM32(cpu->esp + 4u);
            int8_t  month  = (int8_t)MEM8(cpu->esp + 8u);
            int8_t  day    = (int8_t)MEM8(cpu->esp + 9u);
            int8_t  hour   = (int8_t)MEM8(cpu->esp + 10u);
            int8_t  minute = (int8_t)MEM8(cpu->esp + 11u);
            uint64_t sec_bits = MEM64(cpu->esp + 12u); double second = 0.0; memcpy(&second, &sec_bits, 8);
            uint32_t tz_h  = MEM32(cpu->esp + 20u);
            struct tm lt; memset(&lt, 0, sizeof(lt));
            lt.tm_year  = year - 1900;
            lt.tm_mon   = month - 1;
            lt.tm_mday  = day;
            lt.tm_hour  = hour;
            lt.tm_min   = minute;
            lt.tm_sec   = 0;
            lt.tm_isdst = -1;
            time_t out_t = tz_h ? mktime(&lt) : timegm(&lt);
            double res = (out_t != (time_t)-1) ? ((double)out_t + second - 978307200.0) : 0.0;
            x86_push_st0(cpu, res);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f0488u: { /* double _strtod$UNIX2003 */
            uint32_t s_vma = MEM32(cpu->esp + 4u);
            uint32_t end_vma = MEM32(cpu->esp + 8u);
            double val = 0.0;
            if (s_vma != 0u) {
                const char* s = (const char*)bs_arena_ptr(s_vma);
                char* end = NULL;
                val = strtod(s, &end);
                if (end_vma != 0u) MEM32(end_vma) = s_vma + (uint32_t)(end - s);
            } else if (end_vma != 0u) {
                MEM32(end_vma) = 0u;
            }
            x86_push_st0(cpu, val);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f00f8u: { /* double _atof */
            uint32_t s_vma = MEM32(cpu->esp + 4u);
            double val = s_vma ? strtod((const char*)bs_arena_ptr(s_vma), NULL) : 0.0;
            x86_push_st0(cpu, val);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f0422u: { /* int _sscanf */
            uint32_t str_vma = MEM32(cpu->esp + 4u);
            uint32_t fmt_vma = MEM32(cpu->esp + 8u);
            if (!str_vma || !fmt_vma) { cpu->eax = (uint32_t)EOF; cpu->esp += 4u; return 1; }
            const char* str = (const char*)bs_arena_ptr(str_vma);
            const char* fmt = (const char*)bs_arena_ptr(fmt_vma);
            char fbuf[512]; size_t fi = 0; int nargs = 0;
            for (size_t i = 0; fmt[i] && fi + 2 < sizeof(fbuf); ) {
                if (fmt[i] != '%') { fbuf[fi++] = fmt[i++]; continue; }
                if (fmt[i + 1] == '%') { fbuf[fi++] = '%'; fbuf[fi++] = '%'; i += 2; continue; }
                fbuf[fi++] = fmt[i++];
                int suppress = 0;
                if (fmt[i] == '*') { suppress = 1; fbuf[fi++] = fmt[i++]; }
                while (fmt[i] >= '0' && fmt[i] <= '9' && fi + 2 < sizeof(fbuf)) fbuf[fi++] = fmt[i++];
                if (fmt[i] == 'l' && fmt[i + 1] != 'l' &&
                    (fmt[i + 1] == 'd' || fmt[i + 1] == 'i' || fmt[i + 1] == 'u' ||
                     fmt[i + 1] == 'o' || fmt[i + 1] == 'x' || fmt[i + 1] == 'X')) {
                    i++;
                }
                if (fmt[i] == '[' && fi + 2 < sizeof(fbuf)) {
                    fbuf[fi++] = fmt[i++];
                    if (fmt[i] == '^' && fi + 2 < sizeof(fbuf)) fbuf[fi++] = fmt[i++];
                    if (fmt[i] == ']' && fi + 2 < sizeof(fbuf)) fbuf[fi++] = fmt[i++];
                    while (fmt[i] && fmt[i] != ']' && fi + 2 < sizeof(fbuf)) fbuf[fi++] = fmt[i++];
                    if (fmt[i] == ']') fbuf[fi++] = fmt[i++];
                } else if (fmt[i]) {
                    fbuf[fi++] = fmt[i++];
                }
                if (!suppress && nargs < 16) nargs++;
            }
            fbuf[fi] = '\0';
            void* a[16] = {0};
            for (int k = 0; k < nargs; k++) {
                uint32_t av = MEM32(cpu->esp + 12u + (uint32_t)k * 4u);
                a[k] = av ? bs_arena_ptr(av) : NULL;
            }
            int rc = sscanf(str, fbuf, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
                            a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]);
            cpu->eax = (uint32_t)rc;
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f04acu: { /* int _swscanf */
            uint32_t str_vma = MEM32(cpu->esp + 4u);
            uint32_t fmt_vma = MEM32(cpu->esp + 8u);
            if (!str_vma || !fmt_vma) { cpu->eax = (uint32_t)EOF; cpu->esp += 4u; return 1; }
            const wchar_t* str = (const wchar_t*)bs_arena_ptr(str_vma);
            const wchar_t* fmt = (const wchar_t*)bs_arena_ptr(fmt_vma);
            wchar_t fbuf[512]; size_t fi = 0; int nargs = 0;
            for (size_t i = 0; fmt[i] && fi + 2 < 512; ) {
                if (fmt[i] != L'%') { fbuf[fi++] = fmt[i++]; continue; }
                if (fmt[i + 1] == L'%') { fbuf[fi++] = L'%'; fbuf[fi++] = L'%'; i += 2; continue; }
                fbuf[fi++] = fmt[i++];
                int suppress = 0;
                if (fmt[i] == L'*') { suppress = 1; fbuf[fi++] = fmt[i++]; }
                while (fmt[i] >= L'0' && fmt[i] <= L'9' && fi + 2 < 512) fbuf[fi++] = fmt[i++];
                if (fmt[i] == L'l' && fmt[i + 1] != L'l' &&
                    (fmt[i + 1] == L'd' || fmt[i + 1] == L'i' || fmt[i + 1] == L'u' ||
                     fmt[i + 1] == L'o' || fmt[i + 1] == L'x' || fmt[i + 1] == L'X')) {
                    i++;
                }
                if (fmt[i] == L'[' && fi + 2 < 512) {
                    fbuf[fi++] = fmt[i++];
                    if (fmt[i] == L'^' && fi + 2 < 512) fbuf[fi++] = fmt[i++];
                    if (fmt[i] == L']' && fi + 2 < 512) fbuf[fi++] = fmt[i++];
                    while (fmt[i] && fmt[i] != L']' && fi + 2 < 512) fbuf[fi++] = fmt[i++];
                    if (fmt[i] == L']') fbuf[fi++] = fmt[i++];
                } else if (fmt[i]) {
                    fbuf[fi++] = fmt[i++];
                }
                if (!suppress && nargs < 16) nargs++;
            }
            fbuf[fi] = L'\0';
            void* a[16] = {0};
            for (int k = 0; k < nargs; k++) {
                uint32_t av = MEM32(cpu->esp + 12u + (uint32_t)k * 4u);
                a[k] = av ? bs_arena_ptr(av) : NULL;
            }
            int rc = swscanf(str, fbuf, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
                             a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]);
            cpu->eax = (uint32_t)rc;
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f021eu: case 0x013f03feu: case 0x013f0224u:
        case 0x013f0122u: case 0x013f04b8u: case 0x013f013au:
        case 0x013f00c8u: case 0x013f00d4u: case 0x013f00e0u: {
            uint64_t b = MEM64(cpu->esp + 4u); double x; memcpy(&x, &b, 8);
            double r = (stub_vma == 0x013f021eu) ? log(x)
                     : (stub_vma == 0x013f0224u) ? log10(x)
                     : (stub_vma == 0x013f03feu) ? sin(x)
                     : (stub_vma == 0x013f0122u) ? cos(x)
                     : (stub_vma == 0x013f04b8u) ? tan(x)
                     : (stub_vma == 0x013f013au) ? exp(x)
                     : (stub_vma == 0x013f00c8u) ? acos(x)
                     : (stub_vma == 0x013f00d4u) ? asin(x)
                     : atan(x);
            x86_push_st0(cpu, r);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f0284u: case 0x013f00e6u: { /* _pow, _atan2 */
            uint64_t bx = MEM64(cpu->esp + 4u); double x; memcpy(&x, &bx, 8);
            uint64_t by = MEM64(cpu->esp + 12u); double y; memcpy(&y, &by, 8);
            x86_push_st0(cpu, (stub_vma == 0x013f0284u) ? pow(x, y) : atan2(x, y));
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f0230u: case 0x013f022au: case 0x013f0404u:
        case 0x013f0128u: case 0x013f04beu: case 0x013f00f2u:
        case 0x013f00ceu: case 0x013f0140u: case 0x013f0146u:
        case 0x013f00dau: case 0x013f0110u: case 0x013f0164u: {
            uint32_t b = MEM32(cpu->esp + 4u); float x; memcpy(&x, &b, 4);
            double r = (stub_vma == 0x013f0230u) ? (double)logf(x)
                     : (stub_vma == 0x013f022au) ? (double)log10f(x)
                     : (stub_vma == 0x013f0404u) ? (double)sinf(x)
                     : (stub_vma == 0x013f0128u) ? (double)cosf(x)
                     : (stub_vma == 0x013f04beu) ? (double)tanf(x)
                     : (stub_vma == 0x013f00f2u) ? (double)atanf(x)
                     : (stub_vma == 0x013f00ceu) ? (double)acosf(x)
                     : (stub_vma == 0x013f0140u) ? (double)exp2f(x)
                     : (stub_vma == 0x013f0146u) ? (double)expf(x)
                     : (stub_vma == 0x013f00dau) ? (double)asinf(x)
                     : (stub_vma == 0x013f0110u) ? (double)ceilf(x)
                     : (double)floorf(x);
            x86_push_st0(cpu, r);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f016au: { /* double fmod(double x, double y) */
            uint64_t bx = MEM64(cpu->esp + 4u); double x; memcpy(&x, &bx, 8);
            uint64_t by = MEM64(cpu->esp + 12u); double y; memcpy(&y, &by, 8);
            x86_push_st0(cpu, fmod(x, y));
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f028au: case 0x013f00ecu: case 0x013f0170u: { /* _powf, _atan2f, _fmodf */
            uint32_t bx = MEM32(cpu->esp + 4u); float x; memcpy(&x, &bx, 4);
            uint32_t by = MEM32(cpu->esp + 8u); float y; memcpy(&y, &by, 4);
            double r = (stub_vma == 0x013f028au) ? (double)powf(x, y)
                     : (stub_vma == 0x013f00ecu) ? (double)atan2f(x, y)
                     : (double)fmodf(x, y);
            x86_push_st0(cpu, r);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f0206u: { /* float ldexpf(float x, int exp) */
            uint32_t b = MEM32(cpu->esp + 4u); float x; memcpy(&x, &b, 4);
            int32_t exp = (int32_t)MEM32(cpu->esp + 8u);
            x86_push_st0(cpu, (double)ldexpf(x, exp));
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f0074u: { /* uint64_t __fixunssfdi(float x) */
            uint32_t b = MEM32(cpu->esp + 4u); float x; memcpy(&x, &b, 4);
            uint64_t r = (uint64_t)x;
            cpu->eax = (uint32_t)r;
            cpu->edx = (uint32_t)(r >> 32);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f00aau: { /* uint64_t ___umoddi3(uint64_t a, uint64_t b) */
            uint64_t a = ((uint64_t)MEM32(cpu->esp + 8u) << 32) | MEM32(cpu->esp + 4u);
            uint64_t b = ((uint64_t)MEM32(cpu->esp + 16u) << 32) | MEM32(cpu->esp + 12u);
            uint64_t r = b ? (a % b) : 0;
            cpu->eax = (uint32_t)r;
            cpu->edx = (uint32_t)(r >> 32);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013ef7feu: case 0x013ef804u: { /* CGRectGetMaxX / CGRectGetMaxY */
            float r[4];
            memcpy(r, bs_arena_ptr(cpu->esp + 4u), 16);
            double res = (stub_vma == 0x013ef7feu) ? (double)(r[0] + r[2]) : (double)(r[1] + r[3]);
            x86_push_st0(cpu, res);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f04a6u: { /* swprintf(dst, n, fmt, ...) */
            extern uint32_t thunk_vswprintf(uintptr_t dst_vma, uint32_t max_chars, uintptr_t fmt_vma, uintptr_t va_vma);
            cpu->eax = thunk_vswprintf(MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u), MEM32(cpu->esp + 12u), cpu->esp + 16u);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f0536u: { /* double wcstod(const wchar_t*, wchar_t**) */
            uint32_t nptr_vma = MEM32(cpu->esp + 4u);
            uint32_t endptr_vma = MEM32(cpu->esp + 8u);
            const wchar_t* s = nptr_vma ? (const wchar_t*)bs_arena_ptr(nptr_vma) : NULL;
            wchar_t* ep = NULL;
            double r = s ? wcstod(s, endptr_vma ? &ep : NULL) : 0.0;
            if (s && endptr_vma && ep) {
                MEM32(endptr_vma) = nptr_vma + (uint32_t)((uintptr_t)ep - (uintptr_t)s);
            }
            static int s_wcstod_probe = -1, s_wcstod_n = 0;
            if (s_wcstod_probe < 0) { const char* e = getenv("BS_SP_PROBE"); s_wcstod_probe = (e && e[0] == '1') ? 1 : 0; }
            if (s_wcstod_probe && s_wcstod_n < 400) {
                s_wcstod_n++;
                char asc[48] = "";
                if (s) { int i; for (i = 0; i < 47 && s[i]; i++) asc[i] = (s[i] >= 32 && s[i] < 127) ? (char)s[i] : '?'; asc[i] = 0; }
                uint32_t caller = cpu->esp >= 0x1000u ? MEM32(cpu->esp) : 0u;
                uint32_t consumed = (s && ep) ? (uint32_t)((uintptr_t)ep - (uintptr_t)s) : 0u;
                fprintf(stderr, "[sp-probe] wcstod#%d caller=0x%08x nptr=0x%08x s='%s' w0=0x%08x w1=0x%08x -> r=%.6f consumed=%u endptr=0x%08x st_top=%d\n",
                        s_wcstod_n, caller, nptr_vma, asc, s ? (uint32_t)s[0] : 0u, (s && s[0]) ? (uint32_t)s[1] : 0u,
                        r, consumed, endptr_vma ? MEM32(endptr_vma) : 0u, cpu->st_top);
                fflush(NULL);
            }
            x86_push_st0(cpu, r);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013ef822u: { /* _CGRectUnion(sret CGRect*, CGRect r1, CGRect r2) */
            uint32_t sret_vma = MEM32(cpu->esp + 4u);
            float r1[4], r2[4];
            memcpy(r1, bs_arena_ptr(cpu->esp + 8u), 16);
            memcpy(r2, bs_arena_ptr(cpu->esp + 24u), 16);
            float x0 = fminf(r1[0], r2[0]);
            float y0 = fminf(r1[1], r2[1]);
            float x1 = fmaxf(r1[0] + r1[2], r2[0] + r2[2]);
            float y1 = fmaxf(r1[1] + r1[3], r2[1] + r2[3]);
            float res[4] = {x0, y0, x1 - x0, y1 - y0};
            if (sret_vma) memcpy(bs_arena_ptr(sret_vma), res, 16);
            cpu->eax = sret_vma;
            cpu->esp += 8u;
            return 1;
        }
        case 0x01405050u: { /* _CFUUIDGetUUIDBytes(sret CFUUIDBytes*, CFUUIDRef uuid) */
            extern void bs_cf_uuid_get_bytes(uint32_t uuid_h, uint8_t out[16]);
            uint32_t sret_vma = MEM32(cpu->esp + 4u);
            uint32_t uuid_h = MEM32(cpu->esp + 8u);
            uint8_t bytes[16];
            bs_cf_uuid_get_bytes(uuid_h, bytes);
            if (sret_vma) memcpy(bs_arena_ptr(sret_vma), bytes, 16);
            cpu->eax = sret_vma;
            cpu->esp += 8u;
            return 1;
        }
        case 0x013f0236u: { /* uint64_t mach_absolute_time(void) */
            uint64_t t = mach_absolute_time();
            cpu->eax = (uint32_t)(t & 0xffffffffu);
            cpu->edx = (uint32_t)(t >> 32);
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f032cu: { /* int pthread_main_np(void) */
            cpu->eax = (uint32_t)pthread_main_np();
            cpu->esp += 4u;
            return 1;
        }
        case 0x013f030eu: { /* void pthread_exit(void*) */
            uint32_t ret_val = MEM32(cpu->esp + 4u);
            pthread_exit((void*)(uintptr_t)ret_val);
        }
        case 0x013f00b0u: /* __exit */
        case 0x013f0134u: { /* _exit */
            int code = (int)MEM32(cpu->esp + 4u);
            fprintf(stderr, "[thunk] %s(%d)\n", stub_vma == 0x013f00b0u ? "_exit" : "exit", code);
            if (stub_vma == 0x013f00b0u) _exit(code); else exit(code);
        }
        default:
            break;
    }

    void* fn = recomp_lookup_quiet(stub_vma);
    if (__builtin_expect(!fn, 0)) {
        return 0;
    }

    g_x86_thunk_caller = MEM32(cpu->esp); /* guest callsite of this import call */

    uintptr_t a0 = MEM32(cpu->esp + 4u);
    uintptr_t a1 = MEM32(cpu->esp + 8u);
    uintptr_t a2 = MEM32(cpu->esp + 12u);
    uintptr_t a3 = MEM32(cpu->esp + 16u);
    uintptr_t a4 = MEM32(cpu->esp + 20u);
    uintptr_t a5 = MEM32(cpu->esp + 24u);
    uintptr_t a6 = MEM32(cpu->esp + 28u);
    uintptr_t a7 = MEM32(cpu->esp + 32u);
    uintptr_t a8 = MEM32(cpu->esp + 36u);
    uintptr_t a9 = MEM32(cpu->esp + 40u);
    uintptr_t a10 = MEM32(cpu->esp + 44u);
    uintptr_t a11 = MEM32(cpu->esp + 48u);

    typedef uintptr_t (*RecompFn12)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);

    uintptr_t ret = ((RecompFn12)fn)((uint32_t)a0, (uint32_t)a1, (uint32_t)a2, (uint32_t)a3, (uint32_t)a4, (uint32_t)a5, (uint32_t)a6, (uint32_t)a7, (uint32_t)a8, (uint32_t)a9, (uint32_t)a10, (uint32_t)a11);
    cpu->eax = (uint32_t)ret;
    cpu->edx = (uint32_t)((uint64_t)ret >> 32);
    cpu->esp += (stub_vma == 0x01404d50u || stub_vma == 0x013ef75cu || stub_vma == 0x01404ba6u) ? 8u : 4u;
    return 1;
}

/* Direct RecompX86Fn fast stubs for the hottest import thunks: cached directly in
 * X86BoundSlot::call_cache by x86_call_miss() so repeat calls hit tc[cidx] in x86_call(),
 * bypassing x86_call_miss, x86_thunk_cdecl_dispatch, 12-arg marshaling, and _tlv_get_addr. */
static void bs_fast_stub_mach_absolute_time(X86Cpu* cpu) {
    uint64_t t = mach_absolute_time();
    cpu->eax = (uint32_t)(t & 0xffffffffu);
    cpu->edx = (uint32_t)(t >> 32);
    cpu->esp += 4u;
}

static void bs_fast_stub_gettimeofday(X86Cpu* cpu) {
    uint32_t tv_vma = MEM32(cpu->esp + 4u);
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if (tv_vma) {
        MEM32(tv_vma)      = (uint32_t)tv.tv_sec;
        MEM32(tv_vma + 4u) = (uint32_t)tv.tv_usec;
    }
    cpu->eax = 0u;
    cpu->edx = 0u;
    cpu->esp += 4u;
}

static void bs_fast_stub_pthread_main_np(X86Cpu* cpu) {
    cpu->eax = (uint32_t)pthread_main_np();
    cpu->edx = 0u;
    cpu->esp += 4u;
}

static void bs_fast_stub_malloc(X86Cpu* cpu) {
    cpu->eax = bs_arena_alloc(MEM32(cpu->esp + 4u));
    cpu->edx = 0u;
    cpu->esp += 4u;
}

static void bs_fast_stub_free(X86Cpu* cpu) {
    extern void bs_arena_free_named(uint32_t guest_addr, uint32_t guest_ret);
    uint32_t esp = cpu->esp;
    bs_arena_free_named(MEM32(esp + 4u), MEM32(esp));
    cpu->eax = 0u;
    cpu->edx = 0u;
    cpu->esp = esp + 4u;
}

#define BS_FAST_STUB_1(name, vma) \
static void bs_fast_stub_##name(X86Cpu* cpu) { \
    typedef uint32_t (*Fn1)(uint32_t); \
    const uint32_t esp = cpu->esp; \
    Fn1 fn = (Fn1)g_recomp_stub_direct[bs_stub_direct_index(vma)]; \
    cpu->eax = fn(MEM32(esp + 4u)); \
    cpu->edx = 0u; \
    cpu->esp = esp + 4u; \
}

#define BS_FAST_STUB_2(name, vma) \
static void bs_fast_stub_##name(X86Cpu* cpu) { \
    typedef uint32_t (*Fn2)(uint32_t, uint32_t); \
    const uint32_t esp = cpu->esp; \
    Fn2 fn = (Fn2)g_recomp_stub_direct[bs_stub_direct_index(vma)]; \
    cpu->eax = fn(MEM32(esp + 4u), MEM32(esp + 8u)); \
    cpu->edx = 0u; \
    cpu->esp = esp + 4u; \
}

#define BS_FAST_STUB_3(name, vma) \
static void bs_fast_stub_##name(X86Cpu* cpu) { \
    typedef uint32_t (*Fn3)(uint32_t, uint32_t, uint32_t); \
    const uint32_t esp = cpu->esp; \
    Fn3 fn = (Fn3)g_recomp_stub_direct[bs_stub_direct_index(vma)]; \
    cpu->eax = fn(MEM32(esp + 4u), MEM32(esp + 8u), MEM32(esp + 12u)); \
    cpu->edx = 0u; \
    cpu->esp = esp + 4u; \
}

#define BS_FAST_STUB_4(name, vma) \
static void bs_fast_stub_##name(X86Cpu* cpu) { \
    typedef uint32_t (*Fn4)(uint32_t, uint32_t, uint32_t, uint32_t); \
    const uint32_t esp = cpu->esp; \
    Fn4 fn = (Fn4)g_recomp_stub_direct[bs_stub_direct_index(vma)]; \
    cpu->eax = fn(MEM32(esp + 4u), MEM32(esp + 8u), MEM32(esp + 12u), MEM32(esp + 16u)); \
    cpu->edx = 0u; \
    cpu->esp = esp + 4u; \
}

#define BS_FAST_STUB_5(name, vma) \
static void bs_fast_stub_##name(X86Cpu* cpu) { \
    typedef uint32_t (*Fn5)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t); \
    const uint32_t esp = cpu->esp; \
    Fn5 fn = (Fn5)g_recomp_stub_direct[bs_stub_direct_index(vma)]; \
    cpu->eax = fn(MEM32(esp + 4u), MEM32(esp + 8u), MEM32(esp + 12u), \
                  MEM32(esp + 16u), MEM32(esp + 20u)); \
    cpu->edx = 0u; \
    cpu->esp = esp + 4u; \
}

#define BS_FAST_STUB_6(name, vma) \
static void bs_fast_stub_##name(X86Cpu* cpu) { \
    typedef uint32_t (*Fn6)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t); \
    const uint32_t esp = cpu->esp; \
    Fn6 fn = (Fn6)g_recomp_stub_direct[bs_stub_direct_index(vma)]; \
    cpu->eax = fn(MEM32(esp + 4u), MEM32(esp + 8u), MEM32(esp + 12u), \
                  MEM32(esp + 16u), MEM32(esp + 20u), MEM32(esp + 24u)); \
    cpu->edx = 0u; \
    cpu->esp = esp + 4u; \
}

/* Synchronization */
BS_FAST_STUB_1(pthread_mutex_lock,   0x013f033eu)
BS_FAST_STUB_1(pthread_mutex_unlock, 0x013f034au)

/* Libc memory operations (gen_memcpy preserves GL RW mirror intercept) */
BS_FAST_STUB_3(memcmp,  0x013f024eu)
BS_FAST_STUB_3(memcpy,  0x013f0254u)
BS_FAST_STUB_3(memmove, 0x013f025au)
BS_FAST_STUB_3(memset,  0x013f0260u)

/* Hot OpenGL buffer, draw, vertex-attrib, uniform, texture, FBO & state thunks */
BS_FAST_STUB_1(glActiveTexture,                    0x013efb16u)
BS_FAST_STUB_2(glBindBuffer,                       0x013efb40u)
BS_FAST_STUB_3(glBindBufferBase,                   0x013efb4cu)
BS_FAST_STUB_2(glBindFramebuffer,                  0x013efb5eu)
BS_FAST_STUB_2(glBindSampler,                      0x013efb7cu)
BS_FAST_STUB_2(glBindTexture,                      0x013efb82u)
BS_FAST_STUB_2(glBlendFunc,                        0x013efba6u)
BS_FAST_STUB_4(glBlendFuncSeparate,                0x013efbacu)
BS_FAST_STUB_4(glBufferData,                       0x013efbc4u)
BS_FAST_STUB_4(glBufferSubData,                    0x013efbd6u)
BS_FAST_STUB_1(glClear,                            0x013efbe8u)
BS_FAST_STUB_4(glColorMask,                        0x013efc1eu)
BS_FAST_STUB_1(glCullFace,                         0x013efc60u)
BS_FAST_STUB_1(glDepthFunc,                        0x013efcc0u)
BS_FAST_STUB_1(glDepthMask,                        0x013efcc6u)
BS_FAST_STUB_1(glDisable,                          0x013efcd2u)
BS_FAST_STUB_1(glDisableVertexAttribArray,         0x013efcd8u)
BS_FAST_STUB_3(glDrawArrays,                       0x013efceau)
BS_FAST_STUB_2(glDrawBuffers,                      0x013efcfcu)
BS_FAST_STUB_5(glDrawElementsBaseVertex,           0x013efd08u)
BS_FAST_STUB_5(glDrawElementsInstancedARB,         0x013efd0eu)
BS_FAST_STUB_6(glDrawElementsInstancedBaseVertex,  0x013efd14u)
BS_FAST_STUB_1(glEnable,                           0x013efd26u)
BS_FAST_STUB_1(glEnableVertexAttribArray,          0x013efd2cu)
BS_FAST_STUB_5(glFramebufferTexture2D,             0x013efd7au)
BS_FAST_STUB_4(glMapBufferRange,                   0x013efe82u)
BS_FAST_STUB_4(glScissor,                          0x013efefau)
BS_FAST_STUB_3(glUniform1fv,                       0x013eff90u)
BS_FAST_STUB_2(glUniform1i,                        0x013eff96u)
BS_FAST_STUB_3(glUniform4fv,                       0x013effbau)
BS_FAST_STUB_3(glUniform4iv,                       0x013effc0u)
BS_FAST_STUB_4(glUniformMatrix4fv,                 0x013effdeu)
BS_FAST_STUB_1(glUnmapBuffer,                      0x013effe4u)
BS_FAST_STUB_1(glUseProgram,                       0x013efff0u)
BS_FAST_STUB_2(glVertexAttribDivisorARB,           0x013f0002u)
BS_FAST_STUB_5(glVertexAttribIPointer,             0x013f0008u)
BS_FAST_STUB_6(glVertexAttribPointer,              0x013f000eu)
BS_FAST_STUB_4(glViewport,                         0x013f001au)

/* Hot libstdc++ std::string thunks (no sret, no g_x86_thunk_caller dependency) */
BS_FAST_STUB_3(ZNSs6appendEPKcm,                   0x01404c00u)
BS_FAST_STUB_3(ZNSs6assignEPKcm,                   0x01404c0cu)
BS_FAST_STUB_2(ZNSs6assignERKSs,                   0x01404c12u)
BS_FAST_STUB_2(ZNSs9push_backEc,                   0x01404c30u)
BS_FAST_STUB_3(ZNSsC1EPKcRKSaIcE,                  0x01404c36u)
BS_FAST_STUB_2(ZNSsC1ERKSs,                        0x01404c3cu)

/* Hot libstdc++ std::_Rb_tree & ___bzero inline fast stubs (called per-draw in x86_sub_000ae166) */
static void bs_fast_stub_bzero(X86Cpu* cpu) {
    const uint32_t esp = cpu->esp;
    const uint32_t ptr_vma = MEM32(esp + 4u);
    const uint32_t len = MEM32(esp + 8u);
    if (__builtin_expect(ptr_vma != 0u && len != 0u, 1)) {
        void* p = bs_arena_ptr(ptr_vma);
        if (p) memset(p, 0, len);
    }
    cpu->eax = 0u;
    cpu->edx = 0u;
    cpu->esp = esp + 4u;
}

static void bs_fast_stub_Rb_tree_increment(X86Cpu* cpu) {
    const uint32_t esp = cpu->esp;
    uint32_t x = MEM32(esp + 4u);
    if (__builtin_expect(x != 0u, 1)) {
        if (MEM32(x + 12u) != 0u) {
            x = MEM32(x + 12u);
            while (MEM32(x + 8u) != 0u) x = MEM32(x + 8u);
        } else {
            uint32_t y = MEM32(x + 4u);
            while (x == MEM32(y + 12u)) { x = y; y = MEM32(y + 4u); }
            if (MEM32(x + 12u) != y) x = y;
        }
    }
    cpu->eax = x;
    cpu->edx = 0u;
    cpu->esp = esp + 4u;
}

static void bs_fast_stub_Rb_tree_decrement(X86Cpu* cpu) {
    const uint32_t esp = cpu->esp;
    uint32_t x = MEM32(esp + 4u);
    uint32_t r = 0u;
    if (__builtin_expect(x != 0u, 1)) {
        if (MEM32(x) == 0u && MEM32(MEM32(x + 4u) + 4u) == x) {
            r = MEM32(x + 12u);
        } else if (MEM32(x + 8u) != 0u) {
            uint32_t y = MEM32(x + 8u);
            while (MEM32(y + 12u) != 0u) y = MEM32(y + 12u);
            r = y;
        } else {
            uint32_t y = MEM32(x + 4u);
            while (x == MEM32(y + 8u)) { x = y; y = MEM32(y + 4u); }
            r = y;
        }
    }
    cpu->eax = r;
    cpu->edx = 0u;
    cpu->esp = esp + 4u;
}

BS_FAST_STUB_2(Rb_tree_rebalance_for_erase,        0x01404c84u)
BS_FAST_STUB_4(Rb_tree_insert_and_rebalance,       0x01404c8au)

#define BS_CASE_FAST_STUB(name, vma) \
    case (vma): return g_recomp_stub_direct[bs_stub_direct_index(vma)] ? bs_fast_stub_##name : NULL

RecompX86Fn x86_thunk_fast_fn(uint32_t stub_vma) {
    extern int bs_diag_on;
    extern int bs_heap_probe_on;
    if (__builtin_expect(bs_diag_on != 0, 0)) return NULL;
    switch (stub_vma) {
        case 0x013f0236u: return bs_fast_stub_mach_absolute_time;
        case 0x013f01e2u: return bs_fast_stub_gettimeofday;
        case 0x013f032cu: return bs_fast_stub_pthread_main_np;
        case 0x013f0248u: return bs_heap_probe_on ? NULL : bs_fast_stub_malloc;
        case 0x013f018eu: return bs_heap_probe_on ? NULL : bs_fast_stub_free;
        case 0x013f0056u: return bs_fast_stub_bzero;
        case 0x01404c6cu: return bs_fast_stub_Rb_tree_decrement;
        case 0x01404c72u: return bs_fast_stub_Rb_tree_increment;
        case 0x01404c78u: return bs_fast_stub_Rb_tree_increment;
        BS_CASE_FAST_STUB(Rb_tree_rebalance_for_erase,         0x01404c84u);
        BS_CASE_FAST_STUB(Rb_tree_insert_and_rebalance,        0x01404c8au);
        BS_CASE_FAST_STUB(pthread_mutex_lock,                  0x013f033eu);
        BS_CASE_FAST_STUB(pthread_mutex_unlock,                0x013f034au);
        BS_CASE_FAST_STUB(memcmp,                              0x013f024eu);
        BS_CASE_FAST_STUB(memcpy,                              0x013f0254u);
        BS_CASE_FAST_STUB(memmove,                             0x013f025au);
        BS_CASE_FAST_STUB(memset,                              0x013f0260u);
        BS_CASE_FAST_STUB(glActiveTexture,                     0x013efb16u);
        BS_CASE_FAST_STUB(glBindBuffer,                        0x013efb40u);
        BS_CASE_FAST_STUB(glBindBufferBase,                    0x013efb4cu);
        BS_CASE_FAST_STUB(glBindFramebuffer,                   0x013efb5eu);
        BS_CASE_FAST_STUB(glBindSampler,                       0x013efb7cu);
        BS_CASE_FAST_STUB(glBindTexture,                       0x013efb82u);
        BS_CASE_FAST_STUB(glBlendFunc,                         0x013efba6u);
        BS_CASE_FAST_STUB(glBlendFuncSeparate,                 0x013efbacu);
        BS_CASE_FAST_STUB(glBufferData,                        0x013efbc4u);
        BS_CASE_FAST_STUB(glBufferSubData,                     0x013efbd6u);
        BS_CASE_FAST_STUB(glClear,                             0x013efbe8u);
        BS_CASE_FAST_STUB(glColorMask,                         0x013efc1eu);
        BS_CASE_FAST_STUB(glCullFace,                          0x013efc60u);
        BS_CASE_FAST_STUB(glDepthFunc,                         0x013efcc0u);
        BS_CASE_FAST_STUB(glDepthMask,                         0x013efcc6u);
        BS_CASE_FAST_STUB(glDisable,                           0x013efcd2u);
        BS_CASE_FAST_STUB(glDisableVertexAttribArray,          0x013efcd8u);
        BS_CASE_FAST_STUB(glDrawArrays,                        0x013efceau);
        BS_CASE_FAST_STUB(glDrawBuffers,                       0x013efcfcu);
        BS_CASE_FAST_STUB(glDrawElementsBaseVertex,            0x013efd08u);
        BS_CASE_FAST_STUB(glDrawElementsInstancedARB,          0x013efd0eu);
        BS_CASE_FAST_STUB(glDrawElementsInstancedBaseVertex,   0x013efd14u);
        BS_CASE_FAST_STUB(glEnable,                            0x013efd26u);
        BS_CASE_FAST_STUB(glEnableVertexAttribArray,           0x013efd2cu);
        BS_CASE_FAST_STUB(glFramebufferTexture2D,              0x013efd7au);
        BS_CASE_FAST_STUB(glMapBufferRange,                    0x013efe82u);
        BS_CASE_FAST_STUB(glScissor,                           0x013efefau);
        BS_CASE_FAST_STUB(glUniform1fv,                        0x013eff90u);
        BS_CASE_FAST_STUB(glUniform1i,                         0x013eff96u);
        BS_CASE_FAST_STUB(glUniform4fv,                        0x013effbau);
        BS_CASE_FAST_STUB(glUniform4iv,                        0x013effc0u);
        BS_CASE_FAST_STUB(glUniformMatrix4fv,                  0x013effdeu);
        BS_CASE_FAST_STUB(glUnmapBuffer,                       0x013effe4u);
        BS_CASE_FAST_STUB(glUseProgram,                        0x013efff0u);
        BS_CASE_FAST_STUB(glVertexAttribDivisorARB,            0x013f0002u);
        BS_CASE_FAST_STUB(glVertexAttribIPointer,              0x013f0008u);
        BS_CASE_FAST_STUB(glVertexAttribPointer,               0x013f000eu);
        BS_CASE_FAST_STUB(glViewport,                          0x013f001au);
        BS_CASE_FAST_STUB(ZNSs6appendEPKcm,                    0x01404c00u);
        BS_CASE_FAST_STUB(ZNSs6assignEPKcm,                    0x01404c0cu);
        BS_CASE_FAST_STUB(ZNSs6assignERKSs,                    0x01404c12u);
        BS_CASE_FAST_STUB(ZNSs9push_backEc,                    0x01404c30u);
        BS_CASE_FAST_STUB(ZNSsC1EPKcRKSaIcE,                   0x01404c36u);
        BS_CASE_FAST_STUB(ZNSsC1ERKSs,                         0x01404c3cu);
        default: return NULL;
    }
}

int x86_thunk_cdecl_dispatch_fast(X86Cpu* cpu, uint32_t stub_vma, int didx) {
    extern int bs_diag_on;
    if (__builtin_expect(bs_diag_on != 0, 0)) {
        if (bs_thunk_name(stub_vma)) thunk_hist_bump(stub_vma);
    }
    if (__builtin_expect(g_abi_special[didx] != 0u, 0)) {
        return x86_thunk_cdecl_dispatch_special(cpu, stub_vma);
    }

    void* fn = g_recomp_stub_direct[didx];
    if (__builtin_expect(!fn, 0)) {
        return 0;
    }

    const uint32_t esp = cpu->esp;
    g_x86_thunk_caller = MEM32(esp);

    typedef uintptr_t (*RecompFn12)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    uintptr_t ret = ((RecompFn12)fn)(
        MEM32(esp + 4u),  MEM32(esp + 8u),  MEM32(esp + 12u), MEM32(esp + 16u),
        MEM32(esp + 20u), MEM32(esp + 24u), MEM32(esp + 28u), MEM32(esp + 32u),
        MEM32(esp + 36u), MEM32(esp + 40u), MEM32(esp + 44u), MEM32(esp + 48u));
    cpu->eax = (uint32_t)ret;
    cpu->edx = (uint32_t)((uint64_t)ret >> 32);
    cpu->esp += 4u;
    return 1;
}

int x86_thunk_cdecl_dispatch(X86Cpu* cpu, uint32_t stub_vma) {
    extern int bs_diag_on;
    if (__builtin_expect(bs_diag_on != 0, 0)) {
        if (bs_thunk_name(stub_vma)) thunk_hist_bump(stub_vma);
    }

    const int didx = bs_stub_direct_index(stub_vma);
    if (__builtin_expect(didx < 0 || g_abi_special[didx] != 0u, 0)) {
        return x86_thunk_cdecl_dispatch_special(cpu, stub_vma);
    }

    void* fn = g_recomp_stub_direct[didx];
    if (__builtin_expect(!fn, 0)) {
        return 0;
    }

    const uint32_t esp = cpu->esp;
    g_x86_thunk_caller = MEM32(esp);

    typedef uintptr_t (*RecompFn12)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    uintptr_t ret = ((RecompFn12)fn)(
        MEM32(esp + 4u),  MEM32(esp + 8u),  MEM32(esp + 12u), MEM32(esp + 16u),
        MEM32(esp + 20u), MEM32(esp + 24u), MEM32(esp + 28u), MEM32(esp + 32u),
        MEM32(esp + 36u), MEM32(esp + 40u), MEM32(esp + 44u), MEM32(esp + 48u));
    cpu->eax = (uint32_t)ret;
    cpu->edx = (uint32_t)((uint64_t)ret >> 32);
    cpu->esp += 4u;
    return 1;
}
