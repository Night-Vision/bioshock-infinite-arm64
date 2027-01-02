# Spec: Visual Bugs & Ultra Fidelity (Clash in the Clouds)

- **Source Map**: `docs/wayfinder/visual-bugs-map.md` (Tickets 01–06, all closed)
- **Target Repo**: `bioshock-infinite-arm64` (`main`, baseline `028fc54`)
- **Target Config**: `~/Documents/Aspyr/BioShock Infinite/XGame/Config/XEngine.ini`
- **Status**: Verified / Complete (`b08660b`, `a878093`, `258171b`: 4096 MB default pool, `max_alloc_mb=3188.9 MB`, 0 steady-state TFC thrashing, VSync cliff eliminated -> `58.5 fps` avg)

---

## Destination

Resolve all three remaining in-game visual defects in Clash in the Clouds—(1) stuck low-mip world props & live mip popping, (2) melted/blocky table pickup Volley Guns, and (3) Wave 9 prep-room crushed blacks & jagged dark silhouettes—so the port renders at true Ultra fidelity without texture-pool thrashing.

---

## Testing & Verification Seams (Agreed Up Front)

Use existing port seams only (no new test frameworks):

1. **Primary runtime seam — `BS_TEX_PROBE=1` (`[tex-probe]` in `src/recomp/thunk_bridge.c:716–741`)**:
   - **Pass criteria**: `pool_mb >= 1400.0`, `alloc_mb < 0.75 * pool_mb` across Clash in the Clouds gameplay, and steady-state `c_lvl0(<=64)` / `tfc_mb` growth near zero (replacing the current `pool_mb=628.2`, `alloc_mb=608.3–631.4`, `4,034.7 MB` / `117,671` TFC reads over 9,800 frames).
2. **Secondary lighting/gamma seam — `BS_LUT_PROBE=1` (`[lut#] FGammaShaderParameters::Set` in `src/recomp/thunk_bridge.c:9758–9778`)**:
   - **Pass criteria**: Confirm `gamma`, `ColorScale`, and `OverlayColor` are well-formed in the Wave 9 prep room (`19.19.08` / `19.19.11`) and verify whether lifting `TEXTUREGROUP_Lightmap` starvation eliminates the crushed blacks and dark silhouettes behind Elizabeth, or isolates a gamma/color-grading parameter defect.
3. **Coupling regression seam — `BS_HITCH_PROBE=1` (`[hitch-probe]`, commit `028fc54`)**:
   - **Pass criteria**: Measure reduction in `100.8 ms` `cond` waits (`FEventMac::Wait` at `x86_sub_0005522a` / `caller=0x00055340`, previously `9,124.5 ms` = `43.4%` of hitch time) once 4.0 GB TFC streaming thrash is eliminated.
4. **Build & thunk integrity seams**:
   - `./build/test_r153_regressions` exits 0 (`OK`).
   - `python3 tools/audit_thunk_map.py` reports `problems: 0`.
5. **Visual checkpoints (Clash in the Clouds)**:
   - Wave 5 / Wave 8 control console (`19.10.09`, `19.14.34`) and gallery cash register (`19.36.39`): crisp full-res mip, no live low-res → hi-res popping on camera pan.
   - Wave 7 prep-table Volley Guns (`19.13.29`): sharp diffuse/normal/specular maps on world pickup meshes.
   - Wave 9 prep-room Elizabeth alcove (`19.19.08`, `19.19.11`) and bright gallery (`19.36.39`): no crushed blacks on Elizabeth's hair/sleeves/alcove and no jagged dark silhouette artifact behind her.

---

## Verified Root Causes (Collapsed from Tickets 01–06)

### 1. Texture Pool Saturation & Live Mip Thrashing (Tickets 01 & 05)
- **INI persistence ruled out**: `XEngine.ini` retained all 12 Ultra keys (`PoolSize=1024`, `LODDistanceBiasLevel=4`, `GraphicsQualityLevel=5`, `CullDistanceBias=0.100000`, `OverallTextureStreamingBias=1.500000`, etc.) across the Wave 1–9 run.
- **TFC I/O & GL upload thunks ruled out**: `build/hitch_cond_sync.log` recorded 31/31 TFC opens with **0 misses** (including all `DLCA` TFCs); `thunk_glTexParameteri`, `thunk_glTexImage2D`, and `thunk_glCompressedTexImage2D` pass through cleanly (`base>0=0`, `max=4096x4096`, `aniso max=16.0`).
- **Actual cause (`x86_shard_420.c:7183–7338` + `build/tex_probe_ultra.log`)**:
  - `GTexturePoolSize` (`*0x01a3d688` and `0x01bdd130`) is computed as `(vram_mb - MemoryMargin) << 20` whenever `vram_mb > 0`, **bypassing `PoolSize=1024` in `XEngine.ini`** (`L_0067d56b`).
  - Despite `thunk_CGLDescribeRenderer` returning `1920 MB` (`prop=120/121`) and `2048 MB` (`prop=131/132`), Aspyr's 32-bit OpenGL VRAM detection clamps `vram_mb` (`*0x01a3d584`) to **`768 MB`**, locking `GTexturePoolSize` to **`628.2 MB`**.
  - Simultaneously, all 20 `TEXTUREGROUP_*` entries in `XEngine.ini` carry `LODBias=-5`, forcing every texture in the level toward max cooked resolution (4096×4096) at once.
  - Result: `alloc_mb` pegs at **`608.3–631.4 / 628.2 MB` (97–100.5% full)**, thrashing **4,034.7 MB across 117,671 TFC reads** in 9,800 frames (+70–90 `c_lvl0(<=64)` evictions every 100 frames). Lower-priority props stay stuck at base mip (~32×32) and textures visibly pop between low-res and hi-res as the camera moves.

