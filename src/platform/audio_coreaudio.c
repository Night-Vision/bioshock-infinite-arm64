/**
 * audio_coreaudio.c — CoreAudio DefaultOutput AudioUnit sink with dual-ring mixer (Phase 5)
 *
 * Wwise and Bink each own an independent lock-free SPSC planar stereo ring buffer.
 * The CoreAudio render callback pulls from both rings and mixes them additively
 * with [-1.0f, 1.0f] clamping, preventing sequential FIFO interleaving/stuttering.
 */
#include "audio_coreaudio.h"
#include <AudioToolbox/AudioToolbox.h>
#include <AudioUnit/AudioUnit.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>

typedef struct BsPlanarRing {
    float*       buf;        /* [channels * capacity] planar */
    uint32_t     capacity;   /* frames */
    uint32_t     channels;
    _Atomic uint32_t write_pos;
    _Atomic uint32_t read_pos;
    _Atomic uint64_t frames_pushed;
    _Atomic uint64_t frames_dropped;
    _Atomic uint32_t peak_bits; /* float bits of rolling peak */
} BsPlanarRing;

typedef struct BioShockAudioState {
    AudioComponentInstance unit;
    bool                   initialized;
    bool                   running;
    _Atomic bool           stopping;
    bool                   probe_enabled;
    double                 sample_rate;
    uint32_t               channels;

    BsPlanarRing           wwise;
    BsPlanarRing           bink;

    BioShockAudioCallback  on_consumed;
    void*                  user_data;

    _Atomic uint64_t       callbacks;
    _Atomic uint64_t       wwise_underruns;
    _Atomic uint32_t       out_peak_bits;
} BioShockAudioState;

static BioShockAudioState g_audio;

static void ring_record_peak(_Atomic uint32_t* peak_bits, float p) {
    uint32_t cur = atomic_load_explicit(peak_bits, memory_order_relaxed);
    float cur_f = 0.0f;
    memcpy(&cur_f, &cur, sizeof(float));
    while (p > cur_f) {
        uint32_t desired = 0;
        memcpy(&desired, &p, sizeof(float));
        if (atomic_compare_exchange_weak_explicit(peak_bits, &cur, desired,
                                                  memory_order_relaxed, memory_order_relaxed)) {
            break;
        }
        memcpy(&cur_f, &cur, sizeof(float));
    }
}

static float ring_read_peak(const _Atomic uint32_t* peak_bits) {
    uint32_t bits = atomic_load_explicit(peak_bits, memory_order_relaxed);
    float f = 0.0f;
    memcpy(&f, &bits, sizeof(float));
    return f;
}

static float ring_exchange_peak(_Atomic uint32_t* peak_bits) {
    uint32_t bits = atomic_exchange_explicit(peak_bits, 0u, memory_order_relaxed);
    float f = 0.0f;
    memcpy(&f, &bits, sizeof(float));
    return f;
}

static uint32_t ring_avail(const BsPlanarRing* r) {
    if (!r->buf || r->capacity == 0) return 0;
    uint32_t w = atomic_load_explicit(&r->write_pos, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&r->read_pos, memory_order_relaxed);
    return w - rd;
}

static int ring_init(BsPlanarRing* r, uint32_t capacity, uint32_t channels) {
    r->buf = (float*)calloc((size_t)capacity * (size_t)channels, sizeof(float));
    if (!r->buf) return -1;
    r->capacity = capacity;
    r->channels = channels;
    atomic_store(&r->write_pos, 0u);
    atomic_store(&r->read_pos, 0u);
    atomic_store(&r->frames_pushed, 0ull);
    atomic_store(&r->frames_dropped, 0ull);
    atomic_store(&r->peak_bits, 0u);
    return 0;
}

static void ring_free(BsPlanarRing* r) {
    free(r->buf);
    r->buf = NULL;
    r->capacity = 0;
    r->channels = 0;
}

