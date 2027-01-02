# BioShock Infinite ARM64 Port

[![Apple Silicon CI](https://github.com/Night-Vision/bioshock-infinite-arm64/actions/workflows/build.yml/badge.svg)](https://github.com/Night-Vision/bioshock-infinite-arm64/actions/workflows/build.yml)

An unofficial Apple Silicon port of BioShock Infinite for macOS. It statically recompiles the original 32-bit x86 Mach-O executable into C and runs it natively on ARM64 using SDL2, CoreAudio, FFmpeg, and either OpenGL 4.1 (default) or a native Metal backend.

## Current status

The base game, Clash in the Clouds (`DLCA`), Burial at Sea Episode 1 (`DLCB`), and Burial at Sea Episode 2 (`DLCC`) all boot past the Bink intro movies, play natively on Apple Silicon, and exit cleanly (`eax=0`). Live Steamworks integration (Cloud saves, achievements, and Shift+Tab overlay) works when you supply the Steamworks SDK.

- **Lifting and imports (100%):** `100,261 / 100,264` functions lift cleanly across `1,612` C shards with `0` reentry fallbacks. The remaining `3` sites are intentional `ud2`/`int3` assert traps from the original binary, alongside `553` inline `div`/`idiv` divide-by-zero guards. All `1,047 / 1,047` callable `__IMPORT` stubs are wired (`0` unwired), verified by `tools/audit_thunk_map.py`.
- **OpenGL 4.1 Core (default, Phase 1 complete):** Holds a `58.7 FPS` median in earlier and interior gameplay (`glErr=0x0`, `0` page faults across `56,670` frames and `31.4M+` GL buffer maps), averaging `45.5 FPS` in heavy outdoor scenes.
- **Native Metal (`BS_BACKEND=metal`, Phase 2 active):** Playable at `68–116 FPS` (`6.1–12.0 ms` GPU time, `8.6–14.6 ms` frame interval) on Apple M5 (`1710×1074` Direct) in Burial at Sea (`DLCC`), with `0` shader translation or MSL compile failures, `0` skipped draws, and `0` GL errors.

## Requirements

- Apple Silicon Mac running macOS 12 or later
- A legitimate Steam copy of BioShock Infinite for macOS
- Xcode Command Line Tools (`xcode-select --install`) and Homebrew dependencies:

```bash
brew install cmake pkg-config sdl2 ffmpeg simde glslang spirv-cross
```

## Quick start (clean-room build + Steam play)

Build and install the native ARM64 app in one command:

```bash
./scripts/build_from_steam.sh
```

`scripts/build_from_steam.sh` reads your Steam `BioShock3` binary read-only (never copying or modifying game files), sets up a local Python venv in `build/.lift_venv` for `capstone` if needed, extracts Mach-O stub tables into `analysis/`, lifts and compiles the native runner, bundles `SDL2` and `FFmpeg` into `~/Applications/BioShockInfinite.app`, and applies the default Apple Silicon `XEngine.ini` preset (saving a one-time `XEngine.ini.bak` backup; pass `--no-tune-config` to skip).

Out of the box, the clean-room build runs offline using the built-in Steam stub layer because Valve's Steamworks SDK cannot be redistributed here. To enable live Steam Cloud saves, achievements, and Shift+Tab overlay, supply your own Steamworks SDK in `sdk/` or pass `--steam-dylib /path/to/libsteam_api.dylib`.

When the build finishes, paste the printed Launch Options line into Steam → **BioShock Infinite** → **Properties** → **General** → **Launch Options**:

```text
"/Users/<you>/Applications/BioShockInfinite.app/Contents/MacOS/BioShockInfinite" # %command%
```

See [docs/INSTALL.md](docs/INSTALL.md) for `--lto`, `--steam-dylib`, `--no-tune-config`, `BS_STEAM_OVERLAY=1`, `scripts/apply_perf_config.py`, and clean-room release packaging (`tools/make_release.sh`).

## Developer build and run

On a fresh checkout, lift your local Steam `BioShock3` binary first so `src/recomp/x86_shards/` and `analysis/` are populated (otherwise CMake links an empty clean-room stub that only compiles for CI and unit tests):

```bash
./scripts/build_from_steam.sh --skip-install
```

After lifting once, you can reconfigure and rebuild `build/x86_trap_runner` directly (pass `-DBS_ENABLE_LTO=OFF` for faster incremental builds):

```bash
cmake -B build -DBS_ENABLE_LTO=OFF
cmake --build build --target x86_trap_runner -j"$(sysctl -n hw.ncpu)"
X86_ALARM=0 ./build/x86_trap_runner
```

To launch with live Steamworks integration (requires `sdk/` or `libsteam_api.dylib`):

```bash
./tools/run_with_steam.sh
```

The runner locates `BioShock3` from the first CLI argument, `BS_MACHO_PATH`, or the default Steam library path under `~/Library/Application Support/Steam/steamapps/common/BioShock Infinite/`, then switches into `Contents/GameData` before booting the guest.

### Runtime flags

All diagnostic flags are off by default:

- `BS_BACKEND=gl|metal`: graphics backend (`gl` by default; `metal` enables the native Metal renderer).
- `BS_MTL_CAPTURE_FRAME=<N>` / `F9` (Metal): dump one frame of clears, blits, draws, shader hashes, and bound textures to `/tmp/bs_metal_frame_dump.log`.
- `MTL_CAPTURE_ENABLED=1` + `F10` / `BS_MTL_GPUTRACE_FRAME=<N>` (Metal): capture one frame to `/tmp/bs_metal_capture.gputrace` for Xcode GPU Debugger.
- `X86_ALARM=<seconds>`: watchdog timeout (defaults to `5`; set `0` for normal play).
- `BS_SKIP_INTROS=1`: skip Bink startup movies automatically (Space, Escape, Enter, or click skips the current movie).
- `BS_POOL_MB=<MB>`: override UE3 texture pool size (defaults to `4096`; set `0` to restore Aspyr's original `628 MB` clamp).
- `BS_VSYNC=0` or `BS_VSYNC=1`: override swap interval (defaults to `0` / VSync off).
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

After lifting locally with `scripts/build_from_steam.sh`, shard-gated runtime tests enable automatically in CTest and you can run the thunk-map audit:

```bash
python3 tools/audit_thunk_map.py
```

`tools/audit_thunk_map.py` should report `problems: 0` and `1047/1047 (100.0%, 0 unwired)`. Tests that depend on lifted shards, `capstone`, or local game data are gated automatically so CI stays green without game files.

## Manual install

```bash
scripts/find_gamedata.sh
scripts/install.sh --install \
  --app "$HOME/Applications/BioShockInfinite.app" \
  --runner "$PWD/build/x86_trap_runner"
```

Use `--verify` to check an existing bundle or `--uninstall` to remove it. See [docs/INSTALL.md](docs/INSTALL.md) for all flags.

## Rendering: OpenGL 4.1 limits and native Metal

### Why OpenGL 4.1 tops out around 45–59 FPS

On the tuned Apple Silicon `XEngine.ini` preset, heavy outdoor scenes average `45.5 FPS` (`21.97 ms/frame`, `p95 gpu_ms = 15.35 ms`, `2.2%` GPU spikes over `16.67 ms`, `4.9%` of frames below `35 FPS`). Four platform constraints cap OpenGL here:

- Aspyr's Mac build caps `Graphics Quality -> Preset` at `High` because `Very High` (`AppCompatBucket5`) and `Ultra` (`AppCompatBucket6`) in `XCompat.ini` require DirectX 11 / Shader Model 5 compute shaders (`EnableSM5ShadowSystem=TRUE`, `UseComputeShaderAmbientShadows=TRUE`), which macOS OpenGL 4.1 lacks. Individual `Ultra` sliders (`Texture Detail`, `Texture Filtering`, and `LOD`) are still available under `Graphics Quality -> Custom`.
- Profiling with `BS_GPU_PROF=1` splits the `21.97 ms` outdoor average into `14.16 ms` CPU outside swap, `7.82 ms` inside Apple's `CGLFlushDrawable` OpenGL-over-Metal present path, and `10.48 ms` GPU time. Direct `CGLFlushDrawable` bypasses and an extra client-side GL state cache (`FOpenGLDynamicRHI` already caches GL state) did not lower that `~7.8 ms` floor.
- Every draw call, buffer upload, shadow pass, and ambient-occlusion pass goes through Apple's deprecated OpenGL-over-Metal translation layer without compute shaders.
- Raising memory past `BS_POOL_MB=4096` (configurable up to `8192`) does not raise FPS. That pool already lifts Aspyr's `768 MB` VRAM / `628 MB` `GTexturePoolSize` clamp enough to stop mip thrashing in unified memory, while the 32-bit guest address space (`x86_arena.c`, `3,840 MB` / `3.75 GB`) is architecturally bounded below 4 GB.

### Native Metal backend (`BS_BACKEND=metal`, Phase 2)

To get past OpenGL's `~7.8 ms` present floor, `BS_BACKEND=metal` routes rendering through `src/gfx/` (`port_gfx`) using `CAMetalLayer`, in-process `glslang` + `SPIRV-Cross` GLSL 4.10 → MSL 2.4 translation (macOS 12+ compatible), and persistent MSL + `MTLBinaryArchive` disk caching (spec: [docs/specs/metal-backend.md](docs/specs/metal-backend.md), roadmap: [docs/wayfinder/metal-backend-map.md](docs/wayfinder/metal-backend-map.md)).

Parity fixes already landed include a `precise::` math sanitizer for HDR bloom blowouts, TBDR render-target feedback guards, GPU-timeline staged texture uploads to prevent `MTLStorageModeShared` CPU/GPU races, and GPU-ordered zero-initialization of new render targets to stop VRAM bleed.

Remaining before Milestone 4 sign-off: fix one isolated POV-dependent mint-green projector/light overlay artifact (`F9` frame dump / `F10` Xcode GPU capture), complete Base Game + `DLCA`/`DLCB`/`DLCC` frame-pacing verification, and optionally add macOS 13+ MetalFX upscaling.

Earlier OpenGL performance and visual passes are documented in [docs/specs/spec-2026-12-27-perf-60fps.md](docs/specs/spec-2026-12-27-perf-60fps.md), [docs/specs/spec-2026-12-29-x86-call-cpu-hotpath.md](docs/specs/spec-2026-12-29-x86-call-cpu-hotpath.md), [docs/wayfinder/spec-visual-bugs-ultra-fidelity.md](docs/wayfinder/spec-visual-bugs-ultra-fidelity.md), and [docs/wayfinder/steam-mod-release-map.md](docs/wayfinder/steam-mod-release-map.md).

## Architecture

### Static x86-to-C lifter (`recomp/lift_x86.py`, `recomp/lift_cleanroom.py`, `tools/auto_relift.py`)

`lift_cleanroom.py` parses `LC_FUNCTION_STARTS` and `LC_SYMTAB`/`LC_DYSYMTAB` indirect stub tables directly from the user's i386 Mach-O `BioShock3` binary. `lift_x86.py` disassembles with Capstone, recovers PIC switch and jump tables, and emits `1,612` C shards compiled at `-O2` (with optional ThinLTO). When testing hits an unlifted instruction or jump-table case, `tools/auto_relift.py` patches only the affected shard.

### 32-bit guest runtime and ABI bridge (`src/recomp/`)

`x86_arena.c` maps a `3,840 MB` (`3.75 GB`) guest address space inside a 64-bit ARM64 process and enforces Darwin IA-32 16-byte stack alignment across guest callbacks and worker threads. Hot calls run through an open-addressed dispatch table backed by a per-thread 2048-entry `X86BoundSlot` cache (avoiding `_tlv_get_addr`), outlined miss paths, and direct import thunks (`recomp_runtime.c`). Host thunks in `thunk_bridge.c` cover Carbon, CoreFoundation (with O(1) `CFData` caching and `CFRelease` arena reclamation), POSIX, OpenGL, CoreAudio/Wwise, Bink, and Steamworks.

### Dynamic buffer uploads and texture pool (`src/recomp/thunk_bridge.c`, `src/recomp/thunk_table_gen.c`)

The game locks 4 MiB dynamic vertex and index ring buffers roughly 450 times per frame without explicit range flushes. Naive shadow uploads pushed `1.7–2.4 GB/frame` (`8–10 FPS`); a 16 KiB dirty-page write-watch dropped uploads to `243 MB/s` (`~32 FPS`). CPU sampling showed `100%` of the remaining `15,568/s` `SIGSEGV`/`mprotect` faults (`8.79%` active CPU) came from `gen_memcpy`, so `gen_memcpy` now writes to a permanently writable host mirror with exact byte-range uploads. That cut bandwidth to `30–45 MB/s` with `0` page faults across `31.4M+` maps, and raising `BS_POOL_MB` to `4096` stopped TFC mip thrashing at Ultra texture detail.

### Platform, Steamworks, and tooling (`src/platform/`, `src/stubs/`, `tools/`, `tests/`, `scripts/`)

- **Platform layer:** Replaces legacy Carbon, CGL, and Bink calls with SDL2 windowing (VSync off by default, swap interval preserved across fullscreen transitions, shadowless fullscreen `NSWindow`), OpenGL 4.1 Core, CoreAudio output, FFmpeg Bink decoding, coalesced relative mouse input with CoreGraphics cursor dissociation for 360° camera rotation, and Press-and-Hold suppression for WASD movement.
- **Steamworks bridge:** Bridges `ISteamRemoteStorage`, `ISteamUserStats`, `ISteamFriends`, `ISteamUtils`, `ISteamApps`, and `SteamAPI_ManualDispatch` callbacks via `dlsym`, handling `GameOverlayActivated_t` to release and restore relative mouse lock for Shift+Tab.
- **Testing and profiling:** Env-gated frame-time/GPU/hitch logs, a Mach all-thread sampler (`BS_ALL_PROF=1`), differential SVG flamegraphs (`tools/flamegraph.py`), thunk auditing (`tools/audit_thunk_map.py`), headless regression tests (`tests/`), and the standalone `.app` installer (`scripts/install.sh`).

## Legal

This is an unofficial project and is not affiliated with or endorsed by 2K Games, Irrational Games, or Valve. The repository contains no BioShock Infinite game assets, original executables, or Steam binaries. You must own a legitimate copy of the game to run it.

The [MIT license](LICENSE) covers the code and documentation in this repository only.
