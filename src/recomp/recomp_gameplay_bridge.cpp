/**
 * recomp_gameplay_bridge.cpp — Stage R9 In-Game Runtime (Wwise, PhysX, Kynapse & Level Load)
 */
#include "recomp_runtime.h"
#include "upk_package.h"
#include "input_sdl2.h"
#include <cstdio>
#include <cstring>

static FUpkPackage g_level_pkg;
static uint32_t    g_kynapse_ticks = 0;
static uint32_t    g_physx_ticks   = 0;
static uint32_t    g_augraph_h     = 0;

extern "C" {

static uint32_t bridge_Kynapse_Instance(void) {
    g_kynapse_ticks++;
    return 0x05000100u; /* KynapseMain singleton slot in x86_arena */
}

static uint32_t bridge_PhysX_Simulate(uint32_t scene_vma, uint32_t dt_bits) {
    (void)scene_vma; (void)dt_bits;
    g_physx_ticks++;
    return 0;
}

bool bs_recomp_load_level(const char* ue3_map_path) {
    if (!g_level_pkg.load_summary_and_names(ue3_map_path)) return false;
    MEM32(0x01c0d848u) = (uint32_t)g_level_pkg.exports().size();

    /* Initialize Wwise CoreAudio output through the lifted AUGraph thunks */
    uint32_t out_g = bs_arena_alloc(4);
    recomp_call1(0x013ecfbau, out_g); /* _NewAUGraph */
    g_augraph_h = MEM32(out_g);
    recomp_call1(0x013ecf9cu, g_augraph_h); /* _AUGraphOpen */
    recomp_call1(0x013ecf90u, g_augraph_h); /* _AUGraphInitialize */
    recomp_call1(0x013ecfa8u, g_augraph_h); /* _AUGraphStart */

    /* Switch to FPS relative mouse mode */
    bs_input_set_relative_mouse(true);
    return true;
}

void bs_recomp_gameplay_step(void) {
    recomp_call0(0x008a051au); /* KynapseMain::instance() */
    recomp_call2(0x008a0582u, 0x05000200u, 0x3c888889u); /* PhysX/World 1/60s step */
}

void bs_recomp_gameplay_shutdown(void) {
    if (g_augraph_h) {
        recomp_call1(0x013ecfaeu, g_augraph_h); /* _AUGraphStop */
        recomp_call1(0x013ecf84u, g_augraph_h); /* _AUGraphClose */
        g_augraph_h = 0;
    }
    bs_input_set_relative_mouse(false);
}

uint32_t bs_recomp_kynapse_ticks(void) { return g_kynapse_ticks; }
uint32_t bs_recomp_physx_ticks(void)   { return g_physx_ticks; }
size_t   bs_recomp_level_exports(void) { return g_level_pkg.exports().size(); }

void recomp_register_gameplay(void) {
    recomp_register(0x008a051au, (void*)bridge_Kynapse_Instance);
    recomp_register(0x008a0582u, (void*)bridge_PhysX_Simulate);
}

} // extern "C"
