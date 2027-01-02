/**
 * gl_context_sdl2.c — SDL2 OpenGL context, swapchain, and 60 FPS frame pacer (Phase 3)
 */
#include "gl_context_sdl2.h"
#include "event_loop_sdl2.h"
#include <SDL.h>
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <SDL_syswm.h>
#include <dlfcn.h>
#endif
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static SDL_Window*   g_window = NULL;
static SDL_GLContext g_gl_ctx = NULL;
static bool          g_mt_engine = false;
static int           g_target_fps = 60;
static int           g_want_vsync = 0;
static uint64_t      g_last_swap_ns = 0ull;

static uint64_t gl_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#ifdef __APPLE__
/* Disable macOS WindowServer drop-shadow compositing on borderless fullscreen windows.
 * Resolved via dlsym so port_platform needs no extra -lobjc link flag. */
static void bs_gl_apply_macos_window_shadow(SDL_Window* win, bool fullscreen) {
    if (!win) return;
    SDL_SysWMinfo wm;
    SDL_VERSION(&wm.version);
    if (!SDL_GetWindowWMInfo(win, &wm)) return;
    if (wm.subsystem != SDL_SYSWM_COCOA || !wm.info.cocoa.window) return;
    typedef void* (*SelRegFn)(const char*);
    typedef void  (*SetHasShadowFn)(void*, void*, bool);
    SelRegFn sel_reg = (SelRegFn)dlsym(RTLD_DEFAULT, "sel_registerName");
    SetHasShadowFn msg_send = (SetHasShadowFn)dlsym(RTLD_DEFAULT, "objc_msgSend");
    if (!sel_reg || !msg_send) return;
    void* sel = sel_reg("setHasShadow:");
    if (!sel) return;
    msg_send(wm.info.cocoa.window, sel, !fullscreen);
}
#endif

int bs_gl_init(const BioShockGLConfig* config) {
    BioShockGLConfig cfg = {
        .title        = "BioShock Infinite (ARM64)",
        .width        = 1280,
        .height       = 720,
        .fullscreen   = false,
        .core_profile = true,
        .vsync        = 0
    };
    if (config) {
        if (config->title)  cfg.title  = config->title;
        if (config->width  > 0) cfg.width  = config->width;
        if (config->height > 0) cfg.height = config->height;
        cfg.fullscreen   = config->fullscreen;
        cfg.core_profile = config->core_profile;
        cfg.vsync        = config->vsync;
    }
    /* Default simulation target FPS is 60 (overridable via BS_TARGET_FPS; 0 = uncapped).
     * Default VSync is off unless BS_VSYNC=1 so double-buffered VSync cannot quantize
     * a 50-59 FPS frame down to 30 FPS on 60 Hz panels. */
    {
        const char* fps_env = getenv("BS_TARGET_FPS");
        if (fps_env && fps_env[0]) {
            int v = atoi(fps_env);
            g_target_fps = (v >= 0 && v <= 240) ? v : 60;
        } else {
            g_target_fps = 60;
        }
        const char* vs_env = getenv("BS_VSYNC");
        if (vs_env && vs_env[0] == '1') {
            cfg.vsync = 1;
        } else if (vs_env && vs_env[0] == '0') {
            cfg.vsync = 0;
        } else {
            cfg.vsync = 0;
        }
    }
    g_want_vsync = cfg.vsync ? 1 : 0;
    g_last_swap_ns = 0ull;

    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);

    if (cfg.core_profile) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    } else {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
    }

    uint32_t flags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE;
    if (cfg.fullscreen) {
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    }

#ifdef __APPLE__
    CFPreferencesSetAppValue(CFSTR("ApplePressAndHoldEnabled"),
                             kCFBooleanFalse,
                             kCFPreferencesCurrentApplication);
#endif
    g_window = SDL_CreateWindow(cfg.title,
                                SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                cfg.width, cfg.height, flags);
    if (!g_window) {
        SDL_LogError(SDL_LOG_CATEGORY_VIDEO, "SDL_CreateWindow failed: %s", SDL_GetError());
        return -1;
    }
