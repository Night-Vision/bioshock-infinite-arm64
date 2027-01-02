/**
 * recomp_menu_bridge.cpp — Stage R8 ULinkerLoad, Scaleform GFx & ASL Menu Bridge
 *
 * Connects lifted BioShock3 addresses to native ARM64 subsystems:
 *   - 0x007fb4e4: UGameEngine::Init -> Startup.xxx + S_UI_MenuTest.xxx + ASLDevice + Scaleform quad
 *   - 0x0005e2f0: ASLDevice::DrawIndexedPrimitive (OpenGL 4.1 Core)
 *   - 0x000e2066: ASLDevice::Present (bs_gl_swap_buffers)
 *   - 0x0067e7a6: FEngineLoop::Tick (input + Scaleform UI draw + Present)
 *   - 0x0067e1ea: FEngineLoop::Exit
 */
#include "recomp_runtime.h"
#include "engine_loop.h"
#include "upk_package.h"
#include "asl_rhi.h"
#include "input_sdl2.h"
#include <cstdio>

static FEngineLoop g_menu_loop;
static ASLDevice   g_menu_rhi;
static FUpkPackage g_startup_pkg;
static FUpkPackage g_menu_pkg;
static uint32_t    g_ui_vbo = 0;
static uint32_t    g_ui_ibo = 0;
static uint32_t    g_ui_prog = 0;
static uint32_t    g_max_frames = 3;

static const char* kMenuVS =
    "#version 150 core\n"
    "in vec2 aPos;\n"
    "void main() { gl_Position = vec4(aPos, 0.0, 1.0); }\n";

static const char* kMenuFS =
    "#version 150 core\n"
    "out vec4 FragColor;\n"
    "void main() { FragColor = vec4(0.85, 0.65, 0.25, 1.0); }\n"; /* Columbia gold UI panel */

extern "C" {

void bs_recomp_menu_set_max_frames(uint32_t frames) {
    g_max_frames = frames;
}

uint32_t bs_recomp_menu_frames_rendered(void) {
    return (uint32_t)g_menu_loop.state().frame_count;
}

size_t bs_recomp_menu_export_count(void) {
    return g_menu_pkg.exports().size();
}

static uint32_t bridge_DrawIndexedPrimitive(uint32_t prim_type, uint32_t base_vtx,
                                            uint32_t start_idx, uint32_t prim_count) {
    return g_menu_rhi.draw_indexed_primitive((ASLPrimitiveType)prim_type, (int32_t)base_vtx,
                                             start_idx, prim_count) ? 0u : 1u;
}

static uint32_t bridge_Present(void) {
    g_menu_rhi.present();
    return 0;
}

static uint32_t bridge_UGameEngine_Init(uint32_t engine_vma) {
    (void)engine_vma;
    if (!g_menu_loop.pre_init(nullptr)) return 1;
    if (!g_menu_loop.init("BioShock Infinite — ARM64 Main Menu", 640, 360, false)) return 1;
    if (!g_menu_rhi.init()) return 1;

    if (!g_startup_pkg.load_summary_and_names("..\\XGame\\CookedPCConsole_FR\\Startup.xxx")) return 1;
    if (!g_menu_pkg.load_summary_and_names("..\\XGame\\CookedPCConsole_FR\\S_UI_MenuTest.xxx")) return 1;

    /* Store loaded package export counts in guest arena for ULinkerLoad inspection */
    MEM32(0x01c0d844u) = (uint32_t)g_menu_pkg.exports().size();

    static const float kQuadVerts[] = {
        -0.5f, -0.5f,  0.5f, -0.5f,  0.5f,  0.5f, -0.5f,  0.5f
    };
    static const uint16_t kQuadIdx[] = { 0, 1, 2, 0, 2, 3 };
    static const ASLVertexAttrib kAttribs[] = { { 0, 2, 0 } };

    g_ui_vbo = g_menu_rhi.create_vertex_buffer(kQuadVerts, sizeof(kQuadVerts));
    g_ui_ibo = g_menu_rhi.create_index_buffer(kQuadIdx, sizeof(kQuadIdx));
    g_ui_prog = g_menu_rhi.create_shader_program(kMenuVS, kMenuFS);
    g_menu_rhi.set_stream_source(g_ui_vbo, 2 * sizeof(float), kAttribs, 1);
    g_menu_rhi.set_indices(g_ui_ibo, false);

    bs_input_set_relative_mouse(false);
    return 0;
}

static uint32_t bridge_Menu_Tick(uint32_t engine_loop_vma) {
    (void)engine_loop_vma;
    BioShockInputState inp{};
    bool cont = g_menu_loop.tick(nullptr, &inp);

    g_menu_rhi.clear(0.05f, 0.08f, 0.14f, 1.0f);
    g_menu_rhi.set_shader_program(g_ui_prog);
    recomp_call4(0x0005e2f0u, ASL_PT_TRIANGLELIST, 0, 0, 2); /* DrawIndexedPrimitive */
    recomp_call0(0x000e2066u); /* Present */

    if (g_max_frames > 0 && g_menu_loop.state().frame_count >= g_max_frames) {
        MEM32(0x01a3d510u) = 1;
        return 0;
    }
    return cont ? 1u : 0u;
}

static uint32_t bridge_Menu_Exit(uint32_t engine_loop_vma) {
    (void)engine_loop_vma;
    g_menu_rhi.destroy_shader_program(g_ui_prog);
    g_menu_rhi.destroy_buffer(g_ui_ibo);
    g_menu_rhi.destroy_buffer(g_ui_vbo);
    g_menu_rhi.shutdown();
    g_menu_loop.exit();
    return 0;
}

void recomp_register_menu(void) {
    recomp_register(0x007fb4e4u, (void*)bridge_UGameEngine_Init);
    recomp_register(0x0005e2f0u, (void*)bridge_DrawIndexedPrimitive);
    recomp_register(0x000e2066u, (void*)bridge_Present);
    recomp_register(0x0067e7a6u, (void*)bridge_Menu_Tick);
    recomp_register(0x0067e1eau, (void*)bridge_Menu_Exit);
}

} // extern "C"
