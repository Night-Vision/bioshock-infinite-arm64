/**
 * main_arm64.cpp — BioShock Infinite ARM64 Unified Runtime (Phases 0–10)
 *
 * Boots via lifted FEngineLoop (PreInit → Init → Tick → Exit):
 *   1. Aspyr / QuickTime pre-init stubs (Phase 1)
 *   2. FEngineLoop::pre_init(): GameData + DefaultEngineSteamworks.ini (Phase 7)
 *   3. FEngineLoop::init(): SDL2 window/events + OpenGL 4.1 Core + ASLDevice RHI
 *      + SDL2 keyboard/mouse/gamepad + CoreAudio AudioUnit (Phases 2, 3, 5, 8, 9)
 *   4. Universal ARM64 Steamworks SDK (Phase 1)
 *   5. Startup.xxx & Engine.xxx UE3 package summary/name/import/export load (Phase 7/10)
 *   6. Deadline-paced Bink intro playback via ASLDevice + libswresample (Phase 6/8/10)
 */
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#include <SDL.h>
#include <cstdio>
#include <cstring>

#include "aspyr_stub.h"
#include "quicktime_stub.h"
#include "bink_stub.h"
#include "abi_compat.h"
#include "audio_coreaudio.h"
#include "file_manager.h"
#include "upk_package.h"
#include "engine_loop.h"
#if __has_include("steam/steam_api.h")
#include "steam/steam_api.h"
#endif
#include "x86_arena.h"
#include "recomp_runtime.h"
#include "thunk_bridge.h"
#include <cstdlib>

extern "C" {
    void bs_recomp_register_shards(void);
    void recomp_register_boot(void);
    void recomp_register_engine_boot(void);
    void recomp_register_menu(void);
    void recomp_register_gameplay(void);
    void bs_recomp_menu_set_max_frames(uint32_t frames);
}

struct BinkAppContext {
    BINK*    bink = nullptr;
    uint32_t prog = 0;
    uint32_t vbo  = 0;
    uint32_t ibo  = 0;
    uint32_t tex_y = 0;
    uint32_t tex_u = 0;
    uint32_t tex_v = 0;
    double   frame_dt = 1.0 / 30.0;
    double   next_frame_t = 0.0;
    bool     smoke_test = false;
    FEngineLoop* loop = nullptr;
};

static void bink_audio_sink_cb(const float* const* planes, uint32_t frame_count, void* user) {
    (void)user;
    bs_audio_push_planar(planes, frame_count);
}

static void upload_plane(uint32_t tex, uint32_t w, uint32_t h, int32_t stride, const uint8_t* data) {
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)w, (GLsizei)h, GL_RED, GL_UNSIGNED_BYTE, data);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

static void on_engine_tick(double dt, const BioShockInputState& input, ASLDevice& rhi, void* user) {
    (void)dt; (void)input;
    BinkAppContext* ctx = (BinkAppContext*)user;

    if (bs_input_key_down(SDL_SCANCODE_ESCAPE)) {
        ctx->loop->request_exit();
        return;
    }

    if (BinkDoFrame(ctx->bink)) {
        const uint8_t* planes[3] = {};
        int32_t strides[3] = {};
        if (BinkGetDecodedPlanes(ctx->bink, planes, strides)) {
            rhi.clear(0.0f, 0.0f, 0.0f, 1.0f);
            rhi.set_shader_program(ctx->prog);
            rhi.set_uniform_int(ctx->prog, "uTexY", 0);
            rhi.set_uniform_int(ctx->prog, "uTexU", 1);
            rhi.set_uniform_int(ctx->prog, "uTexV", 2);

            uint32_t w = ctx->bink->Width;
            uint32_t h = ctx->bink->Height;
            rhi.bind_texture(0, ctx->tex_y); upload_plane(ctx->tex_y, w, h, strides[0], planes[0]);
            rhi.bind_texture(1, ctx->tex_u); upload_plane(ctx->tex_u, (w + 1) / 2, (h + 1) / 2, strides[1], planes[1]);
            rhi.bind_texture(2, ctx->tex_v); upload_plane(ctx->tex_v, (w + 1) / 2, (h + 1) / 2, strides[2], planes[2]);

            const ASLVertexAttrib attribs[2] = { { 0, 2, 0 }, { 1, 2, 2 * sizeof(float) } };
            rhi.set_stream_source(ctx->vbo, 4 * sizeof(float), attribs, 2);
            rhi.set_indices(ctx->ibo, false);
            rhi.draw_indexed_primitive(ASL_PT_TRIANGLELIST, 0, 0, 2);
            rhi.present();
        }
        BinkNextFrame(ctx->bink);
    } else {
        BinkGoto(ctx->bink, 1, 0);
        ctx->next_frame_t = (double)bs_mach_time_ns() * 1e-9;
    }

    if (ctx->smoke_test) {
        ctx->loop->request_exit();
        return;
    }

    ctx->next_frame_t += ctx->frame_dt;
    double now_s = (double)bs_mach_time_ns() * 1e-9;
    double rem_ms = (ctx->next_frame_t - now_s) * 1000.0;
    if (rem_ms > 1.0) {
        SDL_Delay((uint32_t)rem_ms);
    } else if (rem_ms < -ctx->frame_dt * 1000.0) {
        ctx->next_frame_t = now_s;
    }
}

