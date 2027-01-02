/**
 * test_phase7_ue3.cpp — Verify FEngineLoop::PreInit, .ini config inheritance,
 * .xxx/.upk NameTable + ImportTable + ExportTable parsing, and zlib decompression.
 */
#include "engine_loop.h"
#include "upk_package.h"
#include <zlib.h>
#include <cassert>
#include <cstdio>
#include <cstring>

int main(void) {
    /* 1. FEngineLoop::PreInit (0x0067caaa) */
    FEngineLoop loop;
    assert(loop.pre_init(nullptr));
    const FEngineLoopState& st = loop.state();
    assert(st.pre_initialized);
    assert(st.network_device == "OnlineSubsystemSteamworks.IpNetDriverSteamworks");
    assert(st.max_smoothed_fps == 120);
    assert(st.smooth_framerate == false);
    assert(!st.startup_packages.empty());
    std::printf("[phase7] FEngineLoop::PreInit OK (Net=%s, MaxFPS=%d, StartupPkgs=%zu)\n",
                st.network_device.c_str(), st.max_smoothed_fps, st.startup_packages.size());

    /* 2. Real BioShock Infinite cooked package (Achievements.xxx) */
    FUpkPackage pkg;
    assert(pkg.load_summary_and_names("..\\XGame\\CookedPCConsole_FR\\Achievements.xxx"));
    const FPackageSummary& s = pkg.summary();
    assert(s.magic == UE3_PACKAGE_MAGIC);
    assert(s.file_version == 727 && s.licensee_version == 75);
    assert(pkg.names().size() == 403);
    assert(pkg.imports().size() == 166);
    assert(pkg.exports().size() == 489);

    std::printf("[phase7] Achievements.xxx: names=%zu imports=%zu exports=%zu\n",
                pkg.names().size(), pkg.imports().size(), pkg.exports().size());
    std::printf("[phase7]   first import: %s.%s (%s)\n",
                pkg.name_at(pkg.imports()[0].class_package_idx),
                pkg.name_at(pkg.imports()[0].class_name_idx),
                pkg.name_at(pkg.imports()[0].object_name_idx));
    std::printf("[phase7]   first export: %s (size=%d, offset=0x%x)\n",
                pkg.name_at(pkg.exports()[0].object_name_idx),
                pkg.exports()[0].serial_size,
                pkg.exports()[0].serial_offset);

    /* 3. zlib decompress check */
    const char* msg = "BioShockInfiniteARM64_UE3_ChunkTest";
    uint8_t comp[128]{};
    uLongf comp_len = sizeof(comp);
    assert(compress(comp, &comp_len, (const Bytef*)msg, (uLong)std::strlen(msg) + 1) == Z_OK);
    uint8_t decomp[128]{};
    assert(FUpkPackage::zlib_decompress(comp, comp_len, decomp, sizeof(decomp)));
    assert(std::strcmp((const char*)decomp, msg) == 0);

    std::printf("PASS: test_phase7_ue3\n");
    return 0;
}
