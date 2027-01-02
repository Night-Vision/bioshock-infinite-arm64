/**
 * engine_loop.cpp — Lifted FEngineLoop (PreInit, Init, Tick, Exit) for ARM64
 */
#include "engine_loop.h"
#include "file_manager.h"
#include "abi_compat.h"
#include "event_loop_sdl2.h"
#include "gl_context_sdl2.h"
#include "audio_coreaudio.h"

static FEngineLoop* g_active_loop = nullptr;

static void engine_on_quit(void) {
    if (g_active_loop) g_active_loop->request_exit();
}

bool FEngineLoop::pre_init(const char* gamedata_override) {
    if (bs_fs_init(gamedata_override) != 0) {
        return false;
    }
    if (!state_.engine_ini.load("..\\XGame\\Config\\DefaultEngineSteamworks.ini")) {
        return false;
    }

    state_.smooth_framerate = state_.engine_ini.get_bool("Engine.Engine", "bSmoothFrameRate", true);
    state_.min_smoothed_fps = state_.engine_ini.get_int("Engine.Engine", "MinSmoothedFrameRate", 22);
    state_.max_smoothed_fps = state_.engine_ini.get_int("Engine.Engine", "MaxSmoothedFrameRate", 60);
    state_.engine_ini.get_string("Engine.Engine", "NetworkDevice", state_.network_device);
    state_.startup_packages = state_.engine_ini.get_list("Engine.StartupPackages", "Package");
    state_.pre_initialized = true;
    return true;
}

bool FEngineLoop::init(const char* window_title, int width, int height, bool vsync) {
    if (!state_.pre_initialized) return false;
    g_active_loop = this;

    BioShockPlatformCallbacks cbs{};
    cbs.on_quit = engine_on_quit;
    if (bs_event_loop_init(&cbs) != 0) return false;

    BioShockGLConfig gl_cfg{};
    gl_cfg.title        = window_title;
    gl_cfg.width        = width;
    gl_cfg.height       = height;
    gl_cfg.fullscreen   = false;
    gl_cfg.core_profile = true;
    gl_cfg.vsync        = vsync ? 1 : 0;
    if (bs_gl_init(&gl_cfg) != 0) return false;

    if (!rhi_.init()) return false;
    bs_input_init();

    BioShockAudioConfig audio_cfg{};
    audio_cfg.sample_rate  = 48000.0;
    audio_cfg.in_channels  = 2;
    audio_cfg.out_channels = 2;
    audio_cfg.ring_frames  = 32768;
    if (bs_audio_init(&audio_cfg) == 0) {
        bs_audio_start();
    }

    state_.last_time_ns = bs_mach_time_ns();
    state_.initialized = true;
    return true;
}

bool FEngineLoop::tick(FEngineTickFn on_tick, void* user_data) {
    if (!state_.initialized || state_.requesting_exit) return false;

    bs_event_loop_pump_once();
    if (state_.requesting_exit) return false;

    bs_input_poll(&state_.input);

    uint64_t now_ns = bs_mach_time_ns();
    double raw_dt = (double)(now_ns - state_.last_time_ns) * 1e-9;
    state_.last_time_ns = now_ns;

    /* Clamp delta_seconds to [1/MaxSmoothedFrameRate, 1/MinSmoothedFrameRate] when sane */
    double max_dt = (state_.min_smoothed_fps > 0) ? (1.0 / (double)state_.min_smoothed_fps) : 0.1;
    if (raw_dt < 0.0) raw_dt = 0.0;
    if (raw_dt > max_dt) raw_dt = max_dt;
    state_.delta_seconds = raw_dt;
    state_.total_seconds += raw_dt;
    state_.frame_count++;

    if (on_tick) {
        on_tick(state_.delta_seconds, state_.input, rhi_, user_data);
    } else {
        rhi_.clear(0.05f, 0.1f, 0.18f, 1.0f);
        rhi_.present();
    }
    return !state_.requesting_exit;
}

void FEngineLoop::exit() {
    if (!state_.initialized) return;
    bs_audio_shutdown();
    bs_input_shutdown();
    rhi_.shutdown();
    bs_gl_shutdown();
    state_.initialized = false;
    if (g_active_loop == this) g_active_loop = nullptr;
}
