/**
 * quicktime_stub.h — Stub removed QuickTime/Carbon APIs for ARM64 port
 *
 * QuickTime was removed in macOS 10.15. These symbols are called from:
 *   - FUN_00004ab5 (main bootstrap): _AEInstallEventHandler, _RunApplicationEventLoop
 *   - CQuickTimePlayer class: _EnterMovies, _MoviesTask, _QTNewDataReferenceFromFSRef
 *
 * Replacement strategy:
 *   - _EnterMovies / _MoviesTask → no-ops (CQuickTimePlayer should use AVPlayer instead)
 *   - _QTNewDataReferenceFromFSRef → stub returning error
 *   - Carbon event loop → see event_loop_stub.h (replace with SDL2 or NSRunLoop)
 *
 * Include BEFORE any Carbon/QuickTime headers.
 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- QuickTime movie init (no-ops) ---- */
static inline int32_t EnterMovies(void)  { return 0; }
static inline void    ExitMovies(void)   { }
static inline void    MoviesTask(void* movie, int32_t maxms) { (void)movie; (void)maxms; }

/* ---- QuickTime data reference (always fails — use AVAsset instead) ---- */
typedef void*   DataReferenceRecord;
typedef int16_t OSErr;

static inline OSErr QTNewDataReferenceFromFSRef(
    const void* fsref, uint32_t flags,
    DataReferenceRecord* ref, uint32_t* reftype)
{
    (void)fsref; (void)flags;
    if (ref)     *ref     = NULL;
    if (reftype) *reftype = 0;
    return -1; /* paramErr — signals CQuickTimePlayer to fall back */
}

/* ---- Mouse position (replace _GetGlobalMouse) ---- */
typedef struct { int16_t v, h; } MacPoint;
static inline void GetGlobalMouse(MacPoint* pt) {
    if (pt) { pt->v = 0; pt->h = 0; }
    /* Use NSEvent.mouseLocation in real replacement */
}

#ifdef __cplusplus
}
#endif
