cmake_minimum_required(VERSION 3.24)
project(BioShockInfiniteARM64 LANGUAGES C CXX OBJCXX)

# ── Target: ARM64 macOS 12+ ──────────────────────────────────────────────────
set(CMAKE_OSX_ARCHITECTURES "arm64")
set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0")
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
# compile_commands.json for clangd/agent navigation over the 634 MB of generated C.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(BS_ENABLE_LTO "Enable ThinLTO for recompiled shards (pass -DBS_ENABLE_LTO=OFF for faster local builds)" ON)
if(BS_ENABLE_LTO)
    set(BS_RECOMP_OPT_FLAGS "-flto=thin" "-O2")
else()
    set(BS_RECOMP_OPT_FLAGS "-O2")
endif()

# ── pkg-config for FFmpeg & SDL2 ─────────────────────────────────────────────
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED libavformat libavcodec libavutil libswscale libswresample)
pkg_check_modules(SDL2 REQUIRED sdl2)

# ── Stub library (all platform shims) ───────────────────────────────────────
add_library(port_stubs STATIC
    src/stubs/bink_stub.c
    # src/stubs/augraph_replacement.c  ← add when implementing AVAudioEngine
)

target_compile_options(port_stubs PRIVATE -O2)
target_include_directories(port_stubs PUBLIC
    src/stubs
    ${FFMPEG_INCLUDE_DIRS}
)
target_link_directories(port_stubs PUBLIC ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(port_stubs PUBLIC ${FFMPEG_LIBRARIES})
target_compile_options(port_stubs PRIVATE ${FFMPEG_CFLAGS_OTHER})

# ── Platform library (Phase 2, 3 & 5: SDL2 window/GL + CoreAudio HAL sink) ───
add_library(port_platform STATIC
    src/platform/event_loop_sdl2.c
    src/platform/gl_context_sdl2.c
    src/platform/audio_coreaudio.c
    src/platform/input_sdl2.c
)

target_compile_options(port_platform PRIVATE -O2)
target_include_directories(port_platform PUBLIC
    src/platform
    ${SDL2_INCLUDE_DIRS}
)
target_link_directories(port_platform PUBLIC ${SDL2_LIBRARY_DIRS})
target_link_libraries(port_platform PUBLIC
    ${SDL2_LIBRARIES}
    "-framework AudioToolbox"
    "-framework CoreAudio"
    "-framework CoreFoundation"
    "-framework CoreGraphics"
)
target_compile_options(port_platform PRIVATE ${SDL2_CFLAGS_OTHER})

# ── Graphics dispatch library (Option B: GL 4.1 passthrough + Metal backend) ─
add_library(port_gfx STATIC
    src/gfx/gfx_dispatch.c
    src/gfx/gfx_gl.c
    src/gfx/gfx_shader_trans.cpp
    src/gfx/gfx_metal.mm
)
target_compile_options(port_gfx PRIVATE -O2)
set_source_files_properties(src/gfx/gfx_metal.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
target_include_directories(port_gfx PUBLIC src/gfx)
target_link_libraries(port_gfx PUBLIC
    port_platform
    "-framework Cocoa"
    "-framework Metal"
    "-framework QuartzCore"
    "-framework Foundation"
)
find_package(glslang QUIET HINTS /opt/homebrew/opt/glslang/lib/cmake/glslang /usr/local/opt/glslang/lib/cmake/glslang)
find_path(SPIRV_CROSS_INCLUDE_DIR spirv_msl.hpp HINTS /opt/homebrew/opt/spirv-cross/include/spirv_cross /usr/local/opt/spirv-cross/include/spirv_cross)
find_library(SPIRV_CROSS_MSL_LIB  spirv-cross-msl  HINTS /opt/homebrew/opt/spirv-cross/lib /usr/local/opt/spirv-cross/lib)
find_library(SPIRV_CROSS_GLSL_LIB spirv-cross-glsl HINTS /opt/homebrew/opt/spirv-cross/lib /usr/local/opt/spirv-cross/lib)
find_library(SPIRV_CROSS_CORE_LIB spirv-cross-core HINTS /opt/homebrew/opt/spirv-cross/lib /usr/local/opt/spirv-cross/lib)
if(glslang_FOUND AND SPIRV_CROSS_INCLUDE_DIR AND SPIRV_CROSS_MSL_LIB AND SPIRV_CROSS_GLSL_LIB AND SPIRV_CROSS_CORE_LIB)
    target_compile_definitions(port_gfx PRIVATE BS_HAVE_METAL_SHADER_TOOLS=1)
    target_include_directories(port_gfx PRIVATE ${SPIRV_CROSS_INCLUDE_DIR})
    target_link_libraries(port_gfx PUBLIC
        glslang::glslang
        glslang::glslang-default-resource-limits
        glslang::SPIRV
        ${SPIRV_CROSS_MSL_LIB}
        ${SPIRV_CROSS_GLSL_LIB}
        ${SPIRV_CROSS_CORE_LIB})
    message(STATUS "Metal shader translator: ENABLED (glslang + SPIRV-Cross)")
else()
    message(STATUS "Metal shader translator: disabled (install glslang + spirv-cross via Homebrew to enable)")
endif()

# ── Build flags ──────────────────────────────────────────────────────────────
# SIMDe: drop-in SSE→NEON (install: brew install simde)
find_path(SIMDE_INCLUDE_DIR simde/x86/avx.h
    HINTS /opt/homebrew/include /usr/local/include)
if(SIMDE_INCLUDE_DIR)
    target_include_directories(port_stubs PUBLIC ${SIMDE_INCLUDE_DIR})
    target_compile_definitions(port_stubs PUBLIC SIMDE_ENABLE_NATIVE_ALIASES)
    message(STATUS "SIMDe found at ${SIMDE_INCLUDE_DIR}")
else()
    message(WARNING "SIMDe not found. Install with: brew install simde")
endif()

# ── ARM64 Steamworks SDK (sdk/) ──────────────────────────────────────────────
set(STEAMWORKS_ROOT "${CMAKE_SOURCE_DIR}/sdk")
# Path used for the flat-API dylib once resolved; the RPATH below reads it.
set(STEAM_API_DYLIB_DIR "")
if(EXISTS "${STEAMWORKS_ROOT}/public/steam/steam_api.h")
    add_library(steam_api SHARED IMPORTED)
    set_target_properties(steam_api PROPERTIES
        IMPORTED_LOCATION "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
        INTERFACE_INCLUDE_DIRECTORIES "${STEAMWORKS_ROOT}/public")
    target_link_libraries(port_stubs PUBLIC steam_api)
    set(STEAM_API_DYLIB_DIR "${STEAMWORKS_ROOT}/redistributable_bin/osx")
    message(STATUS "Steamworks ARM64 SDK found at ${STEAMWORKS_ROOT}")
elseif(EXISTS "${CMAKE_BINARY_DIR}/libsteam_api.dylib")
    # Flat-API dylib supplied on disk (no sdk/ tree, no C headers). It exports the four
    # SteamAPI_* entry points thunk_table_gen.c needs, so the generated no-op stubs must NOT
    # also be compiled -- they are gated on `if(NOT TARGET steam_api)` further down, and
    # defining the target here is what excludes them.
    add_library(steam_api SHARED IMPORTED)
    set_target_properties(steam_api PROPERTIES
        IMPORTED_LOCATION "${CMAKE_BINARY_DIR}/libsteam_api.dylib")
    target_link_libraries(port_stubs PUBLIC steam_api)
    set(STEAM_API_DYLIB_DIR "${CMAKE_BINARY_DIR}")
    message(STATUS "Steam: linking the flat-API dylib at ${CMAKE_BINARY_DIR}/libsteam_api.dylib (no sdk/ headers)")
else()
    message(WARNING "Steamworks SDK not found at ${STEAMWORKS_ROOT} - building without Steam integration; the shipped x86_trap_runner works without it. To enable integration, supply your own SDK at ${STEAMWORKS_ROOT} (public/steam/steam_api.h).")
endif()

# ── Status summary ────────────────────────────────────────────────────────────
enable_testing()
add_executable(test_abi_simd tests/test_abi_simd.c)
target_link_libraries(test_abi_simd PRIVATE port_stubs port_platform)
if(TARGET steam_api AND STEAM_API_DYLIB_DIR)
    # copy_if_different is a no-op when the source and destination are the same file, which is
    # the flat-API case (the dylib already lives in build/, next to the test binary).
    add_custom_command(TARGET test_abi_simd POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_abi_simd>/libsteam_api.dylib")
endif()
add_test(NAME abi_simd COMMAND test_abi_simd)

add_executable(test_steam_init_contract tests/test_steam_init_contract.c)
add_test(NAME steam_init_contract
         COMMAND test_steam_init_contract ${CMAKE_SOURCE_DIR}/src/recomp/thunk_table_gen.c)

add_executable(test_steam_getters_contract tests/test_steam_getters_contract.c)
add_test(NAME steam_getters_contract
         COMMAND test_steam_getters_contract ${CMAKE_SOURCE_DIR}/src/recomp/thunk_bridge.c ${CMAKE_SOURCE_DIR}/src/recomp/thunk_table_gen.c)

add_test(NAME save_root_rewrite COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_save_root_rewrite.py)
add_test(NAME rstorage_contract COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_rstorage_contract.py)

add_test(NAME wwise_bank_open COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_wwise_bank_open.py)
add_test(NAME fsref_table COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_fsref_table.py)
add_test(NAME fscataloginfo_layout COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_fscataloginfo_layout.py)
add_test(NAME cfbundle_fn_ptr COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_cfbundle_fn_ptr.py)
add_test(NAME coreaudio_wwise_shims COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_coreaudio_wwise_shims.py)
add_test(NAME mouse_controls COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_mouse_controls.py)
add_test(NAME menu_fps_controls COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_menu_fps_controls.py)
add_test(NAME wasd_key_probes COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_wasd_key_probes.py)
add_test(NAME display_graphics_settings COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_display_graphics_settings.py)
add_test(NAME steam_dlc_contract COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_steam_dlc_contract.py)

add_executable(test_audio_coreaudio tests/test_audio_coreaudio.c)
target_link_libraries(test_audio_coreaudio PRIVATE port_platform)
add_test(NAME audio_coreaudio COMMAND test_audio_coreaudio)

add_executable(test_gfx_dispatch tests/test_gfx_dispatch.c)
target_link_libraries(test_gfx_dispatch PRIVATE port_gfx)
add_test(NAME gfx_dispatch COMMAND test_gfx_dispatch)

add_executable(test_metal_shader_trans tests/test_metal_shader_trans.c)
target_link_libraries(test_metal_shader_trans PRIVATE port_gfx)
add_test(NAME metal_shader_trans COMMAND test_metal_shader_trans)
set_tests_properties(metal_shader_trans PROPERTIES SKIP_RETURN_CODE 77)

# ── Engine library (Phase 6 & 7: Lifted UE3 / Aspyr subsystems) ──────────────
set(PORT_ENGINE_LIFTED_SRCS)
if(EXISTS "${CMAKE_SOURCE_DIR}/src/recomp/lifted_sample.c"
   AND EXISTS "${CMAKE_SOURCE_DIR}/src/recomp/lifted_boot.c"
   AND EXISTS "${CMAKE_SOURCE_DIR}/src/recomp/lifted_engine_boot.c")
    list(APPEND PORT_ENGINE_LIFTED_SRCS
        src/recomp/lifted_sample.c
        src/recomp/lifted_boot.c
        src/recomp/lifted_engine_boot.c)
else()
    # Clean-room source checkout: legacy Ghidra-lifted prototype files are omitted.
    set(CLEANROOM_LIFTED_STUBS "${CMAKE_CURRENT_BINARY_DIR}/cleanroom_lifted_stubs.c")
    file(WRITE "${CLEANROOM_LIFTED_STUBS}"
        "/* Generated by CMakeLists.txt for clean-room builds without legacy lifted_*.c. */\n"
        "void recomp_register_lifted(void) {}\n"
        "void recomp_register_boot(void) {}\n"
        "void recomp_register_engine_boot(void) {}\n")
    list(APPEND PORT_ENGINE_LIFTED_SRCS "${CLEANROOM_LIFTED_STUBS}")
endif()

add_library(port_engine STATIC
    src/engine/file_manager.cpp
    src/engine/config_ini.cpp
    src/engine/upk_package.cpp
    src/engine/engine_loop.cpp
    src/recomp/x86_arena.c
    src/recomp/recomp_runtime.c
    src/recomp/x86_diag.c
    src/recomp/x86_thunk_abi.c
    src/recomp/thunk_bridge.c
    src/recomp/thunk_table_gen.c
    src/recomp/thunk_coverage.c
    ${PORT_ENGINE_LIFTED_SRCS}
    src/recomp/recomp_menu_bridge.cpp
    src/recomp/recomp_gameplay_bridge.cpp
)
set_source_files_properties(src/recomp/recomp_runtime.c src/recomp/x86_arena.c src/recomp/x86_thunk_abi.c src/recomp/x86_diag.c src/recomp/thunk_bridge.c src/recomp/thunk_table_gen.c src/recomp/thunk_coverage.c ${PORT_ENGINE_LIFTED_SRCS}
    PROPERTIES COMPILE_OPTIONS "${BS_RECOMP_OPT_FLAGS}")
target_include_directories(port_engine PUBLIC src/engine src/recomp)
target_link_libraries(port_engine PUBLIC z port_rhi port_gfx port_platform port_stubs "-framework CoreFoundation")
if(NOT TARGET steam_api)
    # thunk_table_gen.c and thunk_bridge.c reference the Steam flat-C API; supply offline no-ops
    # when no SDK or libsteam_api.dylib is present. Generated in build/, never shipped as a Steam binary.
    set(STEAM_OFFLINE_STUBS "${CMAKE_CURRENT_BINARY_DIR}/steam_stubs_no_sdk.c")
    file(WRITE "${STEAM_OFFLINE_STUBS}"
        "/* Generated by CMakeLists.txt - no Steam SDK present. */\n"
        "#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n"
        "bool SteamAPI_InitSafe(void) { return false; }\n"
        "void SteamAPI_Shutdown(void) {}\n"
        "void SteamAPI_RunCallbacks(void) {}\n"
        "uint32_t SteamAPI_RestartAppIfNecessary(uint32_t id) { (void)id; return 0; }\n"
        "void* SteamAPI_SteamUser_v023(void) { return NULL; }\n"
        "int SteamAPI_ISteamUser_BLoggedOn(void* self) { (void)self; return 0; }\n"
        "unsigned SteamAPI_ISteamUser_GetHSteamUser(void* self) { (void)self; return 0; }\n"
        "unsigned long long SteamAPI_ISteamUser_GetSteamID(void* self) { (void)self; return 0; }\n"
        "void* SteamAPI_SteamFriends_v018(void) { return NULL; }\n"
        "const char* SteamAPI_ISteamFriends_GetPersonaName(void* self) { (void)self; return \"Player\"; }\n")
    target_sources(port_engine PRIVATE "${STEAM_OFFLINE_STUBS}")
endif()

# ── Sharded Recompiled Code + ThinLTO Cache (Stage R6) ─────────────────────
if(APPLE AND BS_ENABLE_LTO)
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/lto_cache")
    add_link_options("-Wl,-cache_path_lto,${CMAKE_BINARY_DIR}/lto_cache")
endif()
file(GLOB RECOMP_SHARDS "${CMAKE_SOURCE_DIR}/src/recomp/shards/*.c")
if(RECOMP_SHARDS)
    add_library(port_recomp_shards STATIC ${RECOMP_SHARDS})
    target_include_directories(port_recomp_shards PUBLIC src/recomp src/stubs)
    target_compile_options(port_recomp_shards PRIVATE ${BS_RECOMP_OPT_FLAGS} -g0 -Wno-int-conversion -Wno-incompatible-pointer-types -Wno-unused-value -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast)
    if(BS_ENABLE_LTO)
        include(CheckIPOSupported)
        check_ipo_supported(RESULT ipo_ok LANGUAGES C)
        if(ipo_ok)
            set_target_properties(port_recomp_shards PROPERTIES INTERPROCEDURAL_OPTIMIZATION ON)
        endif()
    endif()
    # 27 KB, three TUs. Stays PUBLIC: it defines bs_recomp_register_shards, which several targets'
    # bootstrap path references (BioShock3_arm64, test_stage_r6_lifter, test_stage_x86_lifter).
    target_link_libraries(port_engine PUBLIC port_recomp_shards)
else()
    set(CLEANROOM_SHARDS_STUB "${CMAKE_CURRENT_BINARY_DIR}/cleanroom_shards_stub.c")
    file(WRITE "${CLEANROOM_SHARDS_STUB}"
        "/* Generated by CMakeLists.txt for clean-room builds without src/recomp/shards/. */\n"
        "void bs_recomp_register_shards(void) {}\n")
    target_sources(port_engine PRIVATE "${CLEANROOM_SHARDS_STUB}")
endif()

file(GLOB X86_SHARDS "${CMAKE_SOURCE_DIR}/src/recomp/x86_shards/*.c")
if(X86_SHARDS)
    add_library(port_x86_shards STATIC ${X86_SHARDS})
    target_include_directories(port_x86_shards PUBLIC src/recomp src/stubs)
    target_compile_options(port_x86_shards PRIVATE ${BS_RECOMP_OPT_FLAGS} -g0 -Wno-parentheses-equality)
else()
    set(CLEANROOM_X86_SHARDS_STUB "${CMAKE_CURRENT_BINARY_DIR}/cleanroom_x86_shards_stub.c")
    file(WRITE "${CLEANROOM_X86_SHARDS_STUB}"
        "/* Generated by CMakeLists.txt for clean-room builds without src/recomp/x86_shards/. */\n"
        "void bs_recomp_register_x86_shards(void) {}\n")
    target_sources(port_engine PRIVATE "${CLEANROOM_X86_SHARDS_STUB}")
endif()

# ── Measured slow TUs: -O1 instead of -O2 ──────────────────────────────────
# After the PIC jump-table + reentry-fallback sweep (99.981% clean), 10 of the original 13
# slow shards (including x86_shard_086: 104.5 s -> 2.19 s) compile in 0.8-2.5 s at -O2.
# Only these 3 shards still take 7.5-29.9 s standalone at -O2; keep them at -O1.
# Regenerate the list (a re-lift invalidates it):
#   for f in src/recomp/x86_shards/*.c; do awk -v F="$f" '/^void x86_sub_/{if(n>m)m=n; n=0; next}{n++}
#     END{if(m>5000) print m, F}' "$f"; done | sort -rn | head -20
set(BIOSHOCK_SLOW_SHARD_TUS
    x86_shard_151 x86_shard_150 x86_shard_152)
foreach(slow_shard_tu ${BIOSHOCK_SLOW_SHARD_TUS})
    set_source_files_properties("${CMAKE_SOURCE_DIR}/src/recomp/x86_shards/${slow_shard_tu}.c"
        PROPERTIES COMPILE_OPTIONS "-O1")
endforeach()

# ── RHI library (Phase 8: Aspyr ASL D3D9-on-OpenGL 4.1 Core) ────────────────
add_library(port_rhi STATIC
    src/rhi/asl_rhi.cpp
)
target_include_directories(port_rhi PUBLIC src/rhi)
target_link_libraries(port_rhi PUBLIC port_platform "-framework OpenGL")

# ── Phase 6: ARM64 Integration Harness ───────────────────────────────────────
# main_arm64.cpp uses the Steam SDK when present; builds without it otherwise.
add_executable(BioShock3_arm64 src/main_arm64.cpp)
target_link_libraries(BioShock3_arm64 PRIVATE
    port_stubs
    port_platform
    port_engine
    "-framework OpenGL"
)
if(TARGET steam_api)
    target_link_libraries(BioShock3_arm64 PRIVATE steam_api)
    add_custom_command(TARGET BioShock3_arm64 POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:BioShock3_arm64>/libsteam_api.dylib")
endif()
add_test(NAME integration_smoke COMMAND BioShock3_arm64 --smoke-test)

add_executable(test_assets_bink tests/test_assets_bink.cpp)
target_link_libraries(test_assets_bink PRIVATE port_engine port_stubs)
if(TARGET steam_api)
    add_custom_command(TARGET test_assets_bink POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_assets_bink>/libsteam_api.dylib")
endif()
add_test(NAME assets_bink COMMAND test_assets_bink)

add_executable(test_phase7_ue3 tests/test_phase7_ue3.cpp)
target_link_libraries(test_phase7_ue3 PRIVATE port_engine)
add_test(NAME phase7_ue3 COMMAND test_phase7_ue3)

add_executable(test_phase8_rhi tests/test_phase8_rhi.cpp)
target_link_libraries(test_phase8_rhi PRIVATE port_rhi)
add_test(NAME phase8_rhi COMMAND test_phase8_rhi)

add_executable(test_phase9_engine tests/test_phase9_engine.cpp)
target_link_libraries(test_phase9_engine PRIVATE port_engine)
if(TARGET steam_api)
    add_custom_command(TARGET test_phase9_engine POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_phase9_engine>/libsteam_api.dylib")
endif()
add_test(NAME phase9_engine COMMAND test_phase9_engine)

add_executable(test_recomp_arena tests/test_recomp_arena.c)
target_link_libraries(test_recomp_arena PRIVATE port_engine)
if(TARGET steam_api)
    add_custom_command(TARGET test_recomp_arena POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_recomp_arena>/libsteam_api.dylib")
endif()
if(TARGET port_recomp_shards)
    add_test(NAME recomp_arena COMMAND test_recomp_arena)
endif()

add_executable(test_stage_r4_boot tests/test_stage_r4_boot.cpp)
target_link_libraries(test_stage_r4_boot PRIVATE port_engine)
if(TARGET steam_api)
    add_custom_command(TARGET test_stage_r4_boot POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_stage_r4_boot>/libsteam_api.dylib")
endif()
if(TARGET port_recomp_shards)
    add_test(NAME stage_r4_boot COMMAND test_stage_r4_boot)
endif()

add_executable(test_stage_r5_thunks tests/test_stage_r5_thunks.c)
target_link_libraries(test_stage_r5_thunks PRIVATE port_engine)
if(TARGET steam_api)
    add_custom_command(TARGET test_stage_r5_thunks POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_stage_r5_thunks>/libsteam_api.dylib")
endif()
add_test(NAME stage_r5_thunks COMMAND test_stage_r5_thunks)

add_executable(test_stage_r6_lifter tests/test_stage_r6_lifter.c)
target_link_libraries(test_stage_r6_lifter PRIVATE port_engine)
if(TARGET steam_api)
    add_custom_command(TARGET test_stage_r6_lifter POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_stage_r6_lifter>/libsteam_api.dylib")
endif()
if(TARGET port_recomp_shards)
    add_test(NAME stage_r6_lifter COMMAND test_stage_r6_lifter)
endif()
add_test(NAME stage_r6_lifter_py COMMAND python3 -c
    "import sys; sys.path.insert(0, '${CMAKE_SOURCE_DIR}/recomp'); import lift_ghidra as l; \
_, c = l.rewrite_ghidra_c('int __thiscall FUN_00010000(int *p) { FUN_00020000(1, 2); return (**(code **)(*p + 0x10))(p, 42); }', 'FUN_00010000'); \
assert 'recomp_call2(0x00020000u' in c and 'recomp_call2(' in c and '__thiscall' not in c, c")

# BS_FLOWC census parser: feeds the fixture log and asserts one UXPressStartScreen is counted.
add_test(NAME stage_flowc_census COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_flowc_census.py
         ${CMAKE_SOURCE_DIR}/tests/fixtures/flowc_census.log)

execute_process(COMMAND python3 -c "import capstone" RESULT_VARIABLE BS_HAS_CAPSTONE OUTPUT_QUIET ERROR_QUIET)
if(BS_HAS_CAPSTONE EQUAL 0)
    add_test(NAME stage_lifter_pic_jt COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_lifter_pic_jt.py)
    add_test(NAME stage_lifter_sizes COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_lifter_sizes.py)
    add_test(NAME stage_lifter_cfg COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_lifter_cfg.py)
    add_test(NAME stage_lifter_esp_verify COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_lifter_esp_verify.py)
    add_test(NAME stage_lifter_insn_semantics COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_lifter_insn_semantics.py)
    add_test(NAME stage_lifter_insn_seeds COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_lifter_insn_seeds.py)
else()
    message(STATUS "Python capstone not found; skipping 6 lifter unit tests (install with: pip install capstone)")
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/build/import_map.tsv" OR EXISTS "${CMAKE_SOURCE_DIR}/analysis/import_stubs.txt")
    add_test(NAME stage_thunk_address_map COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/audit_thunk_map.py)
endif()

# Installer contract: fixture-only POSIX sh harness; no game data is copied or modified.
add_test(NAME stage_installer_contract
    COMMAND sh "${CMAKE_SOURCE_DIR}/tests/installer_contract.sh")
set_tests_properties(stage_installer_contract PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_stage_r7_preinit tests/test_stage_r7_preinit.cpp)
target_link_libraries(test_stage_r7_preinit PRIVATE port_engine)
if(TARGET steam_api)
    add_custom_command(TARGET test_stage_r7_preinit POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_stage_r7_preinit>/libsteam_api.dylib")
endif()
if(TARGET port_recomp_shards)
    add_test(NAME stage_r7_preinit COMMAND test_stage_r7_preinit)
endif()

add_executable(test_stage_r8_menu tests/test_stage_r8_menu.cpp)
target_link_libraries(test_stage_r8_menu PRIVATE port_engine)
if(TARGET steam_api)
    add_custom_command(TARGET test_stage_r8_menu POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_stage_r8_menu>/libsteam_api.dylib")
endif()
if(TARGET port_recomp_shards)
    add_test(NAME stage_r8_menu COMMAND test_stage_r8_menu)
endif()

add_executable(test_stage_r9_gameplay tests/test_stage_r9_gameplay.cpp)
target_link_libraries(test_stage_r9_gameplay PRIVATE port_engine)
if(TARGET steam_api)
    add_custom_command(TARGET test_stage_r9_gameplay POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_stage_r9_gameplay>/libsteam_api.dylib")
endif()
if(TARGET port_recomp_shards)
    add_test(NAME stage_r9_gameplay COMMAND test_stage_r9_gameplay)
endif()

add_executable(test_stage_r10_arena_threads tests/test_stage_r10_arena_threads.c)
target_link_libraries(test_stage_r10_arena_threads PRIVATE port_engine)
if(TARGET steam_api)
    add_custom_command(TARGET test_stage_r10_arena_threads POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_stage_r10_arena_threads>/libsteam_api.dylib")
endif()
add_test(NAME stage_r10_arena_threads COMMAND test_stage_r10_arena_threads)

add_executable(test_stage_r11_thunks tests/test_stage_r11_thunks.c)
target_link_libraries(test_stage_r11_thunks PRIVATE port_engine)
if(TARGET steam_api)
    add_custom_command(TARGET test_stage_r11_thunks POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_stage_r11_thunks>/libsteam_api.dylib")
endif()
add_test(NAME stage_r11_thunks COMMAND test_stage_r11_thunks)

add_executable(test_stage_r12_real_menu tests/test_stage_r12_real_menu.cpp)
target_link_libraries(test_stage_r12_real_menu PRIVATE port_engine)
if(TARGET steam_api)
    add_custom_command(TARGET test_stage_r12_real_menu POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_stage_r12_real_menu>/libsteam_api.dylib")
endif()
if(TARGET port_recomp_shards)
    add_test(NAME stage_r12_real_menu COMMAND test_stage_r12_real_menu)
endif()
add_test(NAME stage_r14_unified_boot COMMAND BioShock3_arm64 --recomp-frames 2)

add_executable(test_stage_x86_lifter tests/test_stage_x86_lifter.c)
# The only non-runner target that references the shard registry (verified with nm -u).
target_link_libraries(test_stage_x86_lifter PRIVATE port_engine)
if(TARGET port_x86_shards)
    target_link_libraries(test_stage_x86_lifter PRIVATE port_recomp_shards port_x86_shards)
endif()
if(TARGET steam_api)
    add_custom_command(TARGET test_stage_x86_lifter POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_stage_x86_lifter>/libsteam_api.dylib")
endif()
if(TARGET port_x86_shards)
    add_test(NAME stage_x86_lifter COMMAND test_stage_x86_lifter)
endif()

add_executable(test_gl_profile tests/test_gl_profile.c)
target_link_libraries(test_gl_profile PRIVATE port_platform)
add_test(NAME stage_gl_profile COMMAND test_gl_profile)

add_executable(test_r153_regressions tests/test_r153_regressions.c)
target_link_libraries(test_r153_regressions PRIVATE port_engine)
if(TARGET steam_api)
    add_custom_command(TARGET test_r153_regressions POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${STEAM_API_DYLIB_DIR}/libsteam_api.dylib"
            "$<TARGET_FILE_DIR:test_r153_regressions>/libsteam_api.dylib")
endif()
add_test(NAME r153_regressions COMMAND test_r153_regressions)
add_test(NAME sse_scalar_lanes COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_sse_scalar_lanes.py)
add_test(NAME flamegraph COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/test_flamegraph.py)

# ── Phase P6: guest runner as a first-class target ───────────────────────────
# Replaces the hand-maintained build/link_runner.sh. The runner entry point, the two hand-carried
# extra shards and src/recomp/extra_shards2/*.c (which are re-lifted individually) are compiled here;
# the ThinLTO cache is preserved so relinks stay incremental.
# These sources live under src/ on purpose: build/ is disposable (see docs/AGENTS.md section 2).
file(GLOB P6_EXTRA2_SHARDS CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/recomp/extra_shards2/*.c")
set(P6_EXTRA_SHARD_SRCS)
if(EXISTS "${CMAKE_SOURCE_DIR}/src/recomp/extra_shards/x86_shard_000.c")
    list(APPEND P6_EXTRA_SHARD_SRCS
        src/recomp/extra_shards/x86_shard_000.c
        src/recomp/extra_shards/x86_shard_900.c
        src/recomp/extra_shards/x86_shard_901.c
        src/recomp/extra_shards/x86_shard_902.c
        src/recomp/extra_shards/x86_shard_903.c
        src/recomp/extra_shards/x86_shard_904.c
        src/recomp/extra_shards/extra2_reg.c
        ${P6_EXTRA2_SHARDS})
else()
    # Clean-room source checkout: extra_shards/ are omitted; all functions are lifted locally
    # into src/recomp/x86_shards/ by recomp/lift_cleanroom.py.
    set(CLEANROOM_EXTRA_STUBS "${CMAKE_CURRENT_BINARY_DIR}/cleanroom_extra_stubs.c")
    file(WRITE "${CLEANROOM_EXTRA_STUBS}"
        "/* Generated by CMakeLists.txt for clean-room builds without extra_shards/. */\n"
        "void bs_register_x86_extra_000(void) {}\n"
        "void bs_register_x86_extra_002(void) {}\n")
    list(APPEND P6_EXTRA_SHARD_SRCS "${CLEANROOM_EXTRA_STUBS}")
endif()
add_executable(x86_trap_runner
    src/runner/x86_trap.c
    ${P6_EXTRA_SHARD_SRCS})
target_include_directories(x86_trap_runner PRIVATE
    src src/recomp src/stubs src/engine src/platform src/rhi)
target_compile_options(x86_trap_runner PRIVATE -O2 -Wno-parentheses-equality)
target_link_directories(x86_trap_runner PRIVATE ${FFMPEG_LIBRARY_DIRS} ${SDL2_LIBRARY_DIRS})
target_link_libraries(x86_trap_runner PRIVATE
    port_engine port_rhi port_platform port_stubs z
    ${SDL2_LIBRARIES}
    ${FFMPEG_LIBRARIES}
    "-framework OpenGL" "-framework AudioToolbox" "-framework CoreAudio"
    "-framework CoreFoundation" "-framework IOKit")
if(TARGET port_recomp_shards)
    target_link_libraries(x86_trap_runner PRIVATE port_recomp_shards)
endif()
if(TARGET port_x86_shards)
    target_link_libraries(x86_trap_runner PRIVATE port_x86_shards)
endif()
if(TARGET steam_api)
    target_link_libraries(x86_trap_runner PRIVATE steam_api)
endif()
if(APPLE AND BS_ENABLE_LTO)
    target_link_options(x86_trap_runner PRIVATE
        "-Wl,-cache_path_lto,${CMAKE_BINARY_DIR}/lto_cache")
endif()
set_target_properties(x86_trap_runner PROPERTIES
    BUILD_RPATH_USE_LINK_PATH TRUE
    BUILD_RPATH "/opt/homebrew/lib")
if(TARGET steam_api AND STEAM_API_DYLIB_DIR)
    # The runner chdir()s into GameData, so a relative or cwd-relative lookup would fail; the
    # link-time directory alone is not enough either (it is an absolute build path).
    # @executable_path resolves against the binary's own location, which is where the dylib
    # sits (build/), so it survives the cwd change and a relocated tree.
    set_property(TARGET x86_trap_runner APPEND PROPERTY BUILD_RPATH
        "@executable_path" "${STEAM_API_DYLIB_DIR}")
    set_property(TARGET x86_trap_runner APPEND PROPERTY INSTALL_RPATH
        "@executable_path")
endif()

message(STATUS "")
message(STATUS "BioShock Infinite ARM64 Port Workspace")
message(STATUS "  Target arch     : arm64-apple-macos${CMAKE_OSX_DEPLOYMENT_TARGET}")
message(STATUS "  ThinLTO         : ${BS_ENABLE_LTO}")
message(STATUS "  FFmpeg libs     : ${FFMPEG_LIBRARIES}")
message(STATUS "  SDL2 libs       : ${SDL2_LIBRARIES}")
message(STATUS "")