static uint32_t ring_push_planar(BsPlanarRing* r, const float* const* planes, uint32_t frame_count) {
    if (!r->buf || !planes || frame_count == 0) return 0;

    uint32_t w  = atomic_load_explicit(&r->write_pos, memory_order_relaxed);
    uint32_t rd = atomic_load_explicit(&r->read_pos, memory_order_acquire);
    uint32_t used = w - rd;
    uint32_t free_frames = (used < r->capacity) ? (r->capacity - used) : 0u;
    uint32_t to_write = (frame_count < free_frames) ? frame_count : free_frames;

    if (to_write < frame_count) {
        atomic_fetch_add_explicit(&r->frames_dropped, (uint64_t)(frame_count - to_write),
                                  memory_order_relaxed);
    }

    float peak = 0.0f;
    for (uint32_t ch = 0; ch < r->channels; ch++) {
        const float* src = planes[ch];
        if (!src) continue;
        float* dst_base = r->buf + (size_t)ch * r->capacity;
        for (uint32_t i = 0; i < to_write; i++) {
            float s = src[i];
            float a = fabsf(s);
            if (a > peak) peak = a;
            dst_base[(w + i) % r->capacity] = s;
        }
    }
    if (to_write > 0) {
        atomic_store_explicit(&r->write_pos, w + to_write, memory_order_release);
        atomic_fetch_add_explicit(&r->frames_pushed, (uint64_t)to_write, memory_order_relaxed);
        if (peak > 0.0f) ring_record_peak(&r->peak_bits, peak);
    }
    return to_write;
}

static inline float clamp_sample(float s) {
    if (s > 1.0f) return 1.0f;
    if (s < -1.0f) return -1.0f;
    return s;
}

static uint32_t ring_pop_add(BsPlanarRing* r, float* const* out_planes, uint32_t out_ch,
                             uint32_t frame_count, bool overwrite) {
    uint32_t w  = atomic_load_explicit(&r->write_pos, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&r->read_pos, memory_order_relaxed);
    uint32_t avail = w - rd;
    uint32_t to_read = (avail < frame_count) ? avail : frame_count;

    for (uint32_t ch = 0; ch < out_ch; ch++) {
        float* dst = out_planes[ch];
        if (!dst) continue;
        if (ch < r->channels && r->buf && to_read > 0) {
            const float* src_base = r->buf + (size_t)ch * r->capacity;
            if (overwrite) {
                for (uint32_t i = 0; i < to_read; i++) {
                    dst[i] = src_base[(rd + i) % r->capacity];
                }
                if (to_read < frame_count) {
                    memset(dst + to_read, 0, (frame_count - to_read) * sizeof(float));
                }
            } else {
                for (uint32_t i = 0; i < to_read; i++) {
                    dst[i] = clamp_sample(dst[i] + src_base[(rd + i) % r->capacity]);
                }
            }
        } else if (overwrite) {
            memset(dst, 0, frame_count * sizeof(float));
        }
    }
    if (to_read > 0) {
        atomic_store_explicit(&r->read_pos, rd + to_read, memory_order_release);
    }
    return to_read;
}

void bs_audio_render_mix(float* out_l, float* out_r, uint32_t frame_count) {
    if (!g_audio.initialized || !out_l || !out_r || frame_count == 0) return;

    /* Pull Wwise BEFORE consuming if its ring has fewer than frame_count frames ready. */
    if (g_audio.on_consumed) {
        int pulls = 0;
        while (ring_avail(&g_audio.wwise) < frame_count && pulls < 2) {
            g_audio.on_consumed(g_audio.user_data);
            pulls++;
        }
    }

    float* out_planes[2] = { out_l, out_r };
    uint32_t wwise_read = ring_pop_add(&g_audio.wwise, out_planes, 2u, frame_count, true);
    if (wwise_read < frame_count) {
        atomic_fetch_add_explicit(&g_audio.wwise_underruns, 1ull, memory_order_relaxed);
    }
    (void)ring_pop_add(&g_audio.bink, out_planes, 2u, frame_count, false);

    float out_peak = 0.0f;
    for (uint32_t i = 0; i < frame_count; i++) {
        float al = fabsf(out_l[i]);
        float ar = fabsf(out_r[i]);
        if (al > out_peak) out_peak = al;
        if (ar > out_peak) out_peak = ar;
    }
    if (out_peak > 0.0f) ring_record_peak(&g_audio.out_peak_bits, out_peak);
    atomic_fetch_add_explicit(&g_audio.callbacks, 1ull, memory_order_relaxed);
}

