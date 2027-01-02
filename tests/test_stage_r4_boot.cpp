/**
 * test_stage_r4_boot.cpp — Verify full lifted BioShock3 boot chain
 *   entry (0x0005b3a2) -> FUN_00004ab5 -> FUN_00004ced -> FUN_0067a787
 *   -> FUN_0067a570 (GuardedMain) -> FEngineLoop (0x0067caaa/dce0/e7a6/e1ea)
 */
#include "x86_arena.h"
#include "recomp_runtime.h"
#include "thunk_bridge.h"
#include "engine_loop.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>

extern "C" void recomp_register_boot(void);

static FEngineLoop g_loop;

static uint32_t bridge_PreInit(uint32_t engine_loop_vma, uint32_t cmdline_vma) {
    (void)engine_loop_vma; (void)cmdline_vma;
    return g_loop.pre_init(nullptr) ? 0u : 1u;
}

static uint32_t bridge_Init(uint32_t engine_loop_vma) {
    (void)engine_loop_vma;
    return g_loop.init("BioShock3 Lifted GuardedMain", 320, 240, false) ? 0u : 1u;
}

static uint32_t bridge_Tick(uint32_t engine_loop_vma) {
    (void)engine_loop_vma;
    bool cont = g_loop.tick(nullptr, nullptr);
    if (g_loop.state().frame_count >= 2) {
        MEM32(0x01a3d510u) = 1; /* GIsRequestingExit = 1 after 2 frames */
        return 0;
    }
    return cont ? 1u : 0u;
}

static uint32_t bridge_Exit(uint32_t engine_loop_vma) {
    (void)engine_loop_vma;
    g_loop.exit();
    return 0;
}

int main(void) {
    assert(bs_arena_init(128u * 1024u * 1024u) == 0);

    const char* home = std::getenv("HOME");
    assert(home != nullptr);
    char bin_path[1024];
    std::snprintf(bin_path, sizeof(bin_path),
                  "%s/Library/Application Support/Steam/steamapps/common/"
                  "BioShock Infinite/BioShock3.app/Contents/MacOS/BioShock3", home);
    assert(bs_arena_load_macho(bin_path) == 0);

    recomp_register_thunks();
    recomp_register_boot();

    /* Bind lifted FEngineLoop VMAs to our ARM64 FEngineLoop */
    recomp_register(0x0067caaau, (void*)bridge_PreInit);
    recomp_register(0x0067dce0u, (void*)bridge_Init);
    recomp_register(0x0067e7a6u, (void*)bridge_Tick);
    recomp_register(0x0067e1eau, (void*)bridge_Exit);
    MEM32(0x01a3d510u) = 0; /* GIsRequestingExit = 0 */

    /* Execute lifted entry @ 0x0005b3a2! */
    uint32_t exit_code = recomp_call2(0x0005b3a2u, 1, 0);
    assert(exit_code == 0);
    assert(MEM32(0x01a57a44u) == 1);
    assert(MEM32(0x01bcf26cu) == 0x01a57a40u);
    std::fprintf(stderr, "[test] r4 frame_count=%llu\n", (unsigned long long)g_loop.state().frame_count);
    assert(g_loop.state().frame_count == 2);

    std::printf("[stage_r4] entry -> GuardedMain (0x0067a570) -> FEngineLoop ticked %llu frames cleanly\n",
                (unsigned long long)g_loop.state().frame_count);

    bs_arena_shutdown();
    std::printf("PASS: test_stage_r4_boot\n");
    return 0;
}
