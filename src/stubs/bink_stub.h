/**
 * bink_stub.h — Exact 19 Bink Video SDK symbols imported by BioShock3
 *
 * Replaces libBinkMacx86.dylib (i386-only, no ARM64 build).
 * On ARM64, Bink calls are backed by FFmpeg (libavformat/libavcodec/libswscale).
 *
 * Verified against analysis/imports_undefined.txt and Ghidra decompilation of:
 *   FUN_008df0c1, FUN_008e28fa, FUN_008e22aa, FUN_008e2634, FUN_00ae5a84,
 *   FUN_008e3cf0, FUN_008e3396, FUN_00ae50e4, FUN_00ae5394, FUN_00ae45d2
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * BINK struct prefix — BioShock3 reads fields directly at fixed offsets:
 *   +0x00: Width
 *   +0x04: Height
 *   +0x08: Frames   (total frame count; read in FUN_008e28fa & FUN_00ae5a84)
 *   +0x0C: FrameNum (current frame index; read in FUN_008e28fa, FUN_008e3396, FUN_00ae5394)
 */
typedef struct BINK {
    uint32_t Width;
    uint32_t Height;
    uint32_t Frames;
    uint32_t FrameNum;
    /* Internal FFmpeg state follows */
    void*    _internal;
} BINK;

/*
 * BINKFRAMEBUFFERS — exact 0x78-byte i386 Bink SDK struct at FBinkTextureSet + 0x74
 * (followed immediately by the Y RHI texture pointer at FBinkTextureSet + 0xEC).
 * Passed to BinkGetFrameBuffersInfo / BinkRegisterFrameBuffers.
 */
typedef struct BINKFRAMEPLANE {
    int32_t  Allocate;    /* +0x00 */
    uint32_t Buffer;      /* +0x04: 32-bit guest VMA */
    uint32_t BufferPitch; /* +0x08 */
} BINKFRAMEPLANE;         /* 0x0C bytes */

typedef struct BINKFRAMEPLANESET {
    BINKFRAMEPLANE YPlane;   /* +0x00 */
    BINKFRAMEPLANE cRPlane;  /* +0x0C */
    BINKFRAMEPLANE cBPlane;  /* +0x18 */
    BINKFRAMEPLANE APlane;   /* +0x24 */
} BINKFRAMEPLANESET;         /* 0x30 bytes */

typedef struct BINKFRAMEBUFFERS {
    int32_t           TotalFrames;      /* +0x00 */
    uint32_t          YABufferWidth;    /* +0x04 */
    uint32_t          YABufferHeight;   /* +0x08 */
    uint32_t          cRcBBufferWidth;  /* +0x0C */
    uint32_t          cRcBBufferHeight; /* +0x10 */
    uint32_t          FrameNum;         /* +0x14 */
    BINKFRAMEPLANESET Frames[2];        /* +0x18..+0x77 */
} BINKFRAMEBUFFERS;                     /* 0x78 bytes */

#ifndef __cplusplus
_Static_assert(sizeof(BINKFRAMEBUFFERS) == 0x78, "BINKFRAMEBUFFERS must match i386 0x78-byte layout");
#else
static_assert(sizeof(BINKFRAMEBUFFERS) == 0x78, "BINKFRAMEBUFFERS must match i386 0x78-byte layout");
#endif

typedef struct BINKREALTIME {
    uint32_t FrameNum;
    uint32_t FrameRate;
    uint32_t FrameRateDiv;
    uint32_t Frames;
    uint32_t FramesTime;
    uint32_t FramesReadTime;
    uint32_t FramesDecompTime;
    uint32_t FramesBlitTime;
    uint32_t ReadBufferSize;
    uint32_t ReadBufferUsed;
    uint32_t FramesDataRate;
} BINKREALTIME;

/* ---- BinkOpen flags ---- */
#define BINKFROMMEMORY 0x04000000u

/* ---- Core open/close ---- */
BINK*   BinkOpen(const char* name, uint32_t flags);
void    BinkClose(BINK* bink);

/* ---- Decode cycle ---- */
int32_t BinkWait(BINK* bink);
int32_t BinkDoFrame(BINK* bink);
void    BinkNextFrame(BINK* bink);
int32_t BinkShouldSkip(BINK* bink);

/* ---- Framebuffer registration API (used by FBinkTextureSet) ---- */
void    BinkGetFrameBuffersInfo(BINK* bink, BINKFRAMEBUFFERS* fbset);
void    BinkRegisterFrameBuffers(BINK* bink, BINKFRAMEBUFFERS* fbset);
int32_t BinkGetRects(BINK* bink, uint32_t flags);

/* Helper for ARM64 OpenGL YUV420P texture upload (Y, U, V planes + strides) */
int32_t BinkGetDecodedPlanes(BINK* bink, const uint8_t* out_data[3], int32_t out_linesize[3]);
BINKFRAMEBUFFERS* BinkGetRegisteredFrameBuffers(BINK* bink);

/* ---- Seek / timing ---- */
void     BinkGoto(BINK* bink, uint32_t frame, int32_t flags);
uint32_t BinkGetKeyFrame(BINK* bink, uint32_t frame, int32_t flags);
void     BinkGetRealtime(BINK* bink, BINKREALTIME* run, uint32_t frames);

/* ---- IO / memory / control ---- */
void    BinkSetFileOffset(uint64_t offset);
void    BinkSetIOSize(uint32_t size);
void    BinkSetMemory(void* (*alloc)(uint32_t), void (*free)(void*));
int32_t BinkPause(BINK* bink, int32_t pause);
/* ARM64 helper: jump movie immediately to EOF (used for interactive intro skip). */
void    BinkSkipToEnd(BINK* bink);

/* ---- Audio ---- */
void    BinkSetSoundTrack(uint32_t total_tracks, uint32_t* tracks);
void    BinkSetVolume(BINK* bink, uint32_t trackid, int32_t volume);
void    BinkSetSpeakerVolumes(BINK* bink, uint32_t trackid, uint32_t* speaker_indexes,
                              int32_t* volumes, uint32_t total);

/* ARM64 helper: register 48kHz stereo planar float32 sink callback */
typedef void (*BinkAudioOutputFn)(const float* const* planes, uint32_t frame_count, void* user);
void    BinkSetAudioOutputCallback(BinkAudioOutputFn cb, void* user);

#ifdef __cplusplus
}
#endif
