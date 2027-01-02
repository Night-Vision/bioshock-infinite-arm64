# Implementation Spec: Native Metal Backend (`BS_BACKEND=metal`)

- **Status**: Approved for Milestone 1 implementation (Wayfinder map [metal-backend-map.md](../wayfinder/metal-backend-map.md) CLEARED 2026-12-30)
- **Source Decisions**: [Ticket 01](../wayfinder/metal-ticket-01-gl-surface-inventory.md) · [Ticket 02](../wayfinder/metal-ticket-02-seam-and-fallback-boundary.md) · [Ticket 03](../wayfinder/metal-ticket-03-shader-translation-and-cache.md)
- **Target**: Apple Silicon (`arm64`), **macOS 12+ (`MTLLanguageVersion2_4`)**
- **Default Behavior**: `BS_BACKEND` defaults to `gl` (OpenGL 4.1 Core). When unset, zero behavioral, visual, performance, or stderr logging changes occur.

---

## 1. Seam (Single Architectural Boundary)

**Option B (`src/gfx/` static library — `port_gfx`)**:

- **Header**: `src/gfx/bs_gfx.h` (pure C11; never included by `src/recomp/recomp_runtime.h` or `src/recomp/x86_shards/*.c` → **zero shard recompiles**).
- **Dispatch**:
  - `bs_gfx_backend_selected()` reads `BS_BACKEND` once (`"metal"` → `BS_GFX_BACKEND_METAL`; unset, `"gl"`, or unknown → `BS_GFX_BACKEND_GL`).
  - `bs_gfx_get_proc(const char* name)` is the single entry-point resolver called by both `bs_gl_proc()` in `src/recomp/thunk_bridge.c` and the 21 fast-path GL thunks in `src/recomp/thunk_table_gen.c`.
  - Lifecycle/presentation entry points (`bs_gfx_init`, `bs_gfx_shutdown`, `bs_gfx_swap_buffers`, `bs_gfx_set_swap_interval`, `bs_gfx_get_drawable_size`, `bs_gfx_resize_window`) wrap `src/platform/gl_context_sdl2.c` (`BS_BACKEND=gl`) vs. `CAMetalLayer` via `SDL_Metal_CreateView` (`BS_BACKEND=metal`).
- **Implementations**:
  - `src/gfx/gfx_dispatch.c` — backend selection and routing.
  - `src/gfx/gfx_gl.c` — zero-overhead OpenGL 4.1 passthrough (`SDL_GL_GetProcAddress` + `bs_gl_*`).
  - `src/gfx/gfx_metal.mm` — Objective-C++ (`-ObjC++ -fobjc-arc`) Metal backend, isolated from C11 thunk files.

---

## 2. Verified Runtime Surface (Locked by Ticket 01)

From the `10,080`-swap capture across Menu → Base Game → `DLCA`:

- **~100 active GL 4.1 Core entry points** (`90` via `bs_gl_proc` + `10` exclusive in `thunk_table_gen.c`).
- **Shaders**: Pure Vertex + Fragment (`630` vert / `812` frag / `0` geometry / `0` tessellation). `936` unique shaders (`389` `.vert`, `547` `.frag`), all `#version 150 core` + `#extension GL_ARB_shader_bit_encoding : require`.
- **Uniforms**: `100%` UBO-driven (`layout(std140)` + `glBindBufferBase` + `glUniformBlockBinding`). `glUniform1i` is used exclusively for sampler slot binding (`legacy_fv_iv_mat = 0`).
- **Zero MSAA & zero GL sampler objects**: `0` calls to `glTexImage2DMultisample`, `glRenderbufferStorageMultisample`, `glGenSamplers`, `glBindSampler`, or `glSamplerParameter*`. Sampler state is derived from per-texture `glTexParameteri`/`f` and cached in an `MTLSamplerState` hash map.
- **MRT**: `max_mrt = 8` (native on Apple Silicon).
- **Polygon mode**: `GL_FRONT_AND_BACK` + `GL_FILL` only (`MTLTriangleFillModeFill`).
- **Blits**: `glBlitFramebuffer` uses `GL_COLOR_BUFFER_BIT` + `GL_NEAREST` only (`MTLBlitCommandEncoder` or fullscreen copy pass when formats differ).
- **Queries**: `glBeginQuery` uses `GL_ANY_SAMPLES_PASSED` (`0x8914`) only → `MTLVisibilityResultModeBoolean` backed by a shared visibility result `MTLBuffer`.
- **Dynamic buffer streaming**: `glMapBufferRange` hits only `GL_ARRAY_BUFFER` and `GL_ELEMENT_ARRAY_BUFFER` with write-only unsynchronized flags (`0x22` / `0x2a`, zero GPU→CPU readbacks) → triple-buffered `MTLStorageModeShared` ring suballocator.