static OSStatus render_callback(void* inRefCon,
                                AudioUnitRenderActionFlags* ioActionFlags,
                                const AudioTimeStamp* inTimeStamp,
                                UInt32 inBusNumber,
                                UInt32 inNumberFrames,
                                AudioBufferList* ioData) {
    (void)inRefCon; (void)ioActionFlags; (void)inTimeStamp; (void)inBusNumber;

    if (!g_audio.initialized || !ioData || ioData->mNumberBuffers == 0) {
        return noErr;
    }
    if (atomic_load_explicit(&g_audio.stopping, memory_order_acquire)) {
        for (uint32_t ch = 0; ch < ioData->mNumberBuffers; ch++) {
            if (ioData->mBuffers[ch].mData && ioData->mBuffers[ch].mDataByteSize > 0)
                memset(ioData->mBuffers[ch].mData, 0, ioData->mBuffers[ch].mDataByteSize);
        }
        return noErr;
    }

    /* Pull Wwise synchronously if the ring is low so the current buffer gets fresh PCM. */
    if (g_audio.on_consumed) {
        int pulls = 0;
        while (ring_avail(&g_audio.wwise) < inNumberFrames && pulls < 2) {
            g_audio.on_consumed(g_audio.user_data);
            pulls++;
        }
    }

    float* out_planes[8] = {0};
    uint32_t out_ch = ioData->mNumberBuffers < 8u ? ioData->mNumberBuffers : 8u;
    for (uint32_t ch = 0; ch < out_ch; ch++) {
        out_planes[ch] = (float*)ioData->mBuffers[ch].mData;
    }

    uint32_t wwise_read = ring_pop_add(&g_audio.wwise, out_planes, out_ch, inNumberFrames, true);
    if (wwise_read < inNumberFrames) {
        atomic_fetch_add_explicit(&g_audio.wwise_underruns, 1ull, memory_order_relaxed);
    }
    (void)ring_pop_add(&g_audio.bink, out_planes, out_ch, inNumberFrames, false);

    float out_peak = 0.0f;
    for (uint32_t ch = 0; ch < out_ch; ch++) {
        float* dst = out_planes[ch];
        if (!dst) continue;
        for (uint32_t i = 0; i < inNumberFrames; i++) {
            float a = fabsf(dst[i]);
            if (a > out_peak) out_peak = a;
        }
    }
    if (out_peak > 0.0f) ring_record_peak(&g_audio.out_peak_bits, out_peak);

    uint64_t cb_n = atomic_fetch_add_explicit(&g_audio.callbacks, 1ull, memory_order_relaxed) + 1ull;
    /* Periodic audio telemetry is env-gated (BS_AUDIO_PROBE=1, default OFF) to keep CoreAudio's
     * real-time render callback free of stdio locks and stderr writes during normal play. */
    if (g_audio.probe_enabled && (cb_n == 1ull || cb_n == 64ull || (cb_n % 200ull) == 0ull)) {
        float wp = ring_exchange_peak(&g_audio.wwise.peak_bits);
        float bp = ring_exchange_peak(&g_audio.bink.peak_bits);
        float op = ring_exchange_peak(&g_audio.out_peak_bits);
        fprintf(stderr,
                "[audio-probe] cb=%llu frames=%u out_peak=%.4f "
                "wwise(push=%llu drop=%llu underrun=%llu peak=%.4f) "
                "bink(push=%llu drop=%llu peak=%.4f)\n",
                (unsigned long long)cb_n, (unsigned)inNumberFrames, op,
                (unsigned long long)atomic_load_explicit(&g_audio.wwise.frames_pushed, memory_order_relaxed),
                (unsigned long long)atomic_load_explicit(&g_audio.wwise.frames_dropped, memory_order_relaxed),
                (unsigned long long)atomic_load_explicit(&g_audio.wwise_underruns, memory_order_relaxed),
                wp,
                (unsigned long long)atomic_load_explicit(&g_audio.bink.frames_pushed, memory_order_relaxed),
                (unsigned long long)atomic_load_explicit(&g_audio.bink.frames_dropped, memory_order_relaxed),
                bp);
    }

    return noErr;
}

