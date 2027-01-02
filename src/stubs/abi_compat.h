/**
 * abi_compat.h — i386 → arm64-apple-macos12+ ABI & Timer Compatibility (Phase 4)
 *
 * Key ABI differences audited against BioShock3 decompilation:
 *   1. Pointer size: i386 = 4 bytes, arm64 = 8 bytes.
 *      Never cast pointers to uint32_t / int / unsigned long for storage.
 *      Note: UE3's FMallocAnsi::Malloc(unsigned long, unsigned long) changes
 *      from 32-bit unsigned long on i386 to 64-bit unsigned long on LP64 arm64.
 *   2. long double: i386 = 80-bit extended (16-byte aligned), arm64 macOS = 64-bit IEEE754.
 *      Used in FUN_00004ab5 (_GetCurrentEventTime) and FUN_00ae5a84 (Bink FPS calc).
 *      Use `double` explicitly in ported code.
 *   3. mach_absolute_time() (FUN_00011375 @ 0x00011375):
 *      On Intel Mac timebase is 1/1 (1 ns/tick).
 *      On Apple Silicon (ARM64), timebase is 125/3 (~41.67 ns/tick, 24 MHz).
 *      Always scale via mach_timebase_info().
 *   4. Calling conventions: __cdecl / __thiscall / __stdcall / __regparm3 in
 *      decompiled i386 code are all no-ops on AAPCS64 (register-based).
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <mach/mach_time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Strip i386-only calling convention qualifiers on ARM64 ---- */
#if defined(__aarch64__) || defined(_M_ARM64)
  #ifndef __cdecl
    #define __cdecl
  #endif
  #ifndef __stdcall
    #define __stdcall
  #endif
  #ifndef __thiscall
    #define __thiscall
  #endif
  #ifndef __fastcall
    #define __fastcall
  #endif
#endif

/* ---- Win32 / UE3 scalar types (preserve 32-bit widths from i386) ---- */
typedef uint32_t bs_dword_t;
typedef uint32_t bs_uint_t;
typedef int32_t  bs_bool_t;
typedef uintptr_t bs_ulong_ptr_t;
typedef intptr_t  bs_long_ptr_t;

/* ---- Apple Silicon 24 MHz-safe high-res timer (replaces FUN_00011375) ---- */
static inline uint64_t bs_mach_time_ns(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) {
        mach_timebase_info(&tb);
    }
    uint64_t t = mach_absolute_time();
    return (t * (uint64_t)tb.numer) / (uint64_t)tb.denom;
}

static inline double bs_mach_seconds_per_cycle(void) {
    mach_timebase_info_data_t tb = {0, 0};
    mach_timebase_info(&tb);
    return ((double)tb.numer / (double)tb.denom) * 1e-9;
}

#ifdef __cplusplus
}
#endif
