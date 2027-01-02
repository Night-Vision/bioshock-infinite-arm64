/**
 * gl_context_sdl2.h — SDL2 OpenGL context & drawable layer (Phase 3)
 *
 * Replaces Aspyr's Carbon/Cocoa OpenGL layer:
 *   - FUN_000a09c6: WrappedNSView + HICocoaViewCreate + [NSOpenGLContext setView:]
 *   - FUN_000a0da1: [NSOpenGLContext flushBuffer] (called from Present FUN_000e2066)
 *   - FUN_000e2000: kCGLCPSwapInterval (0xde)
 *   - FUN_000e2526 / FUN_00060c08: kCGLCPSurfaceBackingSize (0x130/0x131)
 *   - FUN_0000ec6c: kCGLCEMPEngine (0x139)
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SDL_Window SDL_Window;
typedef void* SDL_GLContext;

typedef struct BioShockGLConfig {
    const char* title;
    int32_t     width;
    int32_t     height;
    bool        fullscreen;
    bool        core_profile; /* true = OpenGL 4.1 Core (Apple Silicon native), false = Compat */
    int32_t     vsync;        /* 0 = off, 1 = on */
} BioShockGLConfig;

/* Create SDL_Window + SDL_GLContext and register with bs_set_main_window */
int  bs_gl_init(const BioShockGLConfig* config);
void bs_gl_shutdown(void);

/* Context management */
SDL_GLContext bs_gl_get_context(void);
int           bs_gl_make_current(SDL_GLContext ctx);

/* Present / VSync / 60 FPS frame pacing (replaces FUN_000a0da1 & FUN_000e2000) */
void bs_gl_swap_buffers(void);
int  bs_gl_set_swap_interval(int interval);
void bs_gl_set_target_fps(int fps);
int  bs_gl_get_target_fps(void);

/* Drawable / backing size (replaces kCGLCPSurfaceBackingSize in FUN_000e2526 / FUN_00060c08) */
void bs_gl_get_drawable_size(int* out_width, int* out_height);
void bs_gl_resize_window(int width, int height, bool fullscreen);

/* FPS mouse capture: relative mouse mode, cursor visibility, and cursor warp.
 * All three SDL calls are main-thread-only on macOS, so callers queue a request
 * and the event pump applies it. */
void bs_gl_set_relative_mouse(bool enabled);
void bs_gl_set_cursor_visible(bool visible);
void bs_gl_warp_mouse(int x, int y);

/* Multi-threaded GL engine toggle (replaces FUN_0000ec6c / kCGLCEMPEngine) */
bool bs_gl_set_mt_engine(bool enable);

#ifdef __cplusplus
}
#endif