static int run_recomp_main(int argc, uint32_t max_frames) {
    if (bs_arena_init(256u * 1024u * 1024u) != 0) {
        std::fprintf(stderr, "[BioShock3_arm64] bs_arena_init failed\n");
        return 1;
    }
    const char* home = std::getenv("HOME");
    char bin_path[1024];
    std::snprintf(bin_path, sizeof(bin_path),
                  "%s/Library/Application Support/Steam/steamapps/common/"
                  "BioShock Infinite/BioShock3.app/Contents/MacOS/BioShock3",
                  home ? home : "");
    if (bs_arena_load_macho(bin_path) != 0) {
        std::fprintf(stderr, "[BioShock3_arm64] Failed to load BioShock3 Mach-O: %s\n", bin_path);
        bs_arena_shutdown();
        return 1;
    }

    recomp_register_thunks();
    bs_recomp_register_shards();
    recomp_register_boot();
    recomp_register_engine_boot();
    recomp_register_menu();
    recomp_register_gameplay();

    bs_recomp_menu_set_max_frames(max_frames);
    MEM32(0x01a3d510u) = 0;

    std::printf("[BioShock3_arm64] Booting lifted entry (0x0005b3a2, max_frames=%u)\n", max_frames);
    uint32_t rc = recomp_call2(0x0005b3a2u, (uint32_t)argc, 0);
    bs_arena_shutdown();
    return (int)rc;
}

int main(int argc, char** argv) {
    bool smoke_test = false;
    bool bink_only  = false;
    uint32_t recomp_frames = 0;
    const char* movie_arg = "..\\XGame\\Movies\\BSI_AnimatedLogo_720p2997.bik";
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--smoke-test") == 0) {
            smoke_test = true;
        } else if (std::strcmp(argv[i], "--bink") == 0) {
            bink_only = true;
        } else if (std::strcmp(argv[i], "--recomp-frames") == 0 && i + 1 < argc) {
            recomp_frames = (uint32_t)std::atoi(argv[++i]);
        } else if (argv[i][0] != '-') {
            movie_arg = argv[i];
        }
    }

    if (!smoke_test && !bink_only) {
        return run_recomp_main(argc, recomp_frames);
    }

    ShowAspyrGameGuide(0);
    EnterMovies();

    FEngineLoop loop;
    if (!loop.pre_init(nullptr)) {
        std::fprintf(stderr, "[BioShock3_arm64] FEngineLoop::pre_init failed\n");
        return 1;
    }
    if (!loop.init("BioShock Infinite (ARM64)", 1280, 720, true)) {
        std::fprintf(stderr, "[BioShock3_arm64] FEngineLoop::init failed\n");
        return 1;
    }
    BinkSetAudioOutputCallback(bink_audio_sink_cb, nullptr);

    std::printf("[BioShock3_arm64] GL_VERSION: %s\n", (const char*)glGetString(GL_VERSION));
    std::printf("[BioShock3_arm64] GLSL_VERSION: %s\n",
                (const char*)glGetString(GL_SHADING_LANGUAGE_VERSION));

#if __has_include("steam/steam_api.h")
    /* Steamworks ARM64 SDK */
    SteamErrMsg steam_err{};
    ESteamAPIInitResult steam_res = SteamAPI_InitEx(&steam_err);
    std::printf("[BioShock3_arm64] SteamAPI_InitEx result=%d (%s)\n",
                (int)steam_res,
                steam_res == k_ESteamAPIInitResult_OK ? "connected" : steam_err);
#else
    std::printf("[BioShock3_arm64] steam: absent\n");