#ifdef __APPLE__
    bs_gl_apply_macos_window_shadow(g_window, cfg.fullscreen);
#endif

    g_gl_ctx = SDL_GL_CreateContext(g_window);
    if (!g_gl_ctx) {
        SDL_LogError(SDL_LOG_CATEGORY_VIDEO, "SDL_GL_CreateContext failed: %s", SDL_GetError());
        SDL_DestroyWindow(g_window);
        g_window = NULL;
        return -1;
    }

    bs_set_main_window(g_window);
    SDL_GL_MakeCurrent(g_window, g_gl_ctx);
    SDL_GL_SetSwapInterval(g_want_vsync);
    /* Disable SDL2 text-input mode (which activates Cocoa NSTextInputClient) so holding
     * WASD keys during gameplay never triggers the macOS Press-and-Hold accent popup. */
    SDL_StopTextInput();
    /* Hide the OS cursor inside the game window on launch so BioShock Infinite's own
     * cursor overtakes it without a duplicate macOS system pointer on top. */
    SDL_ShowCursor(SDL_DISABLE);
    {
        int win_w = 0, win_h = 0, draw_w = 0, draw_h = 0;
        SDL_GetWindowSize(g_window, &win_w, &win_h);
        SDL_GL_GetDrawableSize(g_window, &draw_w, &draw_h);
        fprintf(stderr, "[gl-init] main_thread=%d window=%dx%d drawable=%dx%d highdpi=%d vsync=%d actual_swap_interval=%d target_fps=%d\n",
                pthread_main_np(), win_w, win_h, draw_w, draw_h,
                (SDL_GetWindowFlags(g_window) & SDL_WINDOW_ALLOW_HIGHDPI) ? 1 : 0,
                g_want_vsync, SDL_GL_GetSwapInterval(), g_target_fps);
    }
    return 0;
}

void bs_gl_shutdown(void) {
    SDL_ShowCursor(SDL_ENABLE);
    if (g_gl_ctx) {
        SDL_GL_DeleteContext(g_gl_ctx);
        g_gl_ctx = NULL;
    }
    if (g_window) {
        bs_set_main_window(NULL);
        SDL_DestroyWindow(g_window);
        g_window = NULL;
    }
}

SDL_GLContext bs_gl_get_context(void) {
    return g_gl_ctx;
}

int bs_gl_make_current(SDL_GLContext ctx) {
    if (!g_window) return -1;
    return SDL_GL_MakeCurrent(g_window, ctx ? ctx : g_gl_ctx);
}

void bs_gl_set_target_fps(int fps) {
    g_target_fps = (fps >= 0 && fps <= 240) ? fps : 60;
}

int bs_gl_get_target_fps(void) {
    return g_target_fps;
}

void bs_gl_swap_buffers(void) {
    if (g_window) {
        SDL_GL_SwapWindow(g_window);
    }
    if (g_target_fps > 0) {
        uint64_t period_ns = 1000000000ull / (uint64_t)g_target_fps;
        uint64_t now = gl_now_ns();
        if (g_last_swap_ns != 0ull) {
            uint64_t deadline = g_last_swap_ns + period_ns;
            if (now < deadline) {
                uint64_t rem = deadline - now;
                if (rem > 1500000ull) {
                    usleep((useconds_t)((rem - 1000000ull) / 1000ull));
                }
                while ((now = gl_now_ns()) < deadline) {
                    sched_yield();
                }
            }
            /* Never try to catch up missed frames with sub-period bursts (eliminates 50/70 FPS oscillation). */
            if (now > deadline) {
                g_last_swap_ns = now;
            } else {
                g_last_swap_ns = deadline;
            }
        } else {
            g_last_swap_ns = now;
        }
    }
}

