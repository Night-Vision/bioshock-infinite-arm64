/**
 * bs_gfx.h — Graphics backend dispatch seam (Option B, Metal Ticket 02)
 *
 * Isolates all GL 4.1 vs. Metal dispatch behind a pure-C11 interface so
 * thunk_bridge.c and thunk_table_gen.c never touch Objective-C++ or Metal headers,
 * and src/recomp/x86_shards/ never recompile.
 *
 * Backend selection:
 *   BS_BACKEND unset or "gl" -> OpenGL 4.1 Core passthrough (default, silent)
 *   BS_BACKEND="metal"       -> Native Apple Silicon Metal backend
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "gl_context_sdl2.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum BsGfxBackend {
    BS_GFX_BACKEND_GL    = 0,
    BS_GFX_BACKEND_METAL = 1,
} BsGfxBackend;

/* Cached selection from BS_BACKEND (default BS_GFX_BACKEND_GL, silent when unset). */
BsGfxBackend bs_gfx_backend_selected(void);
const char*  bs_gfx_backend_name(void);

/* Reset cached backend selection (unit-test helper only). */
void bs_gfx_reset_selection_for_test(void);

/* Primary GL-symbol dispatch seam: routes every GL 4.1 entry point lookup in
 * thunk_bridge.c and thunk_table_gen.c to the active backend. */
void* bs_gfx_get_proc(const char* name);

/* Context & presentation lifecycle wrappers (GL passthrough vs. CAMetalLayer). */
int  bs_gfx_init(const BioShockGLConfig* config);
void bs_gfx_shutdown(void);
void bs_gfx_swap_buffers(void);
int  bs_gfx_set_swap_interval(int interval);
void bs_gfx_get_drawable_size(int* out_width, int* out_height);
void bs_gfx_resize_window(int width, int height, bool fullscreen);

/* Backend-internal entry points (implemented in gfx_gl.c and gfx_metal.mm). */
void* bs_gfx_gl_get_proc(const char* name);
void* bs_gfx_metal_get_proc(const char* name);
int   bs_gfx_metal_init(const BioShockGLConfig* config);
void  bs_gfx_metal_shutdown(void);
void  bs_gfx_metal_swap_buffers(void);
int   bs_gfx_metal_set_swap_interval(int interval);
void  bs_gfx_metal_get_drawable_size(int* out_width, int* out_height);
void  bs_gfx_metal_resize_window(int width, int height, bool fullscreen);

#ifdef __cplusplus
}
#endif
