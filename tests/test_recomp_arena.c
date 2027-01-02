/**
 * test_recomp_arena.c — Verify 32-bit virtual arena & Stage R1 Mach-O i386 segment loader
 */
#include "x86_arena.h"
#include "recomp_runtime.h"
#include "thunk_bridge.h"
#include <mach-o/loader.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void recomp_register_lifted(void);

int main(void) {
    assert(bs_arena_init(128u * 1024u * 1024u) == 0);

    const char* home = getenv("HOME");
    assert(home != NULL);
    char bin_path[1024];
    snprintf(bin_path, sizeof(bin_path),
             "%s/Library/Application Support/Steam/steamapps/common/"
             "BioShock Infinite/BioShock3.app/Contents/MacOS/BioShock3", home);

    assert(bs_arena_load_macho(bin_path) == 0);

    /* Verify __TEXT base (0x00001000) holds MH_MAGIC (0xFEEDFACE) */
    assert(MEM32(0x00001000u) == MH_MAGIC);

    /* Verify exact Ghidra-mapped #version 150 core string at 0x015ef94e */
    const char* glsl = (const char*)bs_arena_ptr(0x015ef94eu);
    assert(glsl != NULL && strcmp(glsl, "#version 150 core\n") == 0);

    /* Verify heap allocator places new allocations above mapped Mach-O segments */
    uint32_t p = bs_arena_alloc(64);
    assert(p >= 0x04000000u);
    MEM32(p) = 0xDEADBEEFu;
    assert(MEM32(p) == 0xDEADBEEFu);

    /* Stage R2: Call lifted BioShock3 functions (0x0003f7f5 -> 0x00011375) via dispatch table */
    recomp_register_lifted();
    MEM64(p) = 0;
    assert(recomp_call1(0x0003f7f5u, p) == 1);
    assert(MEM64(p) != 0);

    /* Stage R3: Call BioShock3 import thunks (_malloc, _EnterMovies, _ShowAspyrGameGuide, _BinkOpen) */
    recomp_register_thunks();
    uint32_t guest_str = recomp_call1(0x013f0248u, 512); /* _malloc */
    assert(guest_str >= 0x04000000u);
    assert(recomp_call0(0x013efa50u) == 0); /* _EnterMovies */
    assert(recomp_call1(0x01404b28u, 0) == 0); /* _ShowAspyrGameGuide */

    snprintf((char*)bs_arena_ptr(guest_str), 512,
             "%s/Library/Application Support/Steam/steamapps/common/"
             "BioShock Infinite/BioShock3.app/Contents/GameData/XGame/Movies/BSI_AnimatedLogo_720p2997.bik",
             home);
    uint32_t bink_h = recomp_call2(0x013ec94eu, guest_str, 0); /* _BinkOpen */
    assert(bink_h != 0);
    /* _BinkOpen returns an arena shadow, not an interned bs_handle: the guest dereferences
     * BINK fields directly at +0x00..+0x0C (Width/Height/Frames/FrameNum), so bs_handle_get()
     * is correctly NULL for it. Assert the contract the guest actually reads. */
    assert(bs_handle_get(bink_h) == NULL);
    assert(MEM32(bink_h + 0x00u) == 1280u); /* Width        */
    assert(MEM32(bink_h + 0x04u) ==  720u); /* Height       */
    assert(MEM32(bink_h + 0x08u) >= 1u);    /* Frames       */
    assert(MEM32(bink_h + 0x14u) >= 1u);    /* FrameRate    */
    assert(MEM32(bink_h + 0x18u) >= 1u);    /* FrameRateDiv */
    recomp_call1(0x013ec91eu, bink_h); /* _BinkClose */

    /* ---- Allocator contract checks (fixes of 2026-11-30) ----
     _calloc 0x013f010a must return zeroed memory even when reusing a freed block;
     double free / free of a non-block must be ignored instead of poisoning the free list;
     _realloc 0x013f0398 must preserve contents; an absurd size must return 0, not a wild pointer. */
    uint32_t calloc_blk = recomp_call2(0x013f010au, 1, 64); /* _calloc(1, 64) */
    assert(calloc_blk >= 0x04000000u);
    for (int i = 0; i < 64; i++) assert(((const uint8_t*)bs_arena_ptr(calloc_blk))[i] == 0);

    memset(bs_arena_ptr(calloc_blk), 0xAB, 64);            /* dirty it ... */
    recomp_call1(0x013f018eu, calloc_blk);                 /* ... _free it ... */
    uint32_t calloc_reuse = recomp_call2(0x013f010au, 1, 64); /* ... and calloc must still zero */
    assert(calloc_reuse >= 0x04000000u);
    for (int i = 0; i < 64; i++) assert(((const uint8_t*)bs_arena_ptr(calloc_reuse))[i] == 0);

    recomp_call1(0x013f018eu, calloc_reuse);               /* _free */
    recomp_call1(0x013f018eu, calloc_reuse);               /* double free: ignored */
    recomp_call1(0x013f018eu, 0x04000123u);                /* interior pointer: ignored */
    uint32_t after_frees = recomp_call1(0x013f0248u, 32);  /* _malloc must still work */
    assert(after_frees >= 0x04000000u);
    MEM32(after_frees) = 0xCAFEBABEu;
    uint32_t grown = recomp_call2(0x013f0398u, after_frees, 4096); /* _realloc */
    assert(grown >= 0x04000000u);
    assert(MEM32(grown) == 0xCAFEBABEu);
    assert(recomp_call1(0x013f0248u, 0xF0000000u) == 0u);  /* absurd size rejected */

    printf("[recomp_arena] BioShock3 Mach-O + lifted FUN_0003f7f5 + R3 thunks (_BinkOpen/_malloc) OK (t=%llu)\n",
           (unsigned long long)MEM64(p));
    bs_arena_shutdown();
    printf("PASS: test_recomp_arena\n");
    return 0;
}
