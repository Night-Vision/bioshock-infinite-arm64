# Wayfinder Map: Native Metal Backend (`BS_BACKEND=metal`)

- **Label**: `wayfinder:map`
- **Status**: **CLEARED (2026-12-30) — All 3 decision tickets DONE; ready for `/to-spec` → implementation**
- **Location**: `docs/wayfinder/`
- **Rule**: Plan only — close the three decision tickets below and hand off to `/to-spec` before writing production Metal code.

## Sequencing Note (2026-12-30 Update)

Phase 1 (clean-room local-lift distribution, Steam Play `.app` + Launch Options packaging, default Apple Silicon `XEngine.ini` preset, clean exit-to-desktop + `DLCA` verification, and 100% static lifting / import coverage) is complete. OpenGL 4.1 Core has reached its practical ceiling (`58.7 FPS` median in earlier/interior gameplay; `45.5 FPS` average / `21.97 ms` in heavy outdoor scenes due to the `~7.8 ms` `CGLFlushDrawable` present floor and deprecated OpenGL-over-Metal translation). Phase 2 (`BS_BACKEND=metal`) is now active.

## Destination

A complete, buildable spec for `BS_BACKEND=metal` (default OFF, preserving OpenGL 4.1 with zero behavioral or logging change when unset) — a clean-room native Metal renderer with `glslang` + `SPIRV-Cross` (MIT/Apache/BSD) GLSL 4.10 → MSL translation and persistent `MTLBinaryArchive` pipeline caching (macOS 11+ compatible, preserving the repo's documented **macOS 12+** Apple Silicon floor) — achieving full playable parity across Base Game + `DLCA` + `DLCB` + `DLCC` at Ultra texture detail, ready to drop Apple's deprecated OpenGL framework.

*MetalFX upscaling (`MTLFX`, requires macOS 13+ Ventura) is explicitly split into an optional post-parity milestone gated behind `@available(macOS 13, *)` with a non-MetalFX fallback on macOS 12, so it never breaks the macOS 12+ requirement.*

## Repo Invariants & Mandatory Gates

Every ticket and downstream implementation under this map must obey `CONTRIBUTING.md` and `AGENTS.md`:
- **macOS 12+ floor**: Core Metal + `MTLBinaryArchive` must build and run on Apple Silicon macOS 12+; any macOS 13+ API (`MetalFX`) must be runtime-guarded (`@available(macOS 13, *)`).
- **Default-OFF / silent-when-unset**: `BS_BACKEND` defaults to `gl`; Metal validation layers and trace probes are env-gated, default OFF, and silent when unset.
- **Zero-shard-recompile hygiene**: Dispatch seam changes must not touch headers or compiler flags included by `src/recomp/x86_shards/*.c`.
- **Single-writer & build lock**: Serialize all commands touching `build/` with `build/.build.lock` (`fcntl.flock`), never delegate `cmake`/`make`/ThinLTO/`CMakeLists.txt`/`src/**` edits, and build throwaway prototypes strictly outside `build/`.
- **No game data**: Locate Steam `GameData` read-only via `scripts/find_gamedata.sh`; never copy, modify, or commit game assets.
- **Mandatory CI & contract gates**:
  - `python3 tools/audit_thunk_map.py` (`problems: 0`)
  - `ctest --test-dir build -j4 -E integration_smoke --output-on-failure` (28/28 locally; 15 passed + 1 skipped on game-data-free CI `.github/workflows/build.yml`).

## Frontier (Active)

- **[Metal Ticket 01: Runtime GL 4.1 surface inventory](metal-ticket-01-gl-surface-inventory.md)** (`wayfinder:research`, AFK, **DONE 2026-12-30**) — Verified across `10,080` swaps: ~100 active GL procs, `936` unique `#version 150 core` shaders (`389` vert / `547` frag / `0` geom), 100% UBO constants (`0` legacy uniforms), `16` pixel formats (all Apple Silicon native with `D24S8 → Depth32Float_Stencil8`), `0` MSAA, `max_mrt=8`, color-only nearest blits, boolean occlusion queries, write-only unsynchronized buffer streaming.
- **[Metal Ticket 02: Backend dispatch seam & parity gate](metal-ticket-02-seam-and-fallback-boundary.md)** (`wayfinder:grilling`, HITL, **DONE 2026-12-30**) — Locked **Option B** (`src/gfx/` static library with `bs_gfx_get_proc` + `bs_gfx_*` seam, `BS_BACKEND=gl|metal` default `gl`, zero shard recompiles, Homebrew `glslang`/`spirv-cross` in CI).
- **[Metal Ticket 03: GLSL 4.10 → MSL translation & `MTLBinaryArchive` feasibility](metal-ticket-03-shader-translation-and-cache.md)** (`wayfinder:prototype`, HITL/AFK, **DONE 2026-12-30**) — `936/936` real shaders translated (`#version 150 → 410 core` → SPIR-V → MSL 2.4, `389/389` `[[position, invariant]]`) and compiled cleanly on live Apple M5 `MTLDevice` (`ok=936 fail=0`, `8.86 ms/shader` single-threaded); `MTLBinaryArchive` disk cache key and invalidation rules locked.

## Decisions So Far

- **Phase 1 complete / Phase 2 unparked** (2026-12-30).
- **Destination & scope locked**: Full playable parity (Base Game + all DLCs, macOS 12+ core floor); clean-room custom Metal backend + `glslang`/`SPIRV-Cross` (MIT/Apache/BSD) + `MTLBinaryArchive`; MetalFX split into an optional macOS 13+ post-parity milestone.
- **Runtime GL surface closed (Ticket 01 DONE, 2026-12-30)**: `10,080`-swap capture confirmed ~100 active GL entry points, `0` geometry shaders, `0` legacy non-UBO uniforms, `0` MSAA, `max_mrt=8`, `16` pixel formats (`D24S8 → Depth32Float_Stencil8`), and `936` unique `#version 150 core` shaders dumped for Ticket 03.
- **Dispatch seam locked (Ticket 02 DONE, 2026-12-30)**: Option B (`src/gfx/` static library exposing `bs_gfx_get_proc` + `bs_gfx_*`, isolating `gfx_metal.mm` from C thunks with zero shard recompiles).
- **Shader translation & cache locked (Ticket 03 DONE, 2026-12-30)**: `936/936` real shaders translated via `glslang` + `spirv-cross` to MSL 2.4 (`MTLLanguageVersion2_4`, macOS 12+ compatible, `389/389` `[[position, invariant]]`) and compiled cleanly on live Apple M5 `MTLDevice` (`8.86 ms/shader`, `0` failures); `MTLBinaryArchive` disk cache at `~/Library/Caches/bioshock-infinite-arm64/metal_pipelines.metallib.bin`.

## Not Yet Specified (Fog of War)

- **Unified-memory buffer & streaming model**: Mapping `glMapBufferRange` / `glFlushMappedBufferRangeAPPLE` and the existing RW host mirror onto `MTLBuffer` (`MTLStorageModeShared` ring/suballocation) without CPU/GPU hazards.
- **Render-pass & FBO coalescing**: Mapping UE3's FBO bind/clear/blit/MSAA/MRT chain (`FBO 1→3→4→5`, depth-prepass, shadows, `UberPostProcess`) to `MTLRenderPassDescriptor` load/store actions without excessive pass splits.
- **Pixel format & sampler table**: Exact `GL_*` → `MTLPixelFormat` mapping (BC1/BC3/BC5, `Depth24_Stencil8` → `Depth32Float_Stencil8`, sRGB, 3D LUTs, 16× anisotropy).
- **Occlusion queries & sync**: Mapping `glBeginQueryARB`/`glGetQueryObjectuivARB` and `glFenceSync`/`glClientWaitSync` onto Metal visibility buffers and `MTLEvent` without stalling `FRenderingThread`.
- **Windowing, presentation & Steam Overlay**: `CAMetalLayer` via SDL2 (`SDL_Metal_CreateView`), VSync/`displaySyncEnabled`, shadowless fullscreen `NSWindow`, and empirical testing of whether Valve's `gameoverlayrenderer.dylib` hooks ARM64 `CAMetalLayer` without the OpenGL FPS hit.
- **Dependency, CI & licensing hygiene**: Vendoring vs. CMake `FetchContent` for `glslang` + `SPIRV-Cross` while keeping game-data-free CI (`.github/workflows/build.yml`) fast and green, plus third-party attribution.
- **Post-parity optional milestone — MetalFX upscaling (`@available(macOS 13, *)`)**: Spatial vs. Temporal MetalFX hook point in post-processing so 3D scene upscales without blurring Scaleform GFx UI/text.

## Out of Scope

- Windows DX11 / Shader Model 5.0 features (DDOF, HDAO/HBAO+, hardware tessellation — not compiled into the Aspyr macOS binary).
- Rewriting UE3's internal RHI (`src/rhi/asl_rhi.cpp`) or hand-editing `src/recomp/x86_shards/*.c`.
- Modifying Steam `GameData` files or committing game assets.
- Writing production Metal renderer code inside this map (all implementation belongs downstream of `/to-spec` → `/to-tickets`).
