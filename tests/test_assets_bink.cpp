/**
 * test_assets_bink.cpp — Verify ARM64 file_manager + FFmpeg Bink stub against
 * real BioShock Infinite game assets in GameData/.
 */
#include "file_manager.h"
#include "bink_stub.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>

int main(void) {
    int rc = bs_fs_init(nullptr);
    assert(rc == 0);
    std::printf("[assets] GameData root: %s\n", bs_fs_gamedata_root());

    /* 1. Verify DefaultEngineSteamworks.ini (used by FEngineLoop::PreInit @ 0x0067caaa) */
    uint8_t* ini_data = nullptr;
    size_t   ini_size = 0;
    bool ok_ini = bs_fs_read_file("..\\XGame\\Config\\DefaultEngineSteamworks.ini",
                                  &ini_data, &ini_size);
    assert(ok_ini && ini_data != nullptr && ini_size > 0);
    std::printf("[assets] DefaultEngineSteamworks.ini: %zu bytes\n", ini_size);
    std::free(ini_data);

    /* 2. Verify real .bik movie decode via FFmpeg bink_stub */
    char bik_path[1024];
    bool ok_bik = bs_fs_resolve("..\\xgame\\movies\\BSI_AnimatedLogo_720p2997.bik",
                                bik_path, sizeof(bik_path));
    assert(ok_bik);

    BINK* bink = BinkOpen(bik_path, 0);
    assert(bink != nullptr);
    assert(bink->Width == 1280 && bink->Height == 720);
    assert(bink->Frames > 0);

    BINKFRAMEBUFFERS fb{};
    BinkGetFrameBuffersInfo(bink, &fb);
    assert(sizeof(BINKFRAMEBUFFERS) == 0x78);
    assert(fb.TotalFrames == 2);
    assert(fb.YABufferWidth == 1280 && fb.YABufferHeight == 720);
    assert(fb.cRcBBufferWidth == 640 && fb.cRcBBufferHeight == 360);
    assert(fb.Frames[0].YPlane.Allocate == 1 && fb.Frames[0].cRPlane.Allocate == 1 && fb.Frames[0].cBPlane.Allocate == 1);
    assert(fb.Frames[1].YPlane.Allocate == 1 && fb.Frames[1].cRPlane.Allocate == 1 && fb.Frames[1].cBPlane.Allocate == 1);

    BinkDoFrame(bink);
    BinkNextFrame(bink);
    assert(bink->FrameNum == 2);

    std::printf("[assets] Decoded %ux%u (%u frames) from %s\n",
                bink->Width, bink->Height, bink->Frames, bik_path);
    uint32_t expected_frames = bink->Frames;
    BinkClose(bink);

    /* 3. Verify BINKFROMMEMORY (0x04004400, exact flags passed by x86_sub_008e2634) */
    uint8_t* bik_data = nullptr;
    size_t   bik_size = 0;
    bool ok_mem = bs_fs_read_file("..\\xgame\\movies\\BSI_AnimatedLogo_720p2997.bik",
                                  &bik_data, &bik_size);
    assert(ok_mem && bik_data != nullptr && bik_size > 16);

    BINK* mem_bink = BinkOpen(reinterpret_cast<const char*>(bik_data), 0x04004400u);
    /* Wipe and free the caller buffer immediately to prove BINKFROMMEMORY owns its copy. */
    std::memset(bik_data, 0, bik_size);
    std::free(bik_data);
    bik_data = nullptr;
    assert(mem_bink != nullptr);
    assert(mem_bink->Width == 1280 && mem_bink->Height == 720);
    assert(mem_bink->Frames == expected_frames);
    assert(BinkDoFrame(mem_bink) == 1);
    const uint8_t* planes[3] = { nullptr, nullptr, nullptr };
    int32_t strides[3] = { 0, 0, 0 };
    assert(BinkGetDecodedPlanes(mem_bink, planes, strides) == 1);
    assert(planes[0] != nullptr && strides[0] >= 1280);
    BinkNextFrame(mem_bink);
    assert(mem_bink->FrameNum == 2);
    BinkGoto(mem_bink, 1, 0);
    assert(mem_bink->FrameNum == 1);
    assert(BinkDoFrame(mem_bink) == 1);
    BinkClose(mem_bink);

    /* 4. Reject invalid magic under BINKFROMMEMORY without crashing */
    const uint8_t bad_buf[64] = { 'N', 'O', 'P', 'E', 64, 0, 0, 0 };
    assert(BinkOpen(reinterpret_cast<const char*>(bad_buf), BINKFROMMEMORY) == nullptr);

    std::printf("PASS: test_assets_bink\n");
    return 0;
}
