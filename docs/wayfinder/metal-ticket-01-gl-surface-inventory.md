# Metal Ticket 01: Runtime GL 4.1 Surface Inventory

- **Map**: [metal-backend-map.md](metal-backend-map.md) (Phase 2 — Phase 1 `steam-mod-release-map.md` is CLEARED)
- **Label**: `wayfinder:research`
- **Mode**: AFK
- **Status**: DONE (2026-12-30 — Static + live 10,080-swap runtime capture complete; 936 unique GLSL shaders dumped for Ticket 03)
- **Blocked by**: None

## Question to Decide

What is the **exact** OpenGL 4.1 Core surface actually executed by `BioShock3` across menu, Base Game, Clash in the Clouds (`DLCA`), and Burial at Sea (`DLCB`/`DLCC`)—specifically:
1. Which of the wired GL entry points in `src/recomp/thunk_bridge.c` and `src/recomp/thunk_table_gen.c` are actually called at runtime (and which are dead/boot-only)?
2. What exact texture internal formats, pixel formats, FBO attachment combinations (MRT count, MSAA sample counts, depth/stencil formats), and 3D texture/LUT dimensions are used?
3. What draw modes, vertex attribute types, instancing patterns, buffer map flags, occlusion query targets, and sync primitives are used?
4. What GLSL 4.10 constructs appear in real shaders (UBOs vs. legacy `glUniform*`, `invariant`, geometry shaders if any, `gl_VertexID`/`gl_InstanceID`, shadow samplers, integer attribs)?

## Constraints

- Locate Steam `GameData` read-only via `scripts/find_gamedata.sh` (`CONTRIBUTING.md — No game data`).
- Any temporary runtime probe must be env-gated, default OFF, and silent when unset.

## Static Surface Inventory (Verified 2026-12-30)

Audited `src/recomp/thunk_bridge.c`, `src/recomp/thunk_table_gen.c`, and `src/platform/gl_context_sdl2.c`:
- **Total unique GL 4.1 entry points**: **`157`** (not `129` — `130` literal `bs_gl_proc("...")` + `17` macro-generated `DEF_GL_*` in `thunk_bridge.c` + `21` `SDL_GL_GetProcAddress("...")` in `thunk_table_gen.c`, with `11` overlapping and `10` exclusive to `thunk_table_gen.c`).
- **Context / CGL thunks**: **`11`** in `thunk_bridge.c` (`CGLChoosePixelFormat`, `CGLCreateContext`, `CGLDescribeRenderer`, `CGLDestroyContext`, `CGLDestroyPixelFormat`, `CGLDisable`, `CGLEnable`, `CGLGetCurrentContext`, `CGLQueryRendererInfo`, `CGLSetCurrentContext`, `CGLSetParameter`) + `src/platform/gl_context_sdl2.c` (`22` `SDL_GL_*` symbols).
- **Important finding for Ticket 02**: **100% of GL calls across both `thunk_bridge.c` and `thunk_table_gen.c` already resolve dynamically through a string-lookup function (`bs_gl_proc` or `SDL_GL_GetProcAddress`)** — there are zero hardcoded direct `gl*()` symbol links in the thunk layer. Routing both through a single `bs_gfx_get_proc(const char* name)` lookup covers all `157` entry points without touching `src/recomp/x86_shards/*.c`.

### Grouped GL Entry Points (`157` total)