#endif

    /* Phase 10: Load Startup.xxx, Engine.xxx & S_UI_MenuTest.xxx package metadata */
    const char* boot_pkgs[] = {
        "..\\XGame\\CookedPCConsole_FR\\Startup.xxx",
        "..\\XGame\\CookedPCConsole_FR\\Engine.xxx",
        "..\\XGame\\CookedPCConsole_FR\\S_UI_MenuTest.xxx",
    };
    for (const char* pkg_path : boot_pkgs) {
        FUpkPackage pkg;
        if (pkg.load_summary_and_names(pkg_path)) {
            std::printf("[BioShock3_arm64] Loaded %s (names=%zu, imports=%zu, exports=%zu)\n",
                        pkg_path, pkg.names().size(), pkg.imports().size(), pkg.exports().size());
        }
    }

    /* Open Bink intro & build ASLDevice YUV420P quad */
    char bik_path[1024];
    BINK* bink = nullptr;
    if (bs_fs_resolve(movie_arg, bik_path, sizeof(bik_path))) {
        bink = BinkOpen(bik_path, 0);
    }
    if (!bink) {
        std::fprintf(stderr, "[BioShock3_arm64] Failed to open Bink movie: %s\n", movie_arg);
        loop.exit();
        return 1;
    }

    const char* vs_src =
        "#version 150 core\n"
        "in vec2 aPos;\n"
        "in vec2 aUV;\n"
        "out vec2 vUV;\n"
        "void main() { vUV = aUV; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const char* fs_src =
        "#version 150 core\n"
        "in vec2 vUV;\n"
        "out vec4 fragColor;\n"
        "uniform sampler2D uTexY;\n"
        "uniform sampler2D uTexU;\n"
        "uniform sampler2D uTexV;\n"
        "void main() {\n"
        "    float y = texture(uTexY, vUV).r;\n"
        "    float u = texture(uTexU, vUV).r - 0.5;\n"
        "    float v = texture(uTexV, vUV).r - 0.5;\n"
        "    vec3 rgb = vec3(y + 1.402 * v, y - 0.344136 * u - 0.714136 * v, y + 1.772 * u);\n"
        "    fragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);\n"
        "}\n";

    ASLDevice& rhi = loop.rhi();
    uint32_t prog = rhi.create_shader_program(vs_src, fs_src);
    const float quad[] = {
        -1.0f,  1.0f, 0.0f, 0.0f,
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
    };
    const uint16_t indices[] = { 0, 1, 2, 0, 2, 3 };
    uint32_t vbo = rhi.create_vertex_buffer(quad, sizeof(quad));
    uint32_t ibo = rhi.create_index_buffer(indices, sizeof(indices));
    uint32_t ty = rhi.create_texture_2d(bink->Width, bink->Height, ASL_FMT_R8, nullptr, 0);
    uint32_t tu = rhi.create_texture_2d((bink->Width + 1) / 2, (bink->Height + 1) / 2, ASL_FMT_R8, nullptr, 0);
    uint32_t tv = rhi.create_texture_2d((bink->Width + 1) / 2, (bink->Height + 1) / 2, ASL_FMT_R8, nullptr, 0);

    BINKREALTIME rt{};
    BinkGetRealtime(bink, &rt, 0);

    BinkAppContext ctx{};
    ctx.bink         = bink;
    ctx.prog         = prog;
    ctx.vbo          = vbo;
    ctx.ibo          = ibo;
    ctx.tex_y        = ty;
    ctx.tex_u        = tu;
    ctx.tex_v        = tv;
    ctx.frame_dt     = (rt.FrameRate > 0) ? (double)rt.FrameRateDiv / (double)rt.FrameRate : (1.0 / 30.0);
    ctx.next_frame_t = (double)bs_mach_time_ns() * 1e-9;
    ctx.smoke_test   = smoke_test;
    ctx.loop         = &loop;

    std::printf("[BioShock3_arm64] Rendering %ux%u: %s\n", bink->Width, bink->Height, bik_path);
    while (loop.tick(on_engine_tick, &ctx)) {}

    rhi.destroy_texture(ty);
    rhi.destroy_texture(tu);
    rhi.destroy_texture(tv);
    rhi.destroy_buffer(vbo);
    rhi.destroy_buffer(ibo);
    rhi.destroy_shader_program(prog);
    BinkClose(bink);
#if __has_include("steam/steam_api.h")
    if (steam_res == k_ESteamAPIInitResult_OK) {
        SteamAPI_Shutdown();
    }
#endif
    loop.exit();
    std::printf("[BioShock3_arm64] Clean exit (frames=%llu, t=%.3fs)\n",
                (unsigned long long)loop.state().frame_count,
                loop.state().total_seconds);
    return 0;
}
