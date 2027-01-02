/**
 * test_stage_r7_preinit.cpp — Stage R7 Verification:
 *   1. Startup.xxx loads 144/144 exports cleanly
 *   2. FMallocAnsi::Malloc (0x0067f8da) allocates in x86_arena
 *   3. Lifted FEngineLoop::PreInit (0x0067caaa) -> Init (0x0067dce0) reaches UGameEngine::Init (0x007fb4e4)
 */
#include "x86_arena.h"
#include "recomp_runtime.h"
#include "thunk_bridge.h"
#include "upk_package.h"
#include "file_manager.h"
#include "engine_loop.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>

extern "C" void recomp_register_boot(void);
extern "C" void recomp_register_engine_boot(void);

static FEngineLoop g_loop;
static uint32_t g_ugame_engine_vma = 0;

static uint32_t probe_UGameEngine_Init(uint32_t engine_vma) {
    g_ugame_engine_vma = engine_vma;
    return g_loop.init("BioShock3 Stage R7", 320, 240, false) ? 0u : 1u;
}

static uint32_t bridge_Tick(uint32_t engine_loop_vma) {
    (void)engine_loop_vma;
    g_loop.tick(nullptr, nullptr);
    MEM32(0x01a3d510u) = 1;
    return 0;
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

    assert(g_loop.pre_init(nullptr));

    /* Verify Startup.xxx parses 144/144 exports */
    FUpkPackage startup;
    assert(startup.load_summary_and_names("..\\XGame\\CookedPCConsole_FR\\Startup.xxx"));
    assert(startup.exports().size() == 144);
    assert(startup.names().size() == 975);

    recomp_register_thunks();
    recomp_register_boot();
    recomp_register_engine_boot();

    recomp_register(0x007fb4e4u, (void*)probe_UGameEngine_Init);
    recomp_register(0x0067e7a6u, (void*)bridge_Tick);
    recomp_register(0x0067e1eau, (void*)bridge_Exit);
    MEM32(0x01a3d510u) = 0;

    uint32_t exit_code = recomp_call2(0x0005b3a2u, 1, 0);
    assert(exit_code == 0);
    std::fprintf(stderr, "[test] r7 ugame_engine_vma=0x%08x g_1a3d600=0x%08x\n", g_ugame_engine_vma, MEM32(0x01a3d600u));
    assert(g_ugame_engine_vma >= 0x04000000u);
    assert(MEM32(0x01a3d600u) == 1);

    std::printf("[stage_r7_preinit] Startup.xxx (144/144) + FMallocAnsi + PreInit/Init -> UGameEngine::Init (0x%08x) OK\n",
                g_ugame_engine_vma);

    bs_arena_shutdown();
    return 0;
}
