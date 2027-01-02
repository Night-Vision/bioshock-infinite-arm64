# BioShock Infinite ARM64 Port

[![Apple Silicon CI](https://github.com/Night-Vision/bioshock-infinite-arm64/actions/workflows/build.yml/badge.svg)](https://github.com/Night-Vision/bioshock-infinite-arm64/actions/workflows/build.yml)

An unofficial Apple Silicon port of BioShock Infinite. It statically recompiles the original 32-bit x86 macOS Mach-O executable into C and runs it on ARM64 through a custom runtime, using SDL2, OpenGL 4.1, CoreAudio, and FFmpeg for windowing, rendering, audio, and video.

## Current status

As of 2026-12-31, the OpenGL 4.1 Core port and clean-room Steam release pipeline (Phase 1) are complete, and the native Apple Silicon Metal backend (`BS_BACKEND=metal`, Phase 2) is playable across the base game and DLCs at `68–116 FPS` on Apple M5 (`1710×1074` Direct, `6.1–12.0 ms` GPU time). The runner boots past the Bink intro movies, reaches the 3D Columbia main menu, and plays the base game plus Clash in the Clouds (`DLCA`), Burial at Sea Episode 1 (`DLCB`), and Episode 2 (`DLCC`) with live Steamworks (Cloud saves, achievements, and Shift+Tab overlay) and a clean exit (`eax=0`).

- Static lifting and import coverage are at 100%: `100,261 / 100,264` functions lift cleanly across `1,612` C shards with `0` reentry fallbacks (the `3` remaining sites are intentional `ud2`/`int3` assert traps from the original binary, plus `553` inline `div`/`idiv` divide-by-zero guards). All `1,047 / 1,047` callable `__IMPORT` stubs are wired with `0` unwired stubs, enforced by `tools/audit_thunk_map.py`.
- The clean-room local builder (`scripts/build_from_steam.sh`), standalone `.app` bundle with Steam Launch Options (`scripts/install.sh`), default `XEngine.ini` performance preset (`scripts/apply_perf_config.py`), and source-only release packager (`tools/make_release.sh`) are all in place.

### OpenGL 4.1 Core limits

Earlier and interior gameplay holds a `58.7 FPS` median (`glErr=0x0`, `0` page faults across `56,670` frames / `31.4M+` GL buffer maps). Heavy outdoor 3D scenes average `45.5 FPS` (`21.97 ms/frame`, `p95 gpu_ms = 15.35 ms`, `2.2%` GPU spikes over `16.67 ms`, `4.9%` of frames below `35 FPS`) with the default Apple Silicon `XEngine.ini` preset. Four constraints cap Apple's OpenGL 4.1 Core backend here:

- Menu presets stop at `High`: in `XCompat.ini`, `Very High` (`AppCompatBucket5`) and `Ultra` (`AppCompatBucket6`) require DirectX 11 / Shader Model 5 features (`EnableSM5ShadowSystem=TRUE`, `UseComputeShaderAmbientShadows=TRUE`). Because macOS OpenGL 4.1 predates compute shaders (OpenGL 4.3), Aspyr's Mac build caps `Graphics Quality -> Preset` at `High`. Individual `Ultra` sliders (`Texture Detail`, `Texture Filtering`, and `LOD`) are only available under `Graphics Quality -> Custom`.
- Present overhead eats nearly half of a 60 FPS budget: profiling with `BS_GPU_PROF=1` and `BS_FPS_LOG` on the tuned `XEngine.ini` preset breaks the `21.97 ms` outdoor average into `14.16 ms` CPU outside swap, `7.82 ms` inside Apple's `CGLFlushDrawable` OpenGL-over-Metal present path, and `10.48 ms` GPU time. A/B tests with direct `CGLFlushDrawable` bypasses and an extra client-side GL state cache (`FOpenGLDynamicRHI` already caches GL state) did not move that `~7.8 ms` floor.
- Deprecated OpenGL-over-Metal translation adds fixed per-frame cost: every draw call, buffer upload, shadow pass, and ambient-occlusion pass goes through Apple's deprecated OpenGL 4.1 layer without compute shaders.
- More memory will not raise FPS: `BS_POOL_MB=4096` (configurable up to `8192`) already lifts Aspyr's `768 MB` VRAM / `628 MB` `GTexturePoolSize` clamp enough to hold a level's resident textures in 64-bit host unified memory without mip thrash, while the 32-bit x86 guest address space is architecturally capped at 3–4 GB (`x86_arena.c` maps 3 GB). Frame time is bound by `CGLFlushDrawable`, driver translation, and GPU work, not texture pool size.

### Native Metal Backend (`BS_BACKEND=metal`, Phase 2 — active)

To break past OpenGL's `~7.8 ms` present floor, `BS_BACKEND=metal` (default remains `gl`) routes rendering through `src/gfx/` (`port_gfx`) using `CAMetalLayer`, in-process `glslang` + `SPIRV-Cross` GLSL 4.10 → MSL 2.4 translation (macOS 12+ compatible), and persistent MSL + `MTLBinaryArchive` disk caching (spec: [docs/specs/metal-backend.md](docs/specs/metal-backend.md), roadmap: [docs/wayfinder/metal-backend-map.md](docs/wayfinder/metal-backend-map.md)).

- **Verified live performance & stability**: `68–116 FPS` (`6.1–12.0 ms` GPU time, `8.6–14.6 ms` frame interval) on Apple M5 in Burial at Sea (`DLCC`) interior/outdoor/corridor scenes, with `0` shader translation failures, `0` MSL compile failures, `0` skipped draws, and `0` GL errors.
- **Parity fixes landed**: `precise::` math sanitizer eliminating HDR bloom blowouts, TBDR render-target feedback guards, GPU-timeline staged texture uploads fixing `MTLStorageModeShared` CPU/GPU races, and GPU-ordered zero-initialization of newly allocated render targets eliminating non-deterministic VRAM bleed.
- **Remaining before Milestone 4 sign-off**: One isolated POV-dependent visual artifact (blocky mint-green overlay on specific projector/light silhouettes — `F9` dumps a single frame to `/tmp/bs_metal_frame_dump.log`, and `F10` with `MTL_CAPTURE_ENABLED=1` captures `/tmp/bs_metal_capture.gputrace`), followed by full Base Game + `DLCA`/`DLCB`/`DLCC` frame-pacing verification and optional macOS 13+ MetalFX upscaling.

Earlier OpenGL performance and visual passes are documented in [docs/specs/spec-2026-12-27-perf-60fps.md](docs/specs/spec-2026-12-27-perf-60fps.md), [docs/specs/spec-2026-12-29-x86-call-cpu-hotpath.md](docs/specs/spec-2026-12-29-x86-call-cpu-hotpath.md), [docs/wayfinder/spec-visual-bugs-ultra-fidelity.md](docs/wayfinder/spec-visual-bugs-ultra-fidelity.md), and [docs/wayfinder/steam-mod-release-map.md](docs/wayfinder/steam-mod-release-map.md).

## Architecture

- **Static x86-to-C lifter (`recomp/lift_x86.py`, `recomp/lift_cleanroom.py`, `tools/auto_relift.py`):** Disassembles the i386 Mach-O binary with Capstone, recovers PIC switch and jump tables, and emits `1,612` C shards compiled at `-O2` (with optional ThinLTO). When testing hits an unlifted instruction or jump-table case, `tools/auto_relift.py` patches only the affected shard instead of rebuilding the whole set.
- **32-bit guest runtime and OS/ABI bridge (`src/recomp/`):** Maps a 3 GB guest address space inside a 64-bit ARM64 process (`x86_arena.c`) and enforces Darwin IA-32 16-byte stack alignment across guest callbacks and worker threads. Hot calls go through a low-load open-addressed table backed by a per-thread 2048-entry `X86BoundSlot` call cache (avoiding `_tlv_get_addr`), outlined miss/reentry paths, and direct import thunks (`recomp_runtime.c`). Host thunks cover Carbon, CoreFoundation (with O(1) `CFData` caching and `CFRelease` arena reclamation), POSIX, OpenGL, CoreAudio/Wwise, Bink, and Steamworks (`thunk_bridge.c`).
- **Graphics upload and texture pool path (`src/recomp/thunk_bridge.c`, `src/recomp/thunk_table_gen.c`):** The game locks 4 MiB dynamic vertex and index ring buffers roughly 450 times per frame without explicit range flushes. Naive shadow uploads pushed `1.7–2.4 GB/frame` (`8–10 FPS`); a 16 KiB dirty-page write-watch dropped uploads to `243 MB/s` (`~32 FPS`). Sampling showed `100%` of the remaining `15,568/s` `SIGSEGV`/`mprotect` faults (`8.79%` active CPU) came from `gen_memcpy`, so `gen_memcpy` writes now target a permanently writable host mirror with exact byte-range uploads. That cut upload bandwidth to `30–45 MB/s` with `0` page faults across `31.4M+` maps. Raising the texture pool clamp (`BS_POOL_MB=4096` default) stopped TFC mip thrashing at Ultra texture detail.
- **Steamworks bridge (`src/recomp/thunk_bridge.c`, `tools/run_with_steam.sh`):** Bridges `ISteamRemoteStorage` (Cloud saves), `ISteamUserStats` (achievements), `ISteamFriends`, `ISteamUtils`, `ISteamApps` (DLC detection), and `SteamAPI_ManualDispatch` callbacks via `dlsym`. Handles `GameOverlayActivated_t` to release and restore macOS relative mouse lock for the Shift+Tab overlay.
- **Platform layer (`src/platform/`, `src/stubs/`):** Replaces legacy macOS Carbon, CGL, and Bink calls with SDL2 windowing (VSync off by default, swap interval preserved across fullscreen transitions, shadowless fullscreen `NSWindow`), OpenGL 4.1 Core Profile, CoreAudio output, FFmpeg Bink decoding, coalesced relative mouse input backed by self-healing CoreGraphics cursor dissociation for 360° camera rotation, and macOS Press-and-Hold suppression for WASD movement.
- **Observability, testing, and packaging (`tests/`, `tools/`, `scripts/`):** Includes env-gated `p95`/`p99` frame-time, GPU timer, CSV FPS, and hitch telemetry (`BS_GPU_PROF=1`, `BS_FPS_LOG`, `BS_PERF_LOG=1`, `BS_HITCH_LOG=1`), an all-running-thread Mach CPU sampler (`BS_ALL_PROF=1`), differential SVG flamegraph tooling (`tools/flamegraph.py`), a background sampler (`tools/perf_watch.sh`), a thunk-address auditor (`tools/audit_thunk_map.py`), headless regression tests (`tests/test_r153_regressions.c`, `tests/test_auto_relift.py`, `tests/test_perf_config.py`), and a standalone `.app` installer (`scripts/install.sh`).

## Requirements

- Apple Silicon Mac running macOS 12 or later
- A legitimate Steam copy of BioShock Infinite for macOS
- Xcode command-line tools, CMake 3.24 or later, `pkg-config`, SDL2, FFmpeg, `simde`, `glslang`, and `spirv-cross` (Steamworks SDK is optional)

```bash
brew install cmake pkg-config sdl2 ffmpeg simde glslang spirv-cross
```

## Quick Start (Clean-Room Local Build + Steam Play)

Build and install the native ARM64 Steam mod in one command. `scripts/build_from_steam.sh` reads your Steam `BioShock3` binary read-only, lifts and compiles the runner locally, bundles `SDL2`/`FFmpeg`, installs `~/Applications/BioShockInfinite.app`, and applies the default Apple Silicon OpenGL `XEngine.ini` performance preset (saving a one-time `XEngine.ini.bak` backup; pass `--no-tune-config` to opt out):

```bash
brew install cmake pkg-config sdl2 ffmpeg simde glslang spirv-cross
./scripts/build_from_steam.sh
```

Paste the printed Launch Options line into Steam → **BioShock Infinite** → **Properties** → **General** → **Launch Options**:

```text
"/Users/<you>/Applications/BioShockInfinite.app/Contents/MacOS/BioShockInfinite" # %command%
```

See [docs/INSTALL.md](docs/INSTALL.md) for `--lto`, `--steam-dylib`, `--no-tune-config`, `BS_STEAM_OVERLAY=1`, `scripts/apply_perf_config.py`, and clean-room release packaging (`tools/make_release.sh`).

## Developer Build & Run

```bash
cmake -B build
cmake --build build --target x86_trap_runner -j"$(sysctl -n hw.ncpu)"
```

This produces `build/x86_trap_runner` (pass `-DBS_ENABLE_LTO=OFF` to `cmake` for faster local builds).

```bash
X86_ALARM=0 ./build/x86_trap_runner
```

To launch with live Steamworks integration (Steam Cloud saves, achievements, and Shift+Tab overlay):

```bash
./tools/run_with_steam.sh
```

The runner locates the original `BioShock3` executable from the first CLI argument, `BS_MACHO_PATH`, or the default Steam library path under `~/Library/Application Support/Steam/steamapps/common/BioShock Infinite/`, then switches into `Contents/GameData` before starting the guest.

Useful runtime flags (all diagnostics are off by default):

- `BS_BACKEND=gl|metal`: graphics backend (`gl` by default; `metal` enables the native Apple Silicon Metal renderer).
- `BS_MTL_CAPTURE_FRAME=<N>` / `F9` (Metal only): dump one full frame of clears, blits, draws, shader hashes, and bound textures to `/tmp/bs_metal_frame_dump.log`.
- `MTL_CAPTURE_ENABLED=1` + `F10` / `BS_MTL_GPUTRACE_FRAME=<N>` (Metal only): capture one frame to `/tmp/bs_metal_capture.gputrace` for Xcode GPU Debugger.
- `X86_ALARM=<seconds>`: watchdog timeout (defaults to `5`; set `0` for normal play).
- `BS_SKIP_INTROS=1`: skip Bink startup movies automatically (Space, Escape, Enter, or click skips the current movie).
- `BS_POOL_MB=<MB>`: override UE3 texture pool size (defaults to `4096`; set `0` to restore Aspyr's original `628 MB` clamp).
- `BS_VSYNC=0` or `BS_VSYNC=1`: override the swap-interval setting (defaults to `0` / VSync off).
- `BS_TARGET_FPS=<N>`: software frame cap (defaults to `60` when VSync is off; set `0` for uncapped).
- `BS_GPU_PROF=1` / `BS_FPS_LOG=<path.csv>`: log 1-second GPU/CPU frame breakdowns to `stderr` and per-frame CSV rows to `<path.csv>`.
- `BS_PERF_LOG=1` / `BS_HITCH_LOG=1`: print per-second FPS, `p95`/`p99` frame times, GL upload stats, and frame hitches to `stderr`.
- `BS_ALL_PROF=1`: sample all running threads via Mach `task_threads()` for CPU hotspot profiling.

## Tests

On a fresh clean-room checkout (before local lifting):

```bash
cmake -B build -DBS_ENABLE_LTO=OFF
cmake --build build -j"$(sysctl -n hw.ncpu)"
ctest --test-dir build -j4 --output-on-failure
python3 -m unittest -v tests/test_auto_relift.py tests/test_perf_config.py
bash tests/installer_contract.sh
```

After lifting your local Steam binary with `scripts/build_from_steam.sh`, shard-gated runtime tests are automatically enabled in CTest and the thunk-map audit can also be run:

```bash
python3 tools/audit_thunk_map.py
```

`tools/audit_thunk_map.py` must report `problems: 0` and `1047/1047 (100.0%, 0 unwired)`. Tests that require lifted shards or `capstone` are gated automatically by CMake when absent; in CI without a local Steam install, game-data-dependent cases are excluded.

## Install (manual)

```bash
scripts/find_gamedata.sh
scripts/install.sh --install \
  --app "$HOME/Applications/BioShockInfinite.app" \
  --runner "$PWD/build/x86_trap_runner"
```

Run `scripts/install.sh --app "$HOME/Applications/BioShockInfinite.app" --verify` to validate the bundle, or `--uninstall` to remove it. See [docs/INSTALL.md](docs/INSTALL.md) for all options.

## Legal

This is an unofficial project and is not affiliated with or endorsed by 2K Games, Irrational Games, or Valve. The repository contains no BioShock Infinite game assets, original executables, or Steam binaries. You must own a legitimate copy of the game to run it.

The [MIT license](LICENSE) covers the code and documentation in this repository only.
