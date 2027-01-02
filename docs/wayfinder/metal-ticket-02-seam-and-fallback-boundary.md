# Metal Ticket 02: Backend Dispatch Seam & Parity Gate

- **Map**: [metal-backend-map.md](metal-backend-map.md) (Phase 2)
- **Label**: `wayfinder:grilling`
- **Mode**: HITL
- **Status**: **DONE (2026-12-30)** — Decision locked: **Option B (`src/gfx/` static library with `bs_gfx_get_proc` + `bs_gfx_*` context seam)**
- **Blocked by**: None

## Decision (2026-12-30, HITL Sign-Off)

1. **Dispatch seam — Option B (`src/gfx/` static library, zero shard recompiles)**:
   - Create a dedicated `src/gfx/` CMake static library (`port_gfx`) exposing a single C header `src/gfx/bs_gfx.h`:
     - `void* bs_gfx_get_proc(const char* name)` — dispatches all `157` dynamically-resolved GL entry points across both `src/recomp/thunk_bridge.c` (`bs_gl_proc`) and `src/recomp/thunk_table_gen.c` (replacing direct `SDL_GL_GetProcAddress` calls) to either `gfx_gl.c` (`SDL_GL_GetProcAddress`) or `gfx_metal.mm` (`bs_metal_get_proc`).
     - `bs_gfx_init`, `bs_gfx_shutdown`, `bs_gfx_swap_buffers`, `bs_gfx_get_drawable_size`, `bs_gfx_resize_window`, `bs_gfx_set_swap_interval`, and mouse/window helpers (superseding `src/platform/gl_context_sdl2.c` as the backend-agnostic window/surface seam).
   - **Zero-shard-recompile guarantee**: `src/recomp/x86_shards/*.c` only `#include "recomp_runtime.h"`, `<string.h>`, and `<math.h>` inside `port_x86_shards`, so neither `src/gfx/` nor Objective-C++ (`OBJCXX`) ever touches shard headers or flags.
   - **Language isolation**: Objective-C++ / Metal (`src/gfx/gfx_metal.mm`) stays completely isolated from C code in `thunk_bridge.c` and `thunk_table_gen.c`.
   - **Future OpenGL removal**: Optional compile-time `-DBS_METAL_ONLY=ON` can later strip `gfx_gl.c` and `-framework OpenGL` linkage cleanly inside `port_gfx` once Metal hits full parity.

2. **Coexistence, default-OFF & macOS 12+ floor**:
   - `BS_BACKEND` defaults to `gl` with zero behavioral, performance, or logging change when unset.
   - All Metal validation layers, shader-compile traces, and GPU counters remain env-gated, default OFF, and silent when unset.
   - Core Metal + `MTLBinaryArchive` target Apple Silicon **macOS 12+**; optional MetalFX upscaling stays a post-parity milestone gated behind `@available(macOS 13, *)`.

3. **CI & third-party dependency strategy**:
   - Prefer Homebrew/system `glslang` + `spirv-cross` (`brew install glslang spirv-cross` in `.github/workflows/build.yml` on `macos-14` `arm64`), auto-detected via CMake (`BS_ENABLE_METAL=AUTO|ON|OFF`), so game-data-free CI stays fast without vendoring large C++ compiler trees.

4. **Parity & mandatory repo gates (required to promote Metal to default)**:
   - **Performance parity (matched env, `BS_STEAM_OVERLAY=0`)**: Beat the tuned OpenGL 4.1 Core ceiling (`58.7 FPS` median in earlier/interior gameplay; `45.5 FPS` average / `21.97 ms` in heavy outdoor scenes) and eliminate the `~7.8 ms` `CGLFlushDrawable` present floor.
   - **Steam overlay (verified separately)**: Empirically verify whether Valve's `gameoverlayrenderer.dylib` hooks ARM64 `CAMetalLayer` cleanly and measure its FPS delta independently.
   - **Visual & stability parity**: A/B screenshots across Base Game + `DLCA` + `DLCB` + `DLCC`, `0` Metal validation-layer errors, clean exit (`eax=0`).
   - **Mandatory repo gates (`CONTRIBUTING.md`)**: `python3 tools/audit_thunk_map.py` (`problems: 0`) and `ctest --test-dir build -j4 -E integration_smoke --output-on-failure` (passing locally and on game-data-free CI).