int bs_audio_init(const BioShockAudioConfig* config) {
    if (g_audio.initialized) return 0;
    memset(&g_audio, 0, sizeof(g_audio));

    g_audio.sample_rate = (config && config->sample_rate > 0.0) ? config->sample_rate : 48000.0;
    g_audio.channels    = (config && config->out_channels > 0) ? config->out_channels : 2u;
    uint32_t wwise_cap  = (config && config->ring_frames > 0) ? config->ring_frames : 16384u;
    /* 131072 frames (~2.73s at 48 kHz) absorbs Bink intro/cutscene pre-buffer bursts without drops. */
    uint32_t bink_cap   = (wwise_cap < 131072u) ? 131072u : wwise_cap;
    const char* probe_env = getenv("BS_AUDIO_PROBE");
    g_audio.probe_enabled = (probe_env && probe_env[0] == '1');
    g_audio.on_consumed = config ? config->on_buffer_consumed : NULL;
    g_audio.user_data   = config ? config->user_data : NULL;

    if (ring_init(&g_audio.wwise, wwise_cap, g_audio.channels) != 0) {
        return -1;
    }
    if (ring_init(&g_audio.bink, bink_cap, g_audio.channels) != 0) {
        ring_free(&g_audio.wwise);
        return -1;
    }

    AudioComponentDescription desc = {
        .componentType         = kAudioUnitType_Output,
        .componentSubType      = kAudioUnitSubType_DefaultOutput,
        .componentManufacturer = kAudioUnitManufacturer_Apple,
        .componentFlags        = 0,
        .componentFlagsMask    = 0
    };

    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (!comp) {
        fprintf(stderr, "[audio] AudioComponentFindNext(DefaultOutput) failed\n");
        ring_free(&g_audio.bink);
        ring_free(&g_audio.wwise);
        return -1;
    }

    OSStatus st = AudioComponentInstanceNew(comp, &g_audio.unit);
    if (st != noErr) {
        fprintf(stderr, "[audio] AudioComponentInstanceNew failed: %d\n", (int)st);
        ring_free(&g_audio.bink);
        ring_free(&g_audio.wwise);
        return -1;
    }

    AudioStreamBasicDescription asbd = {
        .mSampleRate       = g_audio.sample_rate,
        .mFormatID         = kAudioFormatLinearPCM,
        .mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved,
        .mBytesPerPacket   = sizeof(float),
        .mFramesPerPacket  = 1,
        .mBytesPerFrame    = sizeof(float),
        .mChannelsPerFrame = g_audio.channels,
        .mBitsPerChannel   = 32
    };

    st = AudioUnitSetProperty(g_audio.unit,
                              kAudioUnitProperty_StreamFormat,
                              kAudioUnitScope_Input,
                              0,
                              &asbd,
                              sizeof(asbd));
    if (st != noErr) {
        fprintf(stderr, "[audio] AudioUnitSetProperty(StreamFormat) failed: %d\n", (int)st);
        AudioComponentInstanceDispose(g_audio.unit);
        ring_free(&g_audio.bink);
        ring_free(&g_audio.wwise);
        return -1;
    }

    AURenderCallbackStruct cb = {
        .inputProc       = render_callback,
        .inputProcRefCon = &g_audio
    };
    st = AudioUnitSetProperty(g_audio.unit,
                              kAudioUnitProperty_SetRenderCallback,
                              kAudioUnitScope_Input,
                              0,
                              &cb,
                              sizeof(cb));
    if (st != noErr) {
        fprintf(stderr, "[audio] AudioUnitSetProperty(SetRenderCallback) failed: %d\n", (int)st);
        AudioComponentInstanceDispose(g_audio.unit);
        ring_free(&g_audio.bink);
        ring_free(&g_audio.wwise);
        return -1;
    }

    st = AudioUnitInitialize(g_audio.unit);
    if (st != noErr) {
        fprintf(stderr, "[audio] AudioUnitInitialize failed: %d\n", (int)st);
        AudioComponentInstanceDispose(g_audio.unit);
        ring_free(&g_audio.bink);
        ring_free(&g_audio.wwise);
        return -1;
    }

    g_audio.initialized = true;
    return 0;
}