### Exact Pixel Format Table (`16` formats)

| GL Internal Format | Metal Format (`MTLPixelFormat`) |
|---|---|
| `0x83f1` (`DXT1_RGBA`), `0x8c4d` (`SRGB_DXT1_RGBA`) | `BC1_RGBA`, `BC1_RGBA_sRGB` (`2D` + `CubeMap`) |
| `0x83f3` (`DXT5_RGBA`), `0x8c4f` (`SRGB_DXT5_RGBA`) | `BC3_RGBA`, `BC3_RGBA_sRGB` |
| `0x8dbd` (`RGTC2` / BC5) | `BC5_RGUnorm` |
| `0x8058` (`RGBA8`), `0x8c43` (`SRGB8_ALPHA8`) | `RGBA8Unorm`, `RGBA8Unorm_sRGB` (`2D`, `CubeMap`, `3D`, RBO) |
| `0x8229` (`R8`), `0x8f95` (`RG8_SNORM`) | `R8Unorm`, `RG8Snorm` |
| `0x805b` (`RGBA16`), `0x881a` (`RGBA16F`), `0x8814` (`RGBA32F`) | `RGBA16Unorm`, `RGBA16Float`, `RGBA32Float` |
| `0x8c3a` (`R11F_G11F_B10F`), `0x822e` (`R32F`) | `RG11B10Float`, `R32Float` |
| `0x8cac` (`DEPTH_COMPONENT32F`) | `Depth32Float` |
| `0x88f0` (`DEPTH24_STENCIL8`) | `Depth32Float_Stencil8` (promoted; Apple Silicon has no native D24S8) |

---

## 3. Shader Translation & `MTLBinaryArchive` (Locked by Ticket 03)

Verified **`936 / 936` (100%)** through `glslang 11:16.7.0` → `spirv-cross` (MSL 2.4) → live Apple M5 `MTLDevice` (`newLibraryWithSource`, `ok=936`, `fail=0`, `8.86 ms/shader` single-threaded):

