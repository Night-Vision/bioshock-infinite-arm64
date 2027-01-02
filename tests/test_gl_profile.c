#include "gl_context_sdl2.h"
#include <SDL.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    BioShockGLConfig cfg = {
        .title = "stage_gl_profile",
        .width = 160,
        .height = 120,
        .core_profile = true,
        .vsync = false,
    };
    if (bs_gl_init(&cfg) != 0) {
        fprintf(stderr, "bs_gl_init failed\n");
        return 1;
    }

    int profile = 0, major = 0, minor = 0;
    SDL_GL_GetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, &profile);
    SDL_GL_GetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, &major);
    SDL_GL_GetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, &minor);

    if (profile != SDL_GL_CONTEXT_PROFILE_CORE || major < 4) {
        fprintf(stderr, "unexpected GL profile=%d version=%d.%d (expected Core >= 4.x)\n",
                profile, major, minor);
        bs_gl_shutdown();
        return 2;
    }

    typedef const unsigned char* (*GetStrFn)(unsigned int);
    GetStrFn glGetStringFn = (GetStrFn)SDL_GL_GetProcAddress("glGetString");
    const char* ver = glGetStringFn ? (const char*)glGetStringFn(0x1F02u /* GL_VERSION */) : NULL;
    if (!ver || strncmp(ver, "4.", 2) != 0) {
        fprintf(stderr, "unexpected GL_VERSION: %s\n", ver ? ver : "(null)");
        bs_gl_shutdown();
        return 3;
    }

    if (!SDL_GL_GetProcAddress("glMapBufferRange") ||
        !SDL_GL_GetProcAddress("glCreateShader") ||
        !SDL_GL_GetProcAddress("glCreateProgram")) {
        fprintf(stderr, "required GL 4.1 Core entry point missing\n");
        bs_gl_shutdown();
        return 4;
    }

    printf("stage_gl_profile PASS: %s (profile=core %d.%d)\n", ver, major, minor);
    bs_gl_shutdown();
    SDL_Quit();
    return 0;
}
