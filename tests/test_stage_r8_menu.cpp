/**
 * test_stage_r8_menu.cpp — Stage R8 Main Menu Bring-Up Verification
 *
 * Boots lifted entry (0x0005b3a2) -> GuardedMain (0x0067a570) ->
 * FEngineLoop::PreInit/Init -> UGameEngine::Init (0x007fb4e4) ->
 * Startup.xxx + S_UI_MenuTest.xxx -> ASL OpenGL 4.1 Core draw loop (0x0005e2f0).
 */
#include "x86_arena.h"
#include "recomp_runtime.h"
#include "thunk_bridge.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>

extern "C" {
    void     recomp_register_boot(void);
    void     recomp_register_engine_boot(void);
    void     recomp_register_menu(void);
    void     bs_recomp_menu_set_max_frames(uint32_t frames);
    uint32_t bs_recomp_menu_frames_rendered(void);
    size_t   bs_recomp_menu_export_count(void);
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
    recomp_register_engine_boot();
    recomp_register_menu();

    bs_recomp_menu_set_max_frames(3);
    MEM32(0x01a3d510u) = 0;

    uint32_t exit_code = recomp_call2(0x0005b3a2u, 1, 0);
    assert(exit_code == 0);
    std::fprintf(stderr, "[test] r8 frames=%zu exports=%zu mem=0x%08x\n", bs_recomp_menu_frames_rendered(), bs_recomp_menu_export_count(), MEM32(0x01c0d844u));
    assert(bs_recomp_menu_frames_rendered() == 3u);
    assert(bs_recomp_menu_export_count() == 759u);
    assert(MEM32(0x01c0d844u) == 759u);

    std::printf("[stage_r8_menu] UGameEngine::Init -> S_UI_MenuTest.xxx (759 exports) + %u ASL frames OK\n",
                bs_recomp_menu_frames_rendered());

    bs_arena_shutdown();
    return 0;
}
