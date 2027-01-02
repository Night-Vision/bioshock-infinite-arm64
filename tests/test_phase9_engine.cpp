/**
 * test_phase9_engine.cpp — Verify full FEngineLoop::PreInit → Init → Tick → Exit
 * with ASLDevice RHI, SDL2 input/controller polling, and CoreAudio sink.
 */
#include "engine_loop.h"
#include "audio_coreaudio.h"
#include <cassert>
#include <cstdio>

static void sample_tick(double dt, const BioShockInputState& input,
                        ASLDevice& rhi, void* user_data) {
    (void)dt; (void)input;
    int* counter = (int*)user_data;
    (*counter)++;
    rhi.clear(0.05f, 0.15f, 0.25f, 1.0f);
    rhi.present();
}

int main(void) {
    FEngineLoop loop;
    assert(loop.pre_init(nullptr));
    assert(loop.init("Phase 9 Engine Test", 320, 240, false));

    /* Feed 256 stereo silence frames into CoreAudio ring buffer */
    float ch[256] = {0};
    const float* planes[2] = { ch, ch };
    assert(bs_audio_push_planar(planes, 256) == 256);

    int ticks = 0;
    for (int i = 0; i < 3; i++) {
        assert(loop.tick(sample_tick, &ticks));
    }
    assert(ticks == 3);
    assert(loop.state().frame_count == 3);

    std::printf("[phase9] FEngineLoop ticked %llu frames (gamepad=%s, mouse=(%d,%d))\n",
                (unsigned long long)loop.state().frame_count,
                loop.state().input.gamepad_connected ? "YES" : "NO",
                loop.state().input.mouse_x, loop.state().input.mouse_y);

    loop.exit();
    std::printf("PASS: test_phase9_engine\n");
    return 0;
}
