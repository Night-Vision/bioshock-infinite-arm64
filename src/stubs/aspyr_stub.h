/**
 * aspyr_stub.h — Stub Aspyr-specific framework symbols for ARM64 port
 *
 * AspyrGameGuide.framework is not available for ARM64.
 * _ShowAspyrGameGuide is called conditionally from FUN_00004ab5 (main bootstrap)
 * when a command-line flag is detected. Safe to no-op.
 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void ShowAspyrGameGuide(uint32_t guide_id) {
    (void)guide_id;
    /* Aspyr Game Guide framework not available on ARM64 — silently ignore */
}

#ifdef __cplusplus
}
#endif
