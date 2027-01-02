/**
 * test_stage_r9_gameplay.cpp — Stage R9 In-Game Runtime Verification
 *
 * Boots lifted chain -> UGameEngine::Init -> loads BoardwalkLoadout.xxx ->
 * starts Wwise CoreAudio via AUGraph thunks -> steps Kynapse + PhysX + ASL frames.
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
    void     recomp_register_gameplay(void);
    void     bs_recomp_menu_set_max_frames(uint32_t frames);
    bool     bs_recomp_load_level(const char* ue3_map_path);
    void     bs_recomp_gameplay_step(void);
    void     bs_recomp_gameplay_shutdown(void);
    uint32_t bs_recomp_kynapse_ticks(void);
    uint32_t bs_recomp_physx_ticks(void);
    size_t   bs_recomp_level_exports(void);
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
    recomp_register_gameplay();

    /* Boot through entry -> GuardedMain -> PreInit -> Init -> UGameEngine::Init */
    bs_recomp_menu_set_max_frames(2);
    MEM32(0x01a3d510u) = 0;
    uint32_t rc9 = recomp_call2(0x0005b3a2u, 1, 0);
    std::fprintf(stderr, "[test] r9 exit=0x%08x\n", rc9);
    assert(rc9 == 0);

    /* Load cooked level package + Wwise AUGraph/CoreAudio + step Kynapse & PhysX */
    assert(bs_recomp_load_level("..\\XGame\\CookedPCConsole_FR\\BoardwalkLoadout.xxx"));
    assert(bs_recomp_level_exports() > 0);
    for (int i = 0; i < 4; i++) {
        bs_recomp_gameplay_step();
    }
    assert(bs_recomp_kynapse_ticks() == 4u);
    assert(bs_recomp_physx_ticks() == 4u);
    assert(MEM32(0x01c0d848u) == (uint32_t)bs_recomp_level_exports());

    bs_recomp_gameplay_shutdown();
    std::printf("[stage_r9_gameplay] BoardwalkLoadout.xxx (%zu exports) + Wwise CoreAudio + Kynapse/PhysX (%u ticks) OK\n",
                bs_recomp_level_exports(), bs_recomp_physx_ticks());

    bs_arena_shutdown();
    return 0;
}