int bs_gl_set_swap_interval(int interval) {
    int want = interval ? 1 : 0;
    g_want_vsync = want;
    const char* fps_env = getenv("BS_TARGET_FPS");
    if (!fps_env || !fps_env[0]) {
        /* When VSync is active, disable the software spin-limiter so it doesn't
         * fight hardware display sync; restore 60 FPS pacing when VSync is off. */
        g_target_fps = want ? 0 : 60;
    }
    return SDL_GL_SetSwapInterval(want);
}

void bs_gl_get_drawable_size(int* out_width, int* out_height) {
    if (!g_window) {
        if (out_width)  *out_width  = 0;
        if (out_height) *out_height = 0;
        return;
    }
    SDL_GL_GetDrawableSize(g_window, out_width, out_height);
}

void bs_gl_resize_window(int width, int height, bool fullscreen) {
    if (!g_window) return;
    uint32_t cur_flags = SDL_GetWindowFlags(g_window);
    bool was_fs = (cur_flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) != 0u;
    if (was_fs != fullscreen) {
        SDL_SetWindowFullscreen(g_window, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
        /* Re-apply swap interval after fullscreen transitions so Cocoa/SDL2 cannot silently reset it. */
        SDL_GL_SetSwapInterval(g_want_vsync);
#ifdef __APPLE__
        bs_gl_apply_macos_window_shadow(g_window, fullscreen);
#endif
    }
    if (!fullscreen && width > 0 && height > 0) {
        int cw = 0, ch = 0;
        SDL_GetWindowSize(g_window, &cw, &ch);
        if (cw != width || ch != height) {
            SDL_SetWindowSize(g_window, width, height);
            if (was_fs) {
                SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
            }
        }
    }
}

void bs_gl_set_relative_mouse(bool enabled) {
    SDL_Window* win = g_window ? g_window : bs_get_main_window();
    if (!win) return;
    SDL_bool target = enabled ? SDL_TRUE : SDL_FALSE;
    if (SDL_GetRelativeMouseMode() != target) {
        if (SDL_SetRelativeMouseMode(target) == 0) {
            (void)SDL_GetRelativeMouseState(NULL, NULL); /* discard any mode-switch delta spike */
        }
    }
#ifdef __APPLE__
    /* sdl2-compat/SDL3's _Cocoa_SetRelativeMouseMode returns success without calling
     * CGAssociateMouseAndMouseCursorPosition(false) while isMovingOrFocusClickPending is set,
     * leaving the cursor clamped to screen edges; and SDL_SetWindowGrab clips the cursor to the
     * 1280x720 window rect (~180 deg yaw clamp). Center the cursor before dissociating so it
     * can never stay trapped on a display edge, then enforce CoreGraphics dissociation directly. */
    if (enabled) {
        int wx = 0, wy = 0, ww = 0, wh = 0;
        SDL_GetWindowPosition(win, &wx, &wy);
        SDL_GetWindowSize(win, &ww, &wh);
        if (ww > 0 && wh > 0) {
            CGWarpMouseCursorPosition(CGPointMake((double)wx + (double)ww * 0.5,
                                                  (double)wy + (double)wh * 0.5));
        }
    }
    CGAssociateMouseAndMouseCursorPosition(enabled ? false : true);
#endif
}

void bs_gl_set_cursor_visible(bool visible) {
    SDL_Window* win = g_window ? g_window : bs_get_main_window();
    if (!win) return;
    int target = visible ? SDL_ENABLE : SDL_DISABLE;
    if (SDL_ShowCursor(SDL_QUERY) != target) {
        SDL_ShowCursor(target);
    }
}

void bs_gl_warp_mouse(int x, int y) {
    SDL_Window* win = g_window ? g_window : bs_get_main_window();
    if (!win) return;
    SDL_WarpMouseInWindow(win, x, y);
}

bool bs_gl_set_mt_engine(bool enable) {
    bool prev = g_mt_engine;
    g_mt_engine = enable;
    return prev;
}