- **Preprocess**: Rewrite `#version 150 core` → `#version 410 core` and inject `invariant gl_Position;` on vertex shaders (`389/389` emit `[[position, invariant]]`).
- **Clip-space & winding**: Enable SPIRV-Cross `fixup_clipspace = true` (converts Aspyr's `gl_Position.z = gl_Position.z * 2.0 - gl_Position.w` back to Metal `[0, 1]`). Keep offscreen FBOs in native Metal Y space, flip Y only on backbuffer present, and match `MTLCullMode` / front-face winding so all `451` `gl_FrontFacing` and `4` `gl_FragCoord` shaders match OpenGL pixel-for-pixel.
- **Reflection**: At `glLinkProgram`, reflect `glBindAttribLocation`, `glBindFragDataLocation`, UBO blocks (`glGetUniformBlockIndex` / `glUniformBlockBinding`), and sampler slots (`glGetUniformLocation` / `glUniform1i`) onto explicit Metal `[[buffer(N)]]`, `[[texture(N)]]`, `[[sampler(N)]]` indices.
- **Dependencies**: Homebrew `glslang` (`find_package(glslang)`) + `spirv-cross` (`pkg_check_modules(SPIRV_CROSS spirv-cross-c)`), installed in CI via `brew install glslang spirv-cross`.
- **Disk cache**: `MTLBinaryArchive` at `~/Library/Caches/bioshock-infinite-arm64/metal_pipelines.metallib.bin` (overridable via `BS_METAL_CACHE_DIR`, disabled via `BS_METAL_CACHE=0`), keyed by `hash(vert_glsl, frag_glsl, vertex_layout, color_formats[0..7], depth_stencil_format, blend_state, translator_version)` and invalidated automatically on macOS build, GPU name, or translator schema change.

---

## 4. Testing & Parity Gates

Every milestone must pass:
1. `python3 tools/audit_thunk_map.py` (`problems: 0`, `1047/1047`).
2. `ctest --test-dir build -j4 -E integration_smoke --output-on-failure` (all local tests passing, including new `gfx_dispatch` test; zero shard recompiles).
3. `BS_BACKEND=gl` (default/unset): zero regression on boot, menu, gameplay, clean exit, and stderr silence.
4. `BS_BACKEND=metal` (Milestone 4 parity sign-off):
   - Menu → Base Game → `DLCA` + `DLCB` + `DLCC` playable with 0 faults and clean exit-to-desktop.
   - Zero depth-prepass Z-fighting, correct `UberPostProcess`/3D LUT color grading, correct skinning (`in uvec`/`ivec`), and working Scaleform UI + Bink video.
   - Eliminates OpenGL's `~7.8 ms` `CGLFlushDrawable` present floor in heavy outdoor scenes (higher median FPS and tighter p99 frame time than OpenGL 4.1 on the same scene).

---

## 5. Out of Scope

- Windows DX11 / SM5.0 features not compiled into Aspyr's macOS binary (DDOF, HDAO/HBAO+, hardware tessellation).
- MetalFX upscaling (`@available(macOS 13, *)`) — deferred to a separate post-parity milestone so macOS 12+ remains intact.
- Modifying `src/recomp/x86_shards/*.c` or Steam `GameData`.
- Removing the OpenGL 4.1 fallback before Milestone 4 parity is signed off.

---

## 6. Implementation Milestones

1. **Milestone 1 — Option B `src/gfx/` Seam & GL Passthrough**: Add `port_gfx` (`bs_gfx.h`, `gfx_dispatch.c`, `gfx_gl.c`, `gfx_metal.mm` scaffold), route `thunk_bridge.c` and `thunk_table_gen.c` through `bs_gfx_get_proc`, add `test_gfx_dispatch`, confirm zero GL regression and zero shard recompiles.
2. **Milestone 2 — Metal Bring-Up (`CAMetalLayer`, Shaders, 2D/UI)**: Wire `SDL_Metal_CreateView` + `CAMetalLayer`, in-process `glslang` + `spirv-cross-c` translator + `MTLBinaryArchive`, basic buffer/texture/PSO pipeline, and render Bink intros + Scaleform main menu on `BS_BACKEND=metal`.
3. **Milestone 3 — Full 3D Pipeline**: FBO → `MTLRenderPassDescriptor` coalescing (MRT up to 8, depth-prepass, shadows), all 16 pixel formats (`BC1`/`BC3`/`BC5`/3D LUTs/cubemaps/`Depth32Float_Stencil8`), `MTLStorageModeShared` buffer ring, `MTLVisibilityResultModeBoolean` occlusion queries, color blits, and `MTLEvent`/fence sync.
4. **Milestone 4 — Parity, CI & Performance Verification**: Add `glslang` + `spirv-cross` to `.github/workflows/build.yml`, run full Base Game + `DLCA`/`DLCB`/`DLCC` parity + FPS/p99 benchmark vs. OpenGL 4.1.
