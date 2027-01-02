/**
 * test_stage_r11_thunks.c — Stage R11 Verification:
 *   - pthread_create guest VMA trampoline + mutex + TLS
 *   - CoreFoundation CFString/CFBundle marshalling across x86_arena
 *   - OpenGL pointer & float thunks via SDL_GL_GetProcAddress
 */
#include "x86_arena.h"
#include "recomp_runtime.h"
#include "thunk_bridge.h"
#include "gl_context_sdl2.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static uint32_t g_mutex_vma = 0;
static uint32_t g_tls_key_vma = 0;

static uint32_t guest_worker(uint32_t arg_vma) {
    uint32_t key = MEM32(g_tls_key_vma);
    recomp_call2(0x013f036eu, key, 0xCAFEBABEu); /* pthread_setspecific */
    assert(recomp_call1(0x013f0314u, key) == 0xCAFEBABEu);

    recomp_call1(0x013f033eu, g_mutex_vma); /* pthread_mutex_lock */
    MEM32(arg_vma) += 1u;
    recomp_call1(0x013f034au, g_mutex_vma); /* pthread_mutex_unlock */
    return 0;
}

int main(void) {
    assert(bs_arena_init(0) == 0);
    recomp_register_thunks();
    recomp_register(0x00880001u, (void*)guest_worker);

    /* 1. pthread_create + mutex + TLS */
    g_mutex_vma   = bs_arena_alloc(8);
    g_tls_key_vma = bs_arena_alloc(4);
    uint32_t counter_vma = bs_arena_alloc(4);
    uint32_t tid_vma     = bs_arena_alloc(4);
    MEM32(counter_vma) = 41u;

    assert(recomp_call2(0x013f0320u, g_tls_key_vma, 0) == 0); /* pthread_key_create */
    assert(recomp_call2(0x013f0338u, g_mutex_vma, 0) == 0);   /* pthread_mutex_init */
    assert(recomp_call4(0x013f0302u, tid_vma, 0, 0x00880001u, counter_vma) == 0);
    for (int i = 0; i < 100 && MEM32(counter_vma) != 42u; i++) usleep(1000);
    assert(MEM32(counter_vma) == 42u);
    assert(recomp_call1(0x013f0332u, g_mutex_vma) == 0);

    /* 2. CoreFoundation CFString + CFBundle */
    uint32_t src_vma = bs_arena_alloc(32);
    uint32_t dst_vma = bs_arena_alloc(32);
    strcpy((char*)bs_arena_ptr(src_vma), "Columbia_CF");
    uint32_t cf_str = recomp_call3(0x01404f54u, 0, src_vma, 0x08000100u); /* kCFStringEncodingUTF8 */
    assert(cf_str != 0);
    assert(recomp_call4(0x01404f7eu, cf_str, dst_vma, 32, 0x08000100u) == 1u);
    assert(strcmp((const char*)bs_arena_ptr(dst_vma), "Columbia_CF") == 0);
    recomp_call1(0x01404ecau, cf_str);
    assert(recomp_call0(0x01404dceu) != 0); /* CFBundleGetMainBundle */

    /* 3. OpenGL pointer & float thunks */
    BioShockGLConfig cfg = { "Stage R11 GL", 160, 120, false, true, 0 };
    assert(bs_gl_init(&cfg) == 0);
    uint32_t vbo_out = bs_arena_alloc(4);
    recomp_call2(0x013efd92u, 1, vbo_out); /* glGenBuffers */
    assert(MEM32(vbo_out) != 0);
    recomp_call4(0x013efc00u, 0x3f800000u, 0, 0, 0x3f800000u); /* glClearColor(1,0,0,1) */
    bs_gl_shutdown();

    printf("[stage_r11_thunks] pthread_create/TLS + CoreFoundation + OpenGL pointer/float thunks OK\n");
    bs_arena_shutdown();
    return 0;
}
