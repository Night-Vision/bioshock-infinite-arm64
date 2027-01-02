/**
 * test_gfx_dispatch.c — Unit tests for Option B src/gfx/ backend dispatch seam.
 */
#include "bs_gfx.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    /* 1. Default (unset) selects OpenGL 4.1 Core silently. */
    unsetenv("BS_BACKEND");
    bs_gfx_reset_selection_for_test();
    assert(bs_gfx_backend_selected() == BS_GFX_BACKEND_GL);
    assert(strcmp(bs_gfx_backend_name(), "gl") == 0);

    /* 2. Explicit BS_BACKEND=gl selects GL. */
    setenv("BS_BACKEND", "gl", 1);
    bs_gfx_reset_selection_for_test();
    assert(bs_gfx_backend_selected() == BS_GFX_BACKEND_GL);
    assert(strcmp(bs_gfx_backend_name(), "gl") == 0);

    /* 3. Explicit BS_BACKEND=metal (case-insensitive) selects Metal. */
    setenv("BS_BACKEND", "metal", 1);
    bs_gfx_reset_selection_for_test();
    assert(bs_gfx_backend_selected() == BS_GFX_BACKEND_METAL);
    assert(strcmp(bs_gfx_backend_name(), "metal") == 0);
    /* Milestone 2 wires core GL procs (e.g. glClear, glCreateShader) on Metal. */
    assert(bs_gfx_get_proc("glClear") != NULL);
    assert(bs_gfx_get_proc("glCreateShader") != NULL);
    assert(bs_gfx_get_proc("glNonExistentProc") == NULL);

    setenv("BS_BACKEND", "METAL", 1);
    bs_gfx_reset_selection_for_test();
    assert(bs_gfx_backend_selected() == BS_GFX_BACKEND_METAL);

    /* 4. Unknown value falls back safely to GL. */
    setenv("BS_BACKEND", "vulkan", 1);
    bs_gfx_reset_selection_for_test();
    assert(bs_gfx_backend_selected() == BS_GFX_BACKEND_GL);
    assert(strcmp(bs_gfx_backend_name(), "gl") == 0);

    unsetenv("BS_BACKEND");
    bs_gfx_reset_selection_for_test();
    printf("[test_gfx_dispatch] PASS\n");
    return 0;
}
