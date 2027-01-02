/**
 * test_stage_r5_thunks.c — Stage R5 Automated 1,124-Import Thunk Verification
 */
#include "x86_arena.h"
#include "recomp_runtime.h"
#include "thunk_bridge.h"
#include "thunk_table_gen.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define VMA_STEAM_API_INIT 0x013ec888u
#define VMA_INFLATE_INIT   0x013ec9bau
#define VMA_GL_ENABLE      0x013efd26u
#define VMA_CALLOC         0x013f010au
#define VMA_MEMCPY         0x013f0254u
#define VMA_STRLEN         0x013f0458u

int main(void) {
    assert(bs_arena_init(0) == 0);
    recomp_register_thunks();

    uint32_t count = bs_thunk_count();
    assert(count == 1124u);
    assert(strcmp(bs_thunk_name(0x013f0248u), "_malloc") == 0);
    assert(strcmp(bs_thunk_name(VMA_STEAM_API_INIT), "_SteamAPI_Init") == 0);

    assert(recomp_lookup(VMA_STEAM_API_INIT) != NULL);
    assert(recomp_lookup(VMA_INFLATE_INIT) != NULL);
    assert(recomp_lookup(VMA_GL_ENABLE) != NULL);
    assert(recomp_lookup(VMA_CALLOC) != NULL);
    assert(recomp_lookup(VMA_MEMCPY) != NULL);
    assert(recomp_lookup(VMA_STRLEN) != NULL);

    /* Exercise real arena-marshalled calloc -> memcpy -> strlen via recomp_lookup */
    uint32_t src = bs_arena_alloc(32);
    uint32_t dst = recomp_call2(VMA_CALLOC, 1, 32);
    assert(src != 0 && dst != 0);
    memcpy(bs_arena_ptr(src), "BioShockInfinite", 17);

    RecompFn3 fn_memcpy = (RecompFn3)recomp_lookup(VMA_MEMCPY);
    assert(fn_memcpy(dst, src, 17) == dst);
    assert(recomp_call1(VMA_STRLEN, dst) == 16u);
    assert(strcmp((const char*)bs_arena_ptr(dst), "BioShockInfinite") == 0);

    printf("[stage_r5_thunks] %u import stubs registered & arena marshalling verified OK\n", count);
    bs_arena_shutdown();
    return 0;
}
