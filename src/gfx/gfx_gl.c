/**
 * gfx_gl.c — OpenGL 4.1 Core passthrough backend (default BS_BACKEND=gl)
 *
 * Preserves 100% identical behavior and zero overhead compared to direct
 * SDL_GL_GetProcAddress calls when BS_BACKEND is unset or "gl".
 */
#include "bs_gfx.h"
#include <SDL2/SDL.h>

void* bs_gfx_gl_get_proc(const char* name) {
    if (!name) return NULL;
    return SDL_GL_GetProcAddress(name);
}
