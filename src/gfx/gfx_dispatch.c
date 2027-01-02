/**
 * gfx_dispatch.c — Runtime BS_BACKEND selection and routing
 */
#include "bs_gfx.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static int          s_backend_init = 0;
static BsGfxBackend s_backend      = BS_GFX_BACKEND_GL;

BsGfxBackend bs_gfx_backend_selected(void) {
    if (__builtin_expect(!s_backend_init, 0)) {
        const char* env = getenv("BS_BACKEND");
        if (env && strcasecmp(env, "metal") == 0) {
            s_backend = BS_GFX_BACKEND_METAL;
        } else {
            s_backend = BS_GFX_BACKEND_GL;
        }
        s_backend_init = 1;
    }
    return s_backend;
}

const char* bs_gfx_backend_name(void) {
    return (bs_gfx_backend_selected() == BS_GFX_BACKEND_METAL) ? "metal" : "gl";
}

void bs_gfx_reset_selection_for_test(void) {
    s_backend_init = 0;
    s_backend      = BS_GFX_BACKEND_GL;
}

void* bs_gfx_get_proc(const char* name) {
    if (__builtin_expect(bs_gfx_backend_selected() == BS_GFX_BACKEND_METAL, 0)) {
        return bs_gfx_metal_get_proc(name);
    }
    return bs_gfx_gl_get_proc(name);
}

static int s_atexit_registered = 0;

int bs_gfx_init(const BioShockGLConfig* config) {
    int rc;
    if (bs_gfx_backend_selected() == BS_GFX_BACKEND_METAL) {
        rc = bs_gfx_metal_init(config);
    } else {
        rc = bs_gl_init(config);
    }
    if (rc == 0 && !s_atexit_registered) {
        s_atexit_registered = 1;
        atexit(bs_gfx_shutdown);
    }
    return rc;
}

void bs_gfx_shutdown(void) {
    if (bs_gfx_backend_selected() == BS_GFX_BACKEND_METAL) {
        bs_gfx_metal_shutdown();
        return;
    }
    bs_gl_shutdown();
}

void bs_gfx_swap_buffers(void) {
    if (__builtin_expect(bs_gfx_backend_selected() == BS_GFX_BACKEND_METAL, 0)) {
        bs_gfx_metal_swap_buffers();
        return;
    }
    bs_gl_swap_buffers();
}

int bs_gfx_set_swap_interval(int interval) {
    if (bs_gfx_backend_selected() == BS_GFX_BACKEND_METAL) {
        return bs_gfx_metal_set_swap_interval(interval);
    }
    return bs_gl_set_swap_interval(interval);
}

void bs_gfx_get_drawable_size(int* out_width, int* out_height) {
    if (bs_gfx_backend_selected() == BS_GFX_BACKEND_METAL) {
        bs_gfx_metal_get_drawable_size(out_width, out_height);
        return;
    }
    bs_gl_get_drawable_size(out_width, out_height);
}

void bs_gfx_resize_window(int width, int height, bool fullscreen) {
    if (bs_gfx_backend_selected() == BS_GFX_BACKEND_METAL) {
        bs_gfx_metal_resize_window(width, height, fullscreen);
        return;
    }
    bs_gl_resize_window(width, height, fullscreen);
}
