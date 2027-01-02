/**
 * cgl_compat.h — CGL-to-SDL2 compatibility shims for Aspyr ASL layer (Phase 3)
 *
 * Maps the 14 CGL imports used by BioShock3 (kCGLCPSwapInterval = 0xde,
 * kCGLCPSurfaceBackingSize = 0x130, kCGLCESurfaceBackingSize = 0x131,
 * kCGLCEMPEngine = 0x139) onto gl_context_sdl2.
 */
#pragma once
#include <stdint.h>
#include "../platform/gl_context_sdl2.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void*    CGLContextObj;
typedef void*    CGLPixelFormatObj;
typedef int32_t  CGLError;
typedef uint32_t CGLContextParameter;
typedef uint32_t CGLContextEnable;

#define kCGLNoError                0
#define kCGLCPSwapInterval         222  /* 0xde  */
#define kCGLCPSurfaceBackingSize   304  /* 0x130 */
#define kCGLCESurfaceBackingSize   305  /* 0x131 */
#define kCGLCEMPEngine             313  /* 0x139 */

static inline CGLContextObj CGLGetCurrentContext(void) {
    return (CGLContextObj)bs_gl_get_context();
}

static inline CGLError CGLSetCurrentContext(CGLContextObj ctx) {
    return bs_gl_make_current((SDL_GLContext)ctx) == 0 ? kCGLNoError : -1;
}

static inline CGLError CGLSetParameter(CGLContextObj ctx, CGLContextParameter pname,
                                       const int32_t* params) {
    (void)ctx;
    if (!params) return -1;
    if (pname == kCGLCPSwapInterval) {
        bs_gl_set_swap_interval(*params);
    }
    return kCGLNoError;
}

static inline CGLError CGLEnable(CGLContextObj ctx, CGLContextEnable pname) {
    (void)ctx;
    if (pname == kCGLCEMPEngine) {
        bs_gl_set_mt_engine(true);
    }
    return kCGLNoError;
}

static inline CGLError CGLDisable(CGLContextObj ctx, CGLContextEnable pname) {
    (void)ctx;
    if (pname == kCGLCEMPEngine) {
        bs_gl_set_mt_engine(false);
    }
    return kCGLNoError;
}

#ifdef __cplusplus
}
#endif