### 2. Melted / Low-Detail Table Pickup Volley Guns (Ticket 02)
- **Runtime `XCompat.ini` downgrade ruled out**: `XEngine.ini` persists `DetailMode=2`, `SkeletalMeshLODBias=0`, `LODDistanceBiasLevel=4`, `StaticMeshLODDistanceBias=0.100000`. `XCompat.ini` `[AppCompatGPU-0x8086]` ends at Intel GMA 4 Series (`0x2E13`) and has no Intel HD 4000 (`0x00024400` / `0x0166`) downgrade rule.
- **Actual cause**: Shared with Ticket 01. World pickup weapon meshes are lower-poly than first-person viewmodels by design; starving their diffuse/normal/specular maps at mip 4–5 inside the 628.2 MB pool removes all surface detail and makes them read as melted blobs.

### 3. Wave 9 Prep-Room Crushed Blacks & Jagged Dark Silhouettes (Tickets 03 & 06)
- **In-scope defects (HITL confirmed)**: (a) crushed blacks on Elizabeth's hair/sleeves and dark interiors (`19.19.08`, `19.19.11`, `19.36.39`) and (b) jagged dark silhouette shapes behind Elizabeth in `19.19.08` / `19.19.11`.
- **Dropped GL state ruled out**: `thunk_glEnable_cached` / `thunk_glDisable_cached` (`src/recomp/thunk_bridge.c:13600–13619`) pass all caps (including `GL_FRAMEBUFFER_SRGB`) through unmodified, and `[gl-guard]` recorded **0 dropped blend calls** across `hitch_cond_sync.log` and `tex_probe_ultra.log`.
- **Remaining mechanism**: `TEXTUREGROUP_Lightmap` shares the same saturated 628.2 MB pool (`LODBias=-5`), and `XEngine.ini` contains `DisplayGamma=2.2` / `2.200000`. Run `BS_LUT_PROBE=1` alongside the pool fix to separate lightmap mip starvation from any `FGammaShaderParameters::Set` (`gamma` / `ColorScale` / `OverlayColor`) mis-scaling.

### 4. Coupling to 100.8 ms `cond` Hitches (Ticket 04)
- `caller=0x00055340` inside `x86_sub_0005522a` (`x86_shard_036.c:163`) is `FEventMac::Wait(DWORD WaitTime)` (`0x102` = `WAIT_TIMEOUT`, `gettimeofday` + `pthread_cond_timedwait`).
- `FRenderingThread` calls `FEvent::Wait(100)` when the render command queue drains while waiting on the game thread. The 4.0 GB TFC streaming thrash stalls the game thread and triggers these 100.8 ms `cond` waits (`43.4%` of all hitch time).

---

## Implementation Decisions

1. **Part 1 — `XEngine.ini` (`~/Documents/Aspyr/BioShock Infinite/XGame/Config/XEngine.ini`, preserve CRLF)**:
   - Under `[SystemSettings]`, change `LODBias=-5` → `LODBias=0` on all `TEXTUREGROUP_*` entries (standard UE3 Ultra default; keep `MinLODSize=1,MaxLODSize=4096`, `MinMagFilter=Aniso`, `MaxAnisotropy=16`, and all 12 previously applied Ultra LOD/distance keys).
2. **Part 2 — `src/recomp/thunk_bridge.c` (zero edits to `src/recomp/x86_shards/`)**:
   - Lift the `768 MB` VRAM / `628.2 MB` `GTexturePoolSize` clamp so UE3 gets real headroom on Apple Silicon unified memory:
     - Default target pool: **`1536 MB`** (overrideable via env var `BS_POOL_MB=<MB>`, with `BS_POOL_MB=0` disabling the override for A/B control).
     - Apply cleanly when `GTexturePoolSize` (`*0x01a3d688` and `0x01bdd130`) is initialized, ensuring safety within 32-bit guest address space and passing `test_r153_regressions` and `tools/audit_thunk_map.py`.
3. **Part 3 — Wave 9 Crushed-Blacks & Silhouette Gate (Ticket 06)**:
   - Capture one Clash in the Clouds verification run with `BS_TEX_PROBE=1 BS_LUT_PROBE=1 BS_HITCH_PROBE=1`:
     - Verify `[tex-probe]` hits `pool_mb >= 1400`, `alloc_mb < 0.75 * pool_mb`, and flat steady-state TFC reads.
     - Inspect `[lut#]` (`gamma`, `ColorScale`, `OverlayColor`) in the Wave 9 Elizabeth alcove and visually verify whether lifting lightmap/texture pool starvation resolved (a) and (b), or if a targeted gamma/shader follow-up is needed.

---

## Out of Scope

- Pure frame-pacing / FPS optimizations unrelated to visual bugs (any residual post-pool `cond` or `other` hitches belong in a separate perf pass after this spec ships).
- Any modification to Steam `GameData` files.
- Any hand-editing of generated `src/recomp/x86_shards/*.c` or `src/recomp/thunk_table_gen.c`.
- Diagnostic probes enabled by default (all `BS_*_PROBE` knobs stay env-gated, default OFF, silent when unset).