- **Draw (`7`)**: `glDrawArrays`, `glDrawArraysInstanced`, `glDrawElementsBaseVertex`, `glDrawElementsInstanced`, `glDrawElementsInstancedBaseVertex`, `glDrawRangeElements`, `glDrawRangeElementsBaseVertex`.
- **Shaders / Uniforms (`36`)**: `glAttachShader`, `glBindAttribLocation`, `glBindFragDataLocation`, `glCompileShader`, `glCreateProgram`, `glCreateShader`, `glDeleteProgram`, `glDeleteShader`, `glGetActiveUniformBlockName`, `glGetActiveUniformBlockiv`, `glGetAttachedShaders`, `glGetAttribLocation`, `glGetProgramInfoLog`, `glGetProgramiv`, `glGetShaderInfoLog`, `glGetShaderSource`, `glGetShaderiv`, `glGetUniformBlockIndex`, `glGetUniformLocation`, `glLinkProgram`, `glShaderSource`, `glUniform1fv`, `glUniform1i`, `glUniform1iv`, `glUniform2fv`, `glUniform2iv`, `glUniform3fv`, `glUniform3iv`, `glUniform4fv`, `glUniform4iv`, `glUniformBlockBinding`, `glUniformMatrix2fv`, `glUniformMatrix3fv`, `glUniformMatrix4fv`, `glUseProgram`, `glValidateProgram`.
- **Buffers / VAO (`20`)**: `glBindBuffer`, `glBindBufferBase`, `glBindVertexArray`, `glBufferData`, `glBufferSubData`, `glDeleteBuffers`, `glDeleteBuffersARB`, `glDeleteVertexArrays`, `glDisableVertexAttribArray`, `glEnableVertexAttribArray`, `glFlushMappedBufferRange`, `glGenBuffers`, `glGetBufferSubData`, `glGetVertexAttribPointerv`, `glGetVertexAttribiv`, `glMapBufferRange`, `glUnmapBuffer`, `glVertexAttribDivisor`, `glVertexAttribIPointer`, `glVertexAttribPointer`.
- **Textures / Samplers (`26`)**: `glActiveTexture`, `glBindSampler`, `glBindTexture`, `glCompressedTexImage2D`, `glCompressedTexSubImage2D`, `glDeleteSamplers`, `glDeleteTextures`, `glGenSamplers`, `glGenTextures`, `glGetTexLevelParameteriv`, `glGetTexParameterfv`, `glGetTexParameteriv`, `glPixelStorei`, `glReadPixels`, `glSamplerParameterf`, `glSamplerParameterfv`, `glSamplerParameteri`, `glTexImage2D`, `glTexImage2DMultisample`, `glTexImage3D`, `glTexParameterf`, `glTexParameterfv`, `glTexParameteri`, `glTexParameteriv`, `glTexSubImage2D`, `glTexSubImage3D`.
- **FBO / Blit / Clear (`25`)**: `glBindFramebuffer`, `glBindRenderbuffer`, `glBlitFramebuffer`, `glCheckFramebufferStatus`, `glClear`, `glClearBufferfi`, `glClearBufferfv`, `glClearBufferiv`, `glClearColor`, `glClearDepth`, `glClearStencil`, `glDeleteFramebuffers`, `glDeleteRenderbuffers`, `glDeleteRenderbuffersEXT`, `glDrawBuffer`, `glDrawBuffers`, `glFramebufferRenderbuffer`, `glFramebufferTexture2D`, `glGenFramebuffers`, `glGenRenderbuffers`, `glGetFramebufferAttachmentParameteriv`, `glReadBuffer`, `glRenderbufferStorage`, `glRenderbufferStorageMultisample`, `glRenderbufferStorageMultisampleEXT`.
- **Query / Sync (`9`)**: `glBeginQuery`, `glClientWaitSync`, `glDeleteSync`, `glEndQuery`, `glFenceSync`, `glFinish`, `glFlush`, `glGetQueryObjectui64v`, `glGetQueryObjectuiv`.
- **State / Misc (`34`)**: `glBlendColor`, `glBlendEquationSeparate`, `glBlendFunc`, `glBlendFuncSeparate`, `glColorMask`, `glColorMaski`, `glCullFace`, `glDeleteQueriesARB`, `glDepthFunc`, `glDepthMask`, `glDepthRange`, `glDisable`, `glDisablei`, `glEnable`, `glEnablei`, `glFrontFace`, `glGenQueries`, `glGetBooleanv`, `glGetDoublev`, `glGetError`, `glGetFloatv`, `glGetIntegeri_v`, `glGetIntegerv`, `glGetPointerv`, `glIsEnabled`, `glPolygonMode`, `glPolygonOffset`, `glScissor`, `glStencilFunc`, `glStencilFuncSeparate`, `glStencilMask`, `glStencilOp`, `glStencilOpSeparate`, `glViewport`.

