/**
 * bink_stub.c — FFmpeg-backed implementation of all 19 Bink symbols for ARM64 port
 *
 * Implements BINK struct offsets (+0x08 Frames, +0x0C FrameNum), the
 * BinkGetFrameBuffersInfo / BinkRegisterFrameBuffers planar YUV420P pipeline,
 * and Bink audio stream decoding + 48kHz stereo planar float32 resampling.
 */
#include "bink_stub.h"
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavformat/avio.h>
#include <libavutil/mem.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct BinkMemReader {
    uint8_t*       owned_buf;
    const uint8_t* data;
    size_t         size;
    size_t         pos;
} BinkMemReader;

typedef struct BinkFFmpegState {
    AVFormatContext*   fmt_ctx;
    AVIOContext*       avio_ctx;
    BinkMemReader      mem_reader;
    AVCodecContext*    codec_ctx;
    AVFrame*           frame;
    AVPacket*          pkt;
    struct SwsContext* sws_ctx;
    BINKFRAMEBUFFERS*  registered_fb;
    int                video_stream_idx;
    int                eof;
    int                paused;
    uint32_t           fps_num;
    uint32_t           fps_den;
    uint64_t           last_frame_ns;

    /* Audio decode + resample to 48kHz stereo FLTP */
    AVCodecContext*    audio_ctx;
    AVFrame*           audio_frame;
    SwrContext*        swr_ctx;
    int                audio_stream_idx;
    float*             pcm_l;
    float*             pcm_r;
    uint32_t           pcm_cap;
    float              volume;
} BinkFFmpegState;

static int bink_mem_read(void* opaque, uint8_t* buf, int buf_size) {
    BinkMemReader* r = (BinkMemReader*)opaque;
    if (!r || !r->data || buf_size <= 0) return AVERROR(EINVAL);
    if (r->pos >= r->size) return AVERROR_EOF;
    size_t avail = r->size - r->pos;
    size_t n = (size_t)buf_size < avail ? (size_t)buf_size : avail;
    memcpy(buf, r->data + r->pos, n);
    r->pos += n;
    return (int)n;
}

static int64_t bink_mem_seek(void* opaque, int64_t offset, int whence) {
    BinkMemReader* r = (BinkMemReader*)opaque;
    if (!r || !r->data) return AVERROR(EINVAL);
    if (whence == AVSEEK_SIZE) return (int64_t)r->size;
    int64_t target = 0;
    switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET: target = offset; break;
        case SEEK_CUR: target = (int64_t)r->pos + offset; break;
        case SEEK_END: target = (int64_t)r->size + offset; break;
        default: return AVERROR(EINVAL);
    }
    if (target < 0 || target > (int64_t)r->size) return AVERROR(EINVAL);
    r->pos = (size_t)target;
    return target;
}

static void bink_free_avio(BinkFFmpegState* st) {
    if (st && st->avio_ctx) {
        av_freep(&st->avio_ctx->buffer);
        avio_context_free(&st->avio_ctx);
    }
    if (st && st->mem_reader.owned_buf) {
        free(st->mem_reader.owned_buf);
        st->mem_reader.owned_buf = NULL;
        st->mem_reader.data = NULL;
        st->mem_reader.size = 0;
    }
}

static BinkAudioOutputFn g_audio_cb = NULL;
static void*             g_audio_user = NULL;

void BinkSetAudioOutputCallback(BinkAudioOutputFn cb, void* user) {
    g_audio_cb   = cb;
    g_audio_user = user;
}

