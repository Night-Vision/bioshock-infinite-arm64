/**
 * augraph_stub.h — Skeleton replacement for Carbon AUGraph API (ARM64 port)
 *
 * AUGraph was deprecated in macOS 12 and removed in macOS 14.
 * This header provides type definitions and stub functions that:
 *   1. No-op at startup (allow the game to boot without audio)
 *   2. TODO: Redirect to AVAudioEngine for full audio support
 *
 * AUGraph call sites identified in BioShock3 binary (from imports_undefined.txt):
 *   AUGraphAddNode, AUGraphConnectNodeInput, AUGraphInitialize,
 *   AUGraphStart, AUGraphStop, AUGraphClose, AUGraphOpen,
 *   AUGraphNewNode, AUGraphUpdate, AUGraphUninitialize,
 *   AUGraphCountNodeInteractions, AUGraphGetNodeInteractions,
 *   AUGraphNodeInfo, AUGraphGetNode, AUGraphClearConnections,
 *   NewAUGraph, DisposeAUGraph
 *
 * Replace with Wwise ARM64 SDK for full audio — these stubs just prevent crashes.
 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void*    AUGraph;
typedef uint32_t AUNode;
#ifndef __MACTYPES__
typedef int32_t  OSStatus;
#endif
typedef void*    AudioUnit;

typedef struct {
    uint32_t componentType;
    uint32_t componentSubType;
    uint32_t componentManufacturer;
    uint32_t componentFlags;
    uint32_t componentFlagsMask;
} AudioComponentDescription;

/* ---- Graph lifecycle ---- */
static inline OSStatus NewAUGraph(AUGraph* outGraph) {
    if (outGraph) *outGraph = NULL; return 0;
}
static inline OSStatus DisposeAUGraph(AUGraph inGraph) { (void)inGraph; return 0; }
static inline OSStatus AUGraphOpen(AUGraph inGraph)    { (void)inGraph; return 0; }
static inline OSStatus AUGraphClose(AUGraph inGraph)   { (void)inGraph; return 0; }

/* ---- Graph construction ---- */
static inline OSStatus AUGraphAddNode(AUGraph g, const AudioComponentDescription* d, AUNode* n) {
    (void)g; (void)d; if (n) *n = 0; return 0;
}
static inline OSStatus AUGraphNewNode(AUGraph g, const AudioComponentDescription* d,
                                      uint32_t size, const void* cls, AUNode* n) {
    (void)g; (void)d; (void)size; (void)cls; if (n) *n = 0; return 0;
}
static inline OSStatus AUGraphConnectNodeInput(AUGraph g, AUNode src, uint32_t sout,
                                               AUNode dst, uint32_t din) {
    (void)g; (void)src; (void)sout; (void)dst; (void)din; return 0;
}
static inline OSStatus AUGraphClearConnections(AUGraph g) { (void)g; return 0; }

/* ---- Graph control ---- */
static inline OSStatus AUGraphInitialize(AUGraph g)   { (void)g; return 0; }
static inline OSStatus AUGraphUninitialize(AUGraph g) { (void)g; return 0; }
static inline OSStatus AUGraphStart(AUGraph g)        { (void)g; return 0; }
static inline OSStatus AUGraphStop(AUGraph g)         { (void)g; return 0; }
static inline OSStatus AUGraphUpdate(AUGraph g, uint8_t* outIsUpdated) {
    (void)g; if (outIsUpdated) *outIsUpdated = 1; return 0;
}

/* ---- Graph inspection ---- */
static inline OSStatus AUGraphNodeInfo(AUGraph g, AUNode n,
                                       AudioComponentDescription* d, AudioUnit* u) {
    (void)g; (void)n; (void)d; if (u) *u = NULL; return 0;
}
static inline OSStatus AUGraphGetNode(AUGraph g, uint32_t idx, AUNode* n) {
    (void)g; (void)idx; if (n) *n = 0; return 0;
}
static inline OSStatus AUGraphCountNodeInteractions(AUGraph g, AUNode n, uint32_t* cnt) {
    (void)g; (void)n; if (cnt) *cnt = 0; return 0;
}
static inline OSStatus AUGraphGetNodeInteractions(AUGraph g, AUNode n,
                                                   uint32_t* cnt, void* interactions) {
    (void)g; (void)n; (void)interactions; if (cnt) *cnt = 0; return 0;
}

#ifdef __cplusplus
}
#endif