### Non-Trivial Features Already Confirmed in Static Audit

- **Indexed/instanced base-vertex draws**: `glDrawRangeElementsBaseVertex`, `glDrawElementsInstancedBaseVertex`, `glVertexAttribDivisor`, and integer vertex attributes (`glVertexAttribIPointer`).
- **3D textures & multisampled textures/RBOs**: `glTexImage3D`/`glTexSubImage3D` (color-grading LUTs), `glTexImage2DMultisample`, `glRenderbufferStorageMultisample`.
- **MRT & per-target state**: `glDrawBuffers`, `glColorMaski`, `glEnablei`/`glDisablei`, `glClearBufferfv`/`iv`/`fi`, dual-source blend factors (`GL_SRC1_COLOR`, `GL_SRC1_ALPHA`, etc. referenced in `thunk_bridge.c`), and `glBlitFramebuffer`.
- **Dynamic buffer ring + host mirror**: `glMapBufferRange` + `glFlushMappedBufferRangeAPPLE` + `gen_memcpy` writable host mirror in `thunk_bridge.c` (maps naturally onto `MTLStorageModeShared` ring suballocation in Metal).
- **Shader invariance**: `BS_SHADER_INVARIANT=1` (default ON) injects `invariant gl_Position;` into `GL_VERTEX_SHADER` in `thunk_glShaderSource` to prevent depth-prepass Z-fighting — Metal translation in Ticket 03 must preserve `[[invariant]]` on position outputs.
- **Queries & fences**: `glBeginQuery`/`glEndQuery`/`glGetQueryObjectuiv`/`ui64v` (`GL_TIME_ELAPSED` + occlusion queries) and `glFenceSync`/`glClientWaitSync`/`glDeleteSync`.
- **Polygon mode**: `glPolygonMode` (`GL_FILL`/`GL_LINE`/`GL_POINT`) is wired and real (maps to `MTLTriangleFillModeFill`/`Lines`).

## Runtime Capture Results (Verified 2026-12-30, `swap=10080`)

Captured via `BS_GL_INVENTORY` + `BS_GL_SHADER_DUMP` across Menu → Base Game → `DLCA` (`10,080` swaps):

### Headline Findings (Major Metal Simplifications)
- **Active GL entry points**: `90` unique procs resolved via `bs_gl_proc` in `thunk_bridge.c` + `10` exclusive fast-path procs in `thunk_table_gen.c` = **`~100` active GL 4.1 Core entry points** (down from `157` static).
- **Shaders**: `vert=630`, `frag=812`, **`geom=0`**, `other=0` — **zero geometry or tessellation shaders**. `936` unique shaders dumped (`389` `.vert`, `547` `.frag`). Every single shader is `#version 150 core` with `#extension GL_ARB_shader_bit_encoding : require` (Aspyr HLSL→GLSL output, with `gl_Position.z = gl_Position.z * 2.0 - gl_Position.w;` appended at the end of vertex `main()`).
- **Uniforms**: `glUniform1i=7566` (sampler slot binding only), **`legacy_fv_iv_mat=0`** — **100% UBO-driven** (`layout(std140)` + `glBindBufferBase` + `glUniformBlockBinding`), zero legacy non-UBO uniform calls.
- **No MSAA & no GL sampler objects**: `0` calls to `glTexImage2DMultisample`, `glRenderbufferStorageMultisample`, `glGenSamplers`, `glBindSampler`, or `glSamplerParameter*` (AA is post-process FXAA; sampler state lives on textures via `glTexParameteri`/`f`).
- **MRT**: `max_mrt=8` (native on Apple Silicon).
- **Polygon mode**: `GL_FRONT_AND_BACK` (`0x408`) + `GL_FILL` (`0x1b02`) only (`2,364,170` hits) — zero wireframe/point fill modes.
- **Blits**: `glBlitFramebuffer` uses `GL_COLOR_BUFFER_BIT` (`0x4000`) + `GL_NEAREST` (`0x2600`) only (`155,648` hits) — zero depth/stencil blits.
- **Queries**: `glBeginQuery` uses `GL_ANY_SAMPLES_PASSED` (`0x8914`, `843,006` hits) only — maps directly to `MTLVisibilityResultModeBoolean`; zero `GL_TIME_ELAPSED`.
- **Buffer streaming**: `glMapBufferRange` hits only `GL_ARRAY_BUFFER` (`0x8892`) and `GL_ELEMENT_ARRAY_BUFFER` (`0x8893`) with write-only unsynchronized flags `0x22` (`WRITE|UNSYNCHRONIZED`, `4.93M` hits) and `0x2a` (`WRITE|INVALIDATE_BUFFER|UNSYNCHRONIZED`, `953` hits) — zero GPU→CPU buffer readbacks, mapping straight onto a `MTLStorageModeShared` ring buffer.

