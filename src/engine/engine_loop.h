/**
 * engine_loop.h — Lifted FEngineLoop (PreInit, Init, Tick, Exit) for ARM64
 *
 * Addresses mapped in BioShock3:
 *   - FEngineLoop::PreInit : 0x0067caaa
 *   - FEngineLoop::Init    : 0x0067dce0
 *   - FEngineLoop::Tick    : 0x0067e7a6
 *   - FEngineLoop::Exit    : 0x0067e1ea
 */
#pragma once
#include "config_ini.h"
#include "asl_rhi.h"
#include "input_sdl2.h"
#include <cstdint>
#include <string>
#include <vector>

struct FEngineLoopState {
    bool        pre_initialized = false;
    bool        initialized = false;
    bool        requesting_exit = false;
    FConfigIni  engine_ini;
    bool        smooth_framerate = false;
    int         min_smoothed_fps = 22;
    int         max_smoothed_fps = 120;
    std::string network_device;
    std::vector<std::string> startup_packages;

    uint64_t    frame_count = 0;
    uint64_t    last_time_ns = 0;
    double      delta_seconds = 0.0;
    double      total_seconds = 0.0;
    BioShockInputState input{};
};

typedef void (*FEngineTickFn)(double delta_seconds, const BioShockInputState& input,
                              ASLDevice& rhi, void* user_data);

class FEngineLoop {
public:
    bool pre_init(const char* gamedata_override = nullptr);
    bool init(const char* window_title = "BioShock Infinite (ARM64)",
              int width = 1280, int height = 720, bool vsync = true);
    bool tick(FEngineTickFn on_tick = nullptr, void* user_data = nullptr);
    void exit();

    void request_exit() { state_.requesting_exit = true; }
    const FEngineLoopState& state() const { return state_; }
    ASLDevice& rhi() { return rhi_; }

private:
    FEngineLoopState state_{};
    ASLDevice rhi_{};
};
