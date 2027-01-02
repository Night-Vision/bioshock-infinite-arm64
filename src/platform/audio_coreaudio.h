/**
 * audio_coreaudio.h — CoreAudio HAL Output sink for BioShock Infinite ARM64 (Phase 5)
 *
 * Replaces Wwise's 32-bit AUGraph/CoreAudio sink and Bink's audio output with a
 * native ARM64 AudioUnit (kAudioUnitSubType_DefaultOutput) driving 48 kHz float32
 * planar stereo with independent Wwise and Bink lock-free ring buffers that mix
 * additively (with [-1, 1] clamping) instead of colliding in a single FIFO.
 */
#ifndef BIOSHOCK_AUDIO_COREAUDIO_H
#define BIOSHOCK_AUDIO_COREAUDIO_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*BioShockAudioCallback)(void* user_data);

typedef struct BioShockAudioConfig {
    double                sample_rate;        /* Default: 48000.0 */
    uint32_t              in_channels;        /* Default: 2 */
    uint32_t              out_channels;       /* Default: 2 */
    uint32_t              ring_frames;        /* Wwise ring size in frames (default: 16384) */
    BioShockAudioCallback on_buffer_consumed; /* Optional: wakes Wwise producer thread/callback */
    void*                 user_data;
} BioShockAudioConfig;

typedef struct BioShockAudioStats {
    uint64_t callbacks;
    uint64_t wwise_frames_pushed;
    uint64_t wwise_frames_dropped;
    uint64_t wwise_underruns;
    uint64_t bink_frames_pushed;
    uint64_t bink_frames_dropped;
    float    wwise_peak;
    float    bink_peak;
    float    out_peak;
} BioShockAudioStats;

int      bs_audio_init(const BioShockAudioConfig* config);
/* Offline/headless ring-buffer init (no CoreAudio HAL device) for unit tests. */
int      bs_audio_init_offline(const BioShockAudioConfig* config);
void     bs_audio_shutdown(void);
int      bs_audio_start(void);
int      bs_audio_stop(void);
bool     bs_audio_is_running(void);

/* Push planar float32 frames into the Wwise ring buffer.
 * planes[ch] holds frame_count samples for channel ch (0..channels-1).
 * Returns frames actually written (< frame_count if ring full). */
uint32_t bs_audio_push_planar(const float* const* planes, uint32_t frame_count);

/* Push planar float32 frames into the dedicated Bink ring buffer.
 * Mixed additively with Wwise output in the CoreAudio render callback. */
uint32_t bs_audio_push_bink_planar(const float* const* planes, uint32_t frame_count);

/* Push interleaved float32 frames into the Wwise ring buffer. */
uint32_t bs_audio_push_interleaved(const float* interleaved, uint32_t frame_count);

/* Available buffered frames in Wwise / Bink rings. */
uint32_t bs_audio_available_frames(void);
uint32_t bs_audio_bink_available_frames(void);
void     bs_audio_clear_bink(void);

/* Snapshot current audio telemetry counters and rolling peaks. */
void     bs_audio_get_stats(BioShockAudioStats* out_stats);

/* Deterministic offline mix helper (same code path as render_callback) for unit tests. */
void     bs_audio_render_mix(float* out_l, float* out_r, uint32_t frame_count);

#ifdef __cplusplus
}
#endif

#endif /* BIOSHOCK_AUDIO_COREAUDIO_H */
