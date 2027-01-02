/**
 * test_abi_simd.c — Compile & runtime sanity test for Phases 1–4 on ARM64
 */
#include <stdio.h>
#include <assert.h>
#include <stddef.h>

#include "simd_compat.h"
#include "abi_compat.h"
#include "bink_stub.h"
#include "quicktime_stub.h"
#include "aspyr_stub.h"
#include "augraph_stub.h"
#include "cgl_compat.h"
#include "event_loop_sdl2.h"
#include "gl_context_sdl2.h"

int main(void) {
    /* 1. Verify BINK struct offsets match i386 binary expectations (+0x08 Frames, +0x0C FrameNum) */
    assert(offsetof(BINK, Frames)   == 0x08);
    assert(offsetof(BINK, FrameNum) == 0x0C);

    /* 2. Verify SIMDe SSE3 _mm_hadd_ps & custom rotateleft4_ps on ARM64 NEON */
    __m128 a = _mm_set_ps(4.0f, 3.0f, 2.0f, 1.0f);
    __m128 b = _mm_set_ps(8.0f, 7.0f, 6.0f, 5.0f);
    __m128 h = _mm_hadd_ps(a, b);
    float out[4];
    _mm_storeu_ps(out, h);
    assert(out[0] == 3.0f && out[1] == 7.0f && out[2] == 11.0f && out[3] == 15.0f);

    __m128 rot = bs_mm_rotateleft4_ps(a, b);
    _mm_storeu_ps(out, rot);
    assert(out[0] == 2.0f && out[1] == 3.0f && out[2] == 4.0f && out[3] == 1.0f);

    /* 3. Verify Apple Silicon mach_timebase_info scaling */
    uint64_t t0 = bs_mach_time_ns();
    uint64_t t1 = bs_mach_time_ns();
    assert(t1 >= t0);
    assert(bs_mach_seconds_per_cycle() > 0.0);

    /* 4. Verify ARM64 pointer & scalar sizes */
    assert(sizeof(void*) == 8);
    assert(sizeof(bs_dword_t) == 4);
    assert(sizeof(bs_ulong_ptr_t) == 8);

    printf("PASS: test_abi_simd (ARM64 NEON SIMDe, BINK offsets, mach_timebase, ABI)\n");
    return 0;
}
