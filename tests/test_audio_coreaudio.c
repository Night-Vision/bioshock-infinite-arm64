/**
 * test_audio_coreaudio.c — Unit tests for CoreAudio dual-ring Wwise+Bink mixer (Phase 5)
 */
#include "audio_coreaudio.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

static int g_cb_pulls = 0;
static void test_wwise_pull(void* ud) {
    (void)ud;
    g_cb_pulls++;
    float l[256], r[256];
    for (int i = 0; i < 256; i++) {
        l[i] = 0.25f;
        r[i] = -0.25f;
    }
    const float* planes[2] = { l, r };
    bs_audio_push_planar(planes, 256);
}

int main(void) {
    /* Test 1: Separate Wwise + Bink rings mix additively with clamping & telemetry. */
    BioShockAudioConfig cfg = {
        .sample_rate        = 48000.0,
        .in_channels        = 2,
        .out_channels       = 2,
        .ring_frames        = 4096,
        .on_buffer_consumed = NULL,
        .user_data          = NULL
    };

    int rc = bs_audio_init(&cfg);
    if (rc != 0) rc = bs_audio_init_offline(&cfg);
    assert(rc == 0);

    float wl[256], wr[256], bl[256], br[256];
    for (int i = 0; i < 256; i++) {
        wl[i] = 0.40f;
        wr[i] = -0.60f;
        bl[i] = 0.30f;
        br[i] = -0.70f; /* -0.60 + -0.70 = -1.30 -> clamps to -1.0f */
    }
    const float* w_planes[2] = { wl, wr };
    const float* b_planes[2] = { bl, br };
    assert(bs_audio_push_planar(w_planes, 256) == 256);
    assert(bs_audio_push_bink_planar(b_planes, 256) == 256);
    assert(bs_audio_available_frames() == 256);
    assert(bs_audio_bink_available_frames() == 256);

    float out_l[256] = {0}, out_r[256] = {0};
    bs_audio_render_mix(out_l, out_r, 256);
    for (int i = 0; i < 256; i++) {
        assert(fabsf(out_l[i] - 0.70f) < 1e-5f);
        assert(fabsf(out_r[i] - (-1.00f)) < 1e-5f);
    }
    assert(bs_audio_available_frames() == 0);
    assert(bs_audio_bink_available_frames() == 0);

    /* Next render with empty rings should zero-fill and record a Wwise underrun. */
    bs_audio_render_mix(out_l, out_r, 256);
    assert(out_l[0] == 0.0f && out_r[0] == 0.0f);

    BioShockAudioStats st;
    bs_audio_get_stats(&st);
    assert(st.callbacks == 2);
    assert(st.wwise_frames_pushed == 256);
    assert(st.bink_frames_pushed == 256);
    assert(st.wwise_underruns == 1);
    assert(fabsf(st.wwise_peak - 0.60f) < 1e-5f);
    assert(fabsf(st.bink_peak - 0.70f) < 1e-5f);
    assert(fabsf(st.out_peak - 1.00f) < 1e-5f);

    bs_audio_shutdown();

    /* Test 2: Synchronous Wwise pull callback fills ring before consumption (no underrun). */
    g_cb_pulls = 0;
    cfg.on_buffer_consumed = test_wwise_pull;
    rc = bs_audio_init(&cfg);
    if (rc != 0) rc = bs_audio_init_offline(&cfg);
    assert(rc == 0);
    bs_audio_render_mix(out_l, out_r, 256);
    assert(g_cb_pulls == 1);
    assert(fabsf(out_l[0] - 0.25f) < 1e-5f);
    assert(fabsf(out_r[0] - (-0.25f)) < 1e-5f);
    bs_audio_get_stats(&st);
    assert(st.wwise_underruns == 0);

    /* Test 3: bs_audio_clear_bink drains queued Bink audio immediately (used on intro skip). */
    assert(bs_audio_push_bink_planar(b_planes, 256) == 256);
    assert(bs_audio_bink_available_frames() == 256);
    bs_audio_clear_bink();
    assert(bs_audio_bink_available_frames() == 0);

    /* Test 4: Bink ring absorbs a 65536-frame (~1.36s @ 48 kHz) pre-buffer burst with 0 drops. */
    for (int k = 0; k < 256; k++) {
        assert(bs_audio_push_bink_planar(b_planes, 256) == 256);
    }
    assert(bs_audio_bink_available_frames() == 65536);
    bs_audio_get_stats(&st);
    assert(st.bink_frames_dropped == 0);
    bs_audio_clear_bink();
    assert(bs_audio_bink_available_frames() == 0);

    bs_audio_shutdown();

    printf("PASS: test_audio_coreaudio (dual-ring Wwise+Bink additive mix, clamp, underrun, pull, clear, burst)\n");
    return 0;
}
