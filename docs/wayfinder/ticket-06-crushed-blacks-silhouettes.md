# Ticket 06: Crushed Blacks & Dark Silhouettes

- **Type**: `wayfinder:research`
- **Mode**: AFK
- **Map**: [visual-bugs-map.md](visual-bugs-map.md)
- **Status**: Closed

## Question

What causes **(a) crushed blacks on Elizabeth's hair/sleeves and dark interiors** (`19.19.08`, `19.19.11`, `19.36.39`) and **(b) the jagged dark silhouette shapes behind Elizabeth** (`19.19.08`, `19.19.11`)?

## Resolution

- **Ruled out GL state drops**: `thunk_glEnable_cached` / `thunk_glDisable_cached` (`src/recomp/thunk_bridge.c:13600–13619`) forward all capabilities (including `GL_FRAMEBUFFER_SRGB`) untouched, and `[gl-guard]` logged **0 dropped blend calls** across both `build/hitch_cond_sync.log` and `build/tex_probe_ultra.log`.
- **Remaining mechanism & spec check**: `XEngine.ini` has `DisplayGamma=2.2` (duplicated), `AmbientOcclusion=True`, `DynamicShadows=True`, `Bloom=True`. The repo already has an env-gated **`BS_LUT_PROBE=1`** (`[lut#] FGammaShaderParameters::Set` at `thunk_bridge.c:9758`) that logs `gamma`, `ColorScale`, and `OverlayColor` per frame.
- **Decision for `/to-spec`**: Include a 1-run `BS_LUT_PROBE=1` verification gate in the Wave 9 prep room (`19.19.08`/`19.19.11`) to confirm whether `gamma` / `ColorScale` / `OverlayColor` is mis-scaled (e.g. double-gamma or crushed shadow floor) or whether `DisplayGamma` + ambient/lightmap mip starvation (from Ticket 05's 628 MB pool overflow starving `TEXTUREGROUP_Lightmap`!) is crushing the alcove shadows and making the background props behind Elizabeth silhouette out.