int bs_audio_init_offline(const BioShockAudioConfig* config) {
    if (g_audio.initialized) return 0;
    memset(&g_audio, 0, sizeof(g_audio));
    g_audio.sample_rate = (config && config->sample_rate > 0.0) ? config->sample_rate : 48000.0;
    g_audio.channels    = (config && config->out_channels > 0) ? config->out_channels : 2u;
    uint32_t wwise_cap  = (config && config->ring_frames > 0) ? config->ring_frames : 16384u;
    uint32_t bink_cap   = (wwise_cap < 131072u) ? 131072u : wwise_cap;
    const char* probe_env = getenv("BS_AUDIO_PROBE");
    g_audio.probe_enabled = (probe_env && probe_env[0] == '1');
    g_audio.on_consumed = config ? config->on_buffer_consumed : NULL;
    g_audio.user_data   = config ? config->user_data : NULL;
    if (ring_init(&g_audio.wwise, wwise_cap, g_audio.channels) != 0) return -1;
    if (ring_init(&g_audio.bink, bink_cap, g_audio.channels) != 0) {
        ring_free(&g_audio.wwise);
        return -1;
    }
    g_audio.unit = NULL;
    g_audio.initialized = true;
    return 0;
}

void bs_audio_shutdown(void) {
    if (!g_audio.initialized) return;
    bs_audio_stop();
    if (g_audio.unit) {
        AudioUnitUninitialize(g_audio.unit);
        AudioComponentInstanceDispose(g_audio.unit);
        g_audio.unit = NULL;
    }
    ring_free(&g_audio.bink);
    ring_free(&g_audio.wwise);
    g_audio.initialized = false;
}

int bs_audio_start(void) {
    if (!g_audio.initialized) return -1;
    if (g_audio.running) return 0;
    atomic_store_explicit(&g_audio.stopping, false, memory_order_release);
    OSStatus st = AudioOutputUnitStart(g_audio.unit);
    if (st != noErr) {
        fprintf(stderr, "[audio] AudioOutputUnitStart failed: %d\n", (int)st);
        return -1;
    }
    g_audio.running = true;
    return 0;
}

int bs_audio_stop(void) {
    if (!g_audio.initialized) return 0;
    /* Signal the real-time render callback to short-circuit BEFORE calling
     * AudioOutputUnitStop(), breaking any AB-BA deadlock with guest Wwise locks. */
    atomic_store_explicit(&g_audio.stopping, true, memory_order_release);
    if (!g_audio.running) return 0;
    AudioOutputUnitStop(g_audio.unit);
    g_audio.running = false;
    return 0;
}

