/**
 * test_stage_r12_real_menu.cpp — Stage R12 Sharded Boot Helpers + Scaleform Menu Verification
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
    void     bs_recomp_register_shards(void);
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
    bs_recomp_register_shards();
    recomp_register_boot();
    recomp_register_engine_boot();
    recomp_register_menu();

    /* Verify all 6 real lifted BioShock3 shard functions are registered */
    assert(recomp_lookup(0x00011375u) != nullptr);
    assert(recomp_lookup(0x0003f7f5u) != nullptr);
    assert(recomp_lookup(0x0067dc9cu) != nullptr);
    assert(recomp_lookup(0x0067c39fu) != nullptr);
    assert(recomp_lookup(0x0067c9c6u) != nullptr);
    assert(recomp_lookup(0x0067c658u) != nullptr);

    bs_recomp_menu_set_max_frames(3);
    MEM32(0x01a3d510u) = 0;

    uint32_t exit_code = recomp_call2(0x0005b3a2u, 1, 0);
    assert(exit_code == 0);
    std::fprintf(stderr, "[test] r12 frames=%zu exports=%zu\n", bs_recomp_menu_frames_rendered(), bs_recomp_menu_export_count());
    assert(bs_recomp_menu_frames_rendered() == 3u);
    assert(bs_recomp_menu_export_count() == 759u);

    std::printf("[stage_r12_real_menu] 6 lifted BioShock3 shard functions + Scaleform Menu (%u frames) OK\n",
                bs_recomp_menu_frames_rendered());

    bs_arena_shutdown();
    return 0;
}
