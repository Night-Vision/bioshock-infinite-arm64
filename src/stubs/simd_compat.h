/**
 * simd_compat.h — Drop-in SSE/AVX → ARM64 NEON via SIMDe (Phase 4)
 *
 * Replaces <immintrin.h>, <xmmintrin.h>, <emmintrin.h>, <pmmintrin.h> on ARM64.
 * Also provides BioShock3's custom SSE helpers found in symbols_demangled.txt:
 *   - _mm_rotateleft4_ps (0x001d38b0)
 *   - _mm_hadd_ps        (0x001d38c3)
 */
#pragma once

#ifndef SIMDE_ENABLE_NATIVE_ALIASES
#define SIMDE_ENABLE_NATIVE_ALIASES
#endif

#include <simde/x86/avx.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * BioShock3 custom intrinsic @ 0x001d38b0:
 * _mm_rotateleft4_ps(__m128 a, __m128 b)
 */
static inline __m128 bs_mm_rotateleft4_ps(__m128 a, __m128 b) {
    (void)b;
    return _mm_shuffle_ps(a, a, _MM_SHUFFLE(0, 3, 2, 1));
}

#ifdef __cplusplus
}
#endif