static void init_bink_audio(BinkFFmpegState* st) {
    st->audio_stream_idx = av_find_best_stream(st->fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    st->volume = 1.0f;
    if (st->audio_stream_idx < 0) return;

    AVStream* as = st->fmt_ctx->streams[st->audio_stream_idx];
    const AVCodec* acodec = avcodec_find_decoder(as->codecpar->codec_id);
    if (!acodec) { st->audio_stream_idx = -1; return; }

    st->audio_ctx = avcodec_alloc_context3(acodec);
    avcodec_parameters_to_context(st->audio_ctx, as->codecpar);
    if (avcodec_open2(st->audio_ctx, acodec, NULL) < 0) {
        avcodec_free_context(&st->audio_ctx);
        st->audio_stream_idx = -1;
        return;
    }

    AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
    if (swr_alloc_set_opts2(&st->swr_ctx,
                            &out_layout, AV_SAMPLE_FMT_FLTP, 48000,
                            &st->audio_ctx->ch_layout, st->audio_ctx->sample_fmt,
                            st->audio_ctx->sample_rate, 0, NULL) < 0 ||
        swr_init(st->swr_ctx) < 0) {
        if (st->swr_ctx) swr_free(&st->swr_ctx);
        avcodec_free_context(&st->audio_ctx);
        st->audio_stream_idx = -1;
        return;
    }

    st->audio_frame = av_frame_alloc();
    st->pcm_cap = 8192;
    st->pcm_l = (float*)calloc(st->pcm_cap, sizeof(float));
    st->pcm_r = (float*)calloc(st->pcm_cap, sizeof(float));
}

static void decode_audio_packet(BinkFFmpegState* st) {
    if (!st->audio_ctx || !st->swr_ctx || !g_audio_cb) return;
    if (avcodec_send_packet(st->audio_ctx, st->pkt) != 0) return;

    while (avcodec_receive_frame(st->audio_ctx, st->audio_frame) == 0) {
        int out_samples = swr_get_out_samples(st->swr_ctx, st->audio_frame->nb_samples);
        if (out_samples <= 0) continue;
        if ((uint32_t)out_samples > st->pcm_cap) {
            st->pcm_cap = (uint32_t)out_samples * 2;
            st->pcm_l = (float*)realloc(st->pcm_l, st->pcm_cap * sizeof(float));
            st->pcm_r = (float*)realloc(st->pcm_r, st->pcm_cap * sizeof(float));
        }
        uint8_t* out_planes[2] = { (uint8_t*)st->pcm_l, (uint8_t*)st->pcm_r };
        int converted = swr_convert(st->swr_ctx, out_planes, out_samples,
                                    (const uint8_t**)st->audio_frame->extended_data,
                                    st->audio_frame->nb_samples);
        if (converted > 0) {
            if (st->volume < 0.999f) {
                for (int i = 0; i < converted; i++) {
                    st->pcm_l[i] *= st->volume;
                    st->pcm_r[i] *= st->volume;
                }
            }
            const float* planes[2] = { st->pcm_l, st->pcm_r };
            g_audio_cb(planes, (uint32_t)converted, g_audio_user);
        }
    }
}

BINK* BinkOpen(const char* name, uint32_t flags) {
    if (!name) return NULL;

    BINK* b = (BINK*)calloc(1, sizeof(BINK));
    BinkFFmpegState* st = (BinkFFmpegState*)calloc(1, sizeof(BinkFFmpegState));
    if (!b || !st) { free(b); free(st); return NULL; }
    b->_internal = st;
    st->audio_stream_idx = -1;

    uint32_t header_frames = 0;
    if (flags & BINKFROMMEMORY) {
        const uint8_t* raw = (const uint8_t*)name;
        int is_bik1 = (raw[0] == 'B' && raw[1] == 'I' && raw[2] == 'K');
        int is_bik2 = (raw[0] == 'K' && raw[1] == 'B' && raw[2] == '2');
        if (!is_bik1 && !is_bik2) {
            free(st); free(b); return NULL;
        }
        uint32_t body_size = (uint32_t)raw[4]
                           | ((uint32_t)raw[5] << 8)
                           | ((uint32_t)raw[6] << 16)
                           | ((uint32_t)raw[7] << 24);
        if (body_size < 32u || body_size > (512u * 1024u * 1024u)) {
            free(st); free(b); return NULL;
        }
        header_frames = (uint32_t)raw[8]
                      | ((uint32_t)raw[9] << 8)
                      | ((uint32_t)raw[10] << 16)
                      | ((uint32_t)raw[11] << 24);
        size_t total_size = (size_t)body_size + 8u;
        /* Copy guest buffer into heap memory owned by BinkFFmpegState so FFmpeg
         * never reads stale/freed guest memory if the caller recycles the buffer. */
        uint8_t* copy = (uint8_t*)malloc(total_size);
        if (!copy) { free(st); free(b); return NULL; }
        memcpy(copy, raw, total_size);
        st->mem_reader.owned_buf = copy;
        st->mem_reader.data = copy;
        st->mem_reader.size = total_size;
        st->mem_reader.pos  = 0;

        enum { kAvioBufSize = 32768 };
        uint8_t* avio_buf = (uint8_t*)av_malloc(kAvioBufSize);
        if (!avio_buf) { bink_free_avio(st); free(st); free(b); return NULL; }
        st->avio_ctx = avio_alloc_context(avio_buf, kAvioBufSize, 0,
                                          &st->mem_reader, bink_mem_read, NULL, bink_mem_seek);
        if (!st->avio_ctx) {
            av_free(avio_buf); bink_free_avio(st); free(st); free(b); return NULL;
        }
        st->fmt_ctx = avformat_alloc_context();
        if (!st->fmt_ctx) {
            bink_free_avio(st); free(st); free(b); return NULL;
        }
        st->fmt_ctx->pb = st->avio_ctx;
        st->fmt_ctx->flags |= AVFMT_FLAG_CUSTOM_IO;
        if (avformat_open_input(&st->fmt_ctx, NULL, NULL, NULL) < 0) {
            bink_free_avio(st); free(st); free(b); return NULL;
        }
    } else {
        if (avformat_open_input(&st->fmt_ctx, name, NULL, NULL) < 0) {
            free(st); free(b); return NULL;
        }
    }
    if (avformat_find_stream_info(st->fmt_ctx, NULL) < 0) {
        avformat_close_input(&st->fmt_ctx); bink_free_avio(st); free(st); free(b); return NULL;
    }

    st->video_stream_idx = av_find_best_stream(st->fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (st->video_stream_idx < 0) {
        avformat_close_input(&st->fmt_ctx); bink_free_avio(st); free(st); free(b); return NULL;
    }

    AVStream* vs = st->fmt_ctx->streams[st->video_stream_idx];
    const AVCodec* codec = avcodec_find_decoder(vs->codecpar->codec_id);
    st->codec_ctx = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(st->codec_ctx, vs->codecpar);
    if (avcodec_open2(st->codec_ctx, codec, NULL) < 0) {
        avcodec_free_context(&st->codec_ctx);
        avformat_close_input(&st->fmt_ctx);
        bink_free_avio(st);
        free(st); free(b); return NULL;
    }

    b->Width    = (uint32_t)st->codec_ctx->width;
    b->Height   = (uint32_t)st->codec_ctx->height;
    if (vs->nb_frames > 0) {
        b->Frames = (uint32_t)vs->nb_frames;
    } else if (header_frames > 0) {
        b->Frames = header_frames;
    } else if (vs->duration > 0 && vs->duration != AV_NOPTS_VALUE) {
        b->Frames = (uint32_t)vs->duration;
    } else {
        b->Frames = 1;
    }
    b->FrameNum = 1;

    st->fps_num = (vs->avg_frame_rate.num > 0) ? (uint32_t)vs->avg_frame_rate.num : 30;
    st->fps_den = (vs->avg_frame_rate.den > 0) ? (uint32_t)vs->avg_frame_rate.den : 1;
    st->frame   = av_frame_alloc();
    st->pkt     = av_packet_alloc();

    init_bink_audio(st);
    return b;
}

void BinkClose(BINK* b) {
    if (!b) return;
    BinkFFmpegState* st = (BinkFFmpegState*)b->_internal;
    if (st) {
        if (st->swr_ctx)     swr_free(&st->swr_ctx);
        if (st->audio_frame) av_frame_free(&st->audio_frame);
        if (st->audio_ctx)   avcodec_free_context(&st->audio_ctx);
        free(st->pcm_l);
        free(st->pcm_r);
        if (st->sws_ctx)     sws_freeContext(st->sws_ctx);
        if (st->frame)       av_frame_free(&st->frame);
        if (st->pkt)         av_packet_free(&st->pkt);
        if (st->codec_ctx)   avcodec_free_context(&st->codec_ctx);
        if (st->fmt_ctx)     avformat_close_input(&st->fmt_ctx);
        bink_free_avio(st);
        free(st);
    }
    free(b);
}

static uint64_t bink_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t bink_frame_period_ns(const BinkFFmpegState* st) {
    uint32_t num = (st && st->fps_num > 0u) ? st->fps_num : 30u;
    uint32_t den = (st && st->fps_den > 0u) ? st->fps_den : 1u;
    return (uint64_t)(((double)den * 1000000000.0) / (double)num);
}

int32_t BinkWait(BINK* b) {
    if (!b || !b->_internal) return 0;
    BinkFFmpegState* st = (BinkFFmpegState*)b->_internal;
    if (st->paused) return 1;
    if (st->eof || st->last_frame_ns == 0ull) return 0;
    uint64_t now = bink_now_ns();
    uint64_t period = bink_frame_period_ns(st);
    return (now - st->last_frame_ns < period) ? 1 : 0;
}
int32_t BinkShouldSkip(BINK* b) { (void)b; return 0; }

int32_t BinkDoFrame(BINK* b) {
    if (!b || !b->_internal) return 0;
    BinkFFmpegState* st = (BinkFFmpegState*)b->_internal;
    if (st->eof || st->paused) return 0;

    while (av_read_frame(st->fmt_ctx, st->pkt) >= 0) {
        if (st->pkt->stream_index == st->audio_stream_idx) {
            decode_audio_packet(st);
        } else if (st->pkt->stream_index == st->video_stream_idx) {
            if (avcodec_send_packet(st->codec_ctx, st->pkt) == 0 &&
                avcodec_receive_frame(st->codec_ctx, st->frame) == 0) {
                av_packet_unref(st->pkt);
                return 1; /* frame decoded */
            }
        }
        av_packet_unref(st->pkt);
    }
    /* Drain any buffered frame on EOF so fade-outs reach their final black frame. */
    avcodec_send_packet(st->codec_ctx, NULL);
    if (avcodec_receive_frame(st->codec_ctx, st->frame) == 0) {
        return 1;
    }
    st->eof = 1;
    return 0;
}

int32_t BinkGetDecodedPlanes(BINK* b, const uint8_t* out_data[3], int32_t out_linesize[3]) {
    if (!b || !b->_internal || !out_data || !out_linesize) return 0;
    BinkFFmpegState* st = (BinkFFmpegState*)b->_internal;
    if (!st->frame || !st->frame->data[0]) return 0;
    out_data[0]     = st->frame->data[0];
    out_data[1]     = st->frame->data[1];
    out_data[2]     = st->frame->data[2];
    out_linesize[0] = st->frame->linesize[0];
    out_linesize[1] = st->frame->linesize[1];
    out_linesize[2] = st->frame->linesize[2];
    return 1;
}

void BinkNextFrame(BINK* b) {
    if (!b) return;
    b->FrameNum++;
    BinkFFmpegState* st = (BinkFFmpegState*)b->_internal;
    if (st) {
        uint64_t now = bink_now_ns();
        uint64_t period = bink_frame_period_ns(st);
        if (st->last_frame_ns == 0ull || (now > st->last_frame_ns + period * 2ull)) {
            st->last_frame_ns = now;
        } else {
            st->last_frame_ns += period;
        }
        if (st->registered_fb && st->registered_fb->TotalFrames > 0) {
            st->registered_fb->FrameNum =
                (st->registered_fb->FrameNum + 1u) % (uint32_t)st->registered_fb->TotalFrames;
        }
    }
}

void BinkGetFrameBuffersInfo(BINK* b, BINKFRAMEBUFFERS* fbset) {
    if (!b || !fbset) return;
    memset(fbset, 0, sizeof(*fbset));
    fbset->TotalFrames      = 2;
    fbset->YABufferWidth    = b->Width;
    fbset->YABufferHeight   = b->Height;
    fbset->cRcBBufferWidth  = (b->Width + 1) / 2;
    fbset->cRcBBufferHeight = (b->Height + 1) / 2;
    fbset->FrameNum         = 0;
    for (int i = 0; i < 2; i++) {
        fbset->Frames[i].YPlane.Allocate  = 1;
        fbset->Frames[i].cRPlane.Allocate = 1;
        fbset->Frames[i].cBPlane.Allocate = 1;
        fbset->Frames[i].APlane.Allocate  = 0;
    }
}

void BinkRegisterFrameBuffers(BINK* b, BINKFRAMEBUFFERS* fbset) {
    if (!b || !b->_internal) return;
    ((BinkFFmpegState*)b->_internal)->registered_fb = fbset;
}

BINKFRAMEBUFFERS* BinkGetRegisteredFrameBuffers(BINK* b) {
    if (!b || !b->_internal) return NULL;
    return ((BinkFFmpegState*)b->_internal)->registered_fb;
}

int32_t BinkGetRects(BINK* b, uint32_t flags) {
    (void)flags;
    if (!b || !b->_internal) return 0;
    return ((BinkFFmpegState*)b->_internal)->eof ? 0 : 1;
}

void BinkGoto(BINK* b, uint32_t frame, int32_t flags) {
    (void)flags;
    if (!b || !b->_internal) return;
    BinkFFmpegState* st = (BinkFFmpegState*)b->_internal;
    b->FrameNum = frame;
    st->eof = 0;
    st->last_frame_ns = 0ull;
    if (frame <= 1) {
        av_seek_frame(st->fmt_ctx, st->video_stream_idx, 0, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(st->codec_ctx);
        if (st->audio_ctx) avcodec_flush_buffers(st->audio_ctx);
    }
}

uint32_t BinkGetKeyFrame(BINK* b, uint32_t frame, int32_t flags) {
    (void)b; (void)flags;
    return frame;
}

void BinkGetRealtime(BINK* b, BINKREALTIME* run, uint32_t frames) {
    (void)frames;
    if (!run) return;
    memset(run, 0, sizeof(*run));
    if (b && b->_internal) {
        BinkFFmpegState* st = (BinkFFmpegState*)b->_internal;
        run->FrameNum     = b->FrameNum;
        run->Frames       = b->Frames;
        run->FrameRate    = st->fps_num;
        run->FrameRateDiv = st->fps_den;
    }
}

void BinkSetFileOffset(uint64_t offset) { (void)offset; }
void BinkSetIOSize(uint32_t size)       { (void)size; }
void BinkSetMemory(void* (*alloc)(uint32_t), void (*freeF)(void*)) {
    (void)alloc; (void)freeF;
}

int32_t BinkPause(BINK* b, int32_t pause) {
    if (!b || !b->_internal) return 0;
    BinkFFmpegState* st = (BinkFFmpegState*)b->_internal;
    st->paused = pause;
    if (!pause) st->last_frame_ns = 0ull;
    return pause;
}

void BinkSkipToEnd(BINK* b) {
    if (!b || !b->_internal) return;
    BinkFFmpegState* st = (BinkFFmpegState*)b->_internal;
    st->eof = 1;
    st->paused = 0;
    st->last_frame_ns = 0ull;
    b->FrameNum = b->Frames;
    if (st->codec_ctx) avcodec_flush_buffers(st->codec_ctx);
    if (st->audio_ctx) avcodec_flush_buffers(st->audio_ctx);
}

void BinkSetSoundTrack(uint32_t total_tracks, uint32_t* tracks) {
    (void)total_tracks; (void)tracks;
}

void BinkSetVolume(BINK* b, uint32_t trackid, int32_t volume) {
    (void)trackid;
    if (!b || !b->_internal) return;
    /* Bink volume is 0..32768 (0x8000 = 1.0) */
    float v = (float)volume / 32768.0f;
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;
    ((BinkFFmpegState*)b->_internal)->volume = v;
}

void BinkSetSpeakerVolumes(BINK* b, uint32_t trackid, uint32_t* speaker_indexes,
                           int32_t* volumes, uint32_t total) {
    (void)b; (void)trackid; (void)speaker_indexes; (void)volumes; (void)total;
}