bool bs_audio_is_running(void) {
    return g_audio.running;
}

uint32_t bs_audio_push_planar(const float* const* planes, uint32_t frame_count) {
    if (!g_audio.initialized) return 0;
    return ring_push_planar(&g_audio.wwise, planes, frame_count);
}

uint32_t bs_audio_push_bink_planar(const float* const* planes, uint32_t frame_count) {
    if (!g_audio.initialized) return 0;
    return ring_push_planar(&g_audio.bink, planes, frame_count);
}

uint32_t bs_audio_push_interleaved(const float* interleaved, uint32_t frame_count) {
    if (!g_audio.initialized || !interleaved || frame_count == 0) return 0;

    BsPlanarRing* r = &g_audio.wwise;
    uint32_t w  = atomic_load_explicit(&r->write_pos, memory_order_relaxed);
    uint32_t rd = atomic_load_explicit(&r->read_pos, memory_order_acquire);
    uint32_t used = w - rd;
    uint32_t free_frames = (used < r->capacity) ? (r->capacity - used) : 0u;
    uint32_t to_write = (frame_count < free_frames) ? frame_count : free_frames;

    if (to_write < frame_count) {
        atomic_fetch_add_explicit(&r->frames_dropped, (uint64_t)(frame_count - to_write),
                                  memory_order_relaxed);
    }

    float peak = 0.0f;
    for (uint32_t i = 0; i < to_write; i++) {
        uint32_t idx = (w + i) % r->capacity;
        for (uint32_t ch = 0; ch < r->channels; ch++) {
            float s = interleaved[i * r->channels + ch];
            float a = fabsf(s);
            if (a > peak) peak = a;
            r->buf[(size_t)ch * r->capacity + idx] = s;
        }
    }
    if (to_write > 0) {
        atomic_store_explicit(&r->write_pos, w + to_write, memory_order_release);
        atomic_fetch_add_explicit(&r->frames_pushed, (uint64_t)to_write, memory_order_relaxed);
        if (peak > 0.0f) ring_record_peak(&r->peak_bits, peak);
    }
    return to_write;
}

uint32_t bs_audio_available_frames(void) {
    if (!g_audio.initialized) return 0;
    return ring_avail(&g_audio.wwise);
}

uint32_t bs_audio_bink_available_frames(void) {
    if (!g_audio.initialized) return 0;
    return ring_avail(&g_audio.bink);
}

void bs_audio_clear_bink(void) {
    if (!g_audio.initialized || !g_audio.bink.buf) return;
    uint32_t w = atomic_load_explicit(&g_audio.bink.write_pos, memory_order_acquire);
    atomic_store_explicit(&g_audio.bink.read_pos, w, memory_order_release);
}

void bs_audio_get_stats(BioShockAudioStats* out_stats) {
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    if (!g_audio.initialized) return;
    out_stats->callbacks            = atomic_load_explicit(&g_audio.callbacks, memory_order_relaxed);
    out_stats->wwise_frames_pushed  = atomic_load_explicit(&g_audio.wwise.frames_pushed, memory_order_relaxed);
    out_stats->wwise_frames_dropped = atomic_load_explicit(&g_audio.wwise.frames_dropped, memory_order_relaxed);
    out_stats->wwise_underruns      = atomic_load_explicit(&g_audio.wwise_underruns, memory_order_relaxed);
    out_stats->bink_frames_pushed   = atomic_load_explicit(&g_audio.bink.frames_pushed, memory_order_relaxed);
    out_stats->bink_frames_dropped  = atomic_load_explicit(&g_audio.bink.frames_dropped, memory_order_relaxed);
    out_stats->wwise_peak           = ring_read_peak(&g_audio.wwise.peak_bits);
    out_stats->bink_peak            = ring_read_peak(&g_audio.bink.peak_bits);
    out_stats->out_peak             = ring_read_peak(&g_audio.out_peak_bits);
}