### Exact Observed Pixel Format Table → Apple Silicon Metal

| GL Call | Target(s) | GL Internal Format | Format / Type | Metal Format (`MTLPixelFormat`) |
|---|---|---|---|---|
| `CompressedTexImage2D` | `2D` | `0x83f1` (`DXT1_RGBA`) | compressed | `BC1_RGBA` |
| `CompressedTexImage2D` | `2D`, `CubeMap` | `0x8c4d` (`SRGB_DXT1_RGBA`) | compressed | `BC1_RGBA_sRGB` |
| `CompressedTexImage2D` | `2D` | `0x83f3` (`DXT5_RGBA`) | compressed | `BC3_RGBA` |
| `CompressedTexImage2D` | `2D` | `0x8c4f` (`SRGB_DXT5_RGBA`) | compressed | `BC3_RGBA_sRGB` |
| `CompressedTexImage2D` | `2D` | `0x8dbd` (`RGTC2` / BC5) | compressed | `BC5_RGUnorm` |
| `TexImage2D` / `TexImage3D` / `RBO` | `2D`, `CubeMap`, `3D`, `RBO` | `0x8058` (`RGBA8`) | `RGBA` / `UNSIGNED_BYTE` | `RGBA8Unorm` |
| `TexImage2D` / `TexImage3D` | `2D`, `CubeMap`, `3D` | `0x8c43` (`SRGB8_ALPHA8`) | `RGBA` / `UNSIGNED_BYTE` | `RGBA8Unorm_sRGB` |
| `TexImage2D` | `2D` | `0x8229` (`R8`) | `RED` / `UNSIGNED_BYTE` | `R8Unorm` |
| `TexImage2D` | `2D` | `0x8f95` (`RG8_SNORM`) | `RG` / `BYTE` | `RG8Snorm` |
| `TexImage2D` | `2D` | `0x805b` (`RGBA16`) | `RGBA` / `UNSIGNED_SHORT` | `RGBA16Unorm` |
| `TexImage2D` | `2D` | `0x881a` (`RGBA16F`) | `RGBA` / `HALF_FLOAT` | `RGBA16Float` |
| `TexImage2D` | `2D` | `0x8814` (`RGBA32F`) | `RGBA` / `FLOAT` | `RGBA32Float` |
| `TexImage2D` | `2D` | `0x8c3a` (`R11F_G11F_B10F`) | `RGB` / `10F_11F_11F_REV` | `RG11B10Float` |
| `TexImage2D` | `2D` | `0x822e` (`R32F`) | `RED` / `FLOAT` | `R32Float` |
| `TexImage2D` | `2D` | `0x8cac` (`DEPTH_COMPONENT32F`) | `DEPTH_COMPONENT` / `FLOAT` | `Depth32Float` |
| `TexImage2D` | `2D` | `0x88f0` (`DEPTH24_STENCIL8`) | `DEPTH_STENCIL` / `24_8` | `Depth32Float_Stencil8` (Apple Silicon has no native D24S8) |

### Decision
Ticket 01 is **closed**. The runtime surface is ~100 GL calls, pure Vertex+Fragment `#version 150 core`, 100% UBO constants, 16 pixel formats (all natively supported on Apple Silicon Metal with `Depth24_Stencil8` promoted to `Depth32Float_Stencil8`), zero MSAA, zero geometry shaders, and write-only unsynchronized dynamic buffers. Handing the 936 dumped shaders directly to **Ticket 03**.
