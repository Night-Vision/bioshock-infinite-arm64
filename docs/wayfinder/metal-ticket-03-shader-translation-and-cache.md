# Metal Ticket 03: GLSL 4.10 → MSL Translation & `MTLBinaryArchive` Feasibility

- **Map**: [metal-backend-map.md](metal-backend-map.md) (Phase 2 — Phase 1 `steam-mod-release-map.md` is CLEARED)
- **Label**: `wayfinder:prototype`
- **Mode**: HITL / AFK
- **Status**: DONE (2026-12-30 — `936/936` GLSL → SPIR-V → MSL 2.4 → live Apple M5 `MTLDevice` compile verified, `0` failures, `8.86 ms/shader`)
- **Blocked by**: None (Tickets 01 and 02 are DONE)

## Prototype Results (Verified 2026-12-30, `/tmp/metal_t3_proto`)

Tested all **`936` unique runtime shaders** (`389` `.vert`, `547` `.frag`) dumped from Menu → Base Game → `DLCA` (`10,080` swaps) using Homebrew `glslang 11:16.7.0` and `spirv-cross` (2026-12-02) targeting **MSL 2.4** (`MTLLanguageVersion2_4`, macOS 12+ compatible):

| Stage | Pass Rate | Notes |
|---|---|---|
| GLSL preprocess (`#version 150 core` → `#version 410 core` + `invariant gl_Position;`) | **936 / 936 (100%)** | `glslang -G` requires Desktop GLSL `>= 330`; all 936 Aspyr shaders are `#version 150 core` + `#extension GL_ARB_shader_bit_encoding : require` (strict subset of 410 core). |
| `glslang` → SPIR-V (`-G --auto-map-bindings --auto-map-locations`) | **936 / 936 (100%)** | Avg `24.7 ms`/shader via CLI subprocess (in-process C++ API will be ~5–10× faster). |
| `spirv-cross` → MSL 2.4 (`--msl --msl-version 20400 --msl-decoration-binding`) | **936 / 936 (100%)** | Avg `5.0 ms`/shader via CLI subprocess; total wall time `3.65 s` across 8 threads for all 936 shaders. |
| `[[position, invariant]]` preservation | **389 / 389 (100%)** | Every vertex shader emits `float4 gl_Position [[position, invariant]];`, matching `BS_SHADER_INVARIANT=1`. |
| Live Apple Silicon `MTLDevice` (`newLibraryWithSource`, MSL 2.4) | **936 / 936 (100%)** | `MTLDevice: Apple M5` — `ok=936 fail=0 total=8297.6ms (avg=8.86ms/shader)` single-threaded (~1–2 s cold multi-threaded, ~0 ms warm with `MTLBinaryArchive`). |

### Exact GLSL Construct Audit Across All 936 Shaders

- **Depth range**: `389 / 389` vertex shaders end with `gl_Position.z = gl_Position.z * 2.0 - gl_Position.w;` (Aspyr's HLSL `[0,1]` → GL `[-1,1]` remap).
- **Winding / screen-space**: `gl_FrontFacing` (`451` frags), `gl_FragCoord` (`4` frags), `gl_FragDepth` (`2` frags), `discard` (`110` frags).
- **Samplers & textures**: `samplerCube` (`139`), `sampler3D` (`116`), `texelFetch` (`1`), **`sampler2DShadow = 0`**, **`dFdx = 0`**.
- **Vertex inputs**: `in uvec` (`57`, skinning indices), `in ivec` (`3`), **`gl_VertexID = 0`**, **`gl_InstanceID = 0`**, **`gl_ClipDistance = 0`**.

## Architectural Decisions Locked by Prototype

1. **In-process translation pipeline (`src/gfx/`)**:
   - Link Homebrew `glslang` via `find_package(glslang REQUIRED)` (`/opt/homebrew/opt/glslang/lib/cmake/glslang`) and `spirv-cross` via `pkg_check_modules(SPIRV_CROSS REQUIRED spirv-cross-c)` (`spirv-cross-c.pc`, stable C API).
   - Preprocess: promote `#version 150 core` → `#version 410 core` and inject `invariant gl_Position;` on vertex shaders (preserving `BS_SHADER_INVARIANT=1`).
   - Translate GLSL → SPIR-V → MSL 2.4 (`MTLLanguageVersion2_4`, macOS 12+ compatible) with `fixup_clipspace = true` (converts GL `[-1, 1]` Z back to Metal `[0, 1]`).
   - **Y-coordinate & `gl_FrontFacing` convention**: Keep offscreen FBO rendering in Metal's native coordinate space (no per-shader Y-flip), flip Y only on backbuffer presentation (or via negative-height viewport / present blit), and invert `MTLCullMode` / front-face winding accordingly so all `451` `gl_FrontFacing` shaders and `4` `gl_FragCoord` shaders match OpenGL pixel-for-pixel.
   - **Resource bindings**: Reflect `glBindAttribLocation`, `glBindFragDataLocation`, UBO block indices (`glGetUniformBlockIndex` / `glUniformBlockBinding`), and sampler uniforms (`glGetUniformLocation` / `glUniform1i`) directly from SPIRV-Cross reflection at `glLinkProgram` time, remapping SPIR-V bindings onto explicit Metal `[[buffer(N)]]`, `[[texture(N)]]`, and `[[sampler(N)]]` slots.

2. **`MTLBinaryArchive` Disk Cache Strategy (macOS 11+ / 12+ compatible)**:
   - **Path**: `~/Library/Caches/bioshock-infinite-arm64/metal_pipelines.metallib.bin` (overridable via `BS_METAL_CACHE_DIR`, disabled via `BS_METAL_CACHE=0`).
   - **Cache key (64-bit / SHA-256)**: `hash(vert_glsl_src, frag_glsl_src, vertex_descriptor_layout, color_attachment_formats[0..7], depth_stencil_format, blend_state, translator_version)` + archive header stamped with `(macOS_build_version, MTLDevice.name, translator_schema_version)`.
   - **Invalidation**: If the OS build, GPU name, or translator schema version mismatches on startup, delete and recreate the `MTLBinaryArchive` cleanly (never fail boot on a stale archive).
   - **Persistence**: Save updated archive on clean shutdown (and periodically after shader-burst scenes) via `serializeToURL:error:`.
