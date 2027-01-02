# Wayfinder Map: Visual Bugs (Ultra Fidelity)

- **Label**: `wayfinder:map`
- **Status**: Ready for `/to-spec` (all decision tickets closed)
- **Location**: `docs/wayfinder/`
- **Rule**: Plan only — no production code changes until handed off to `/to-spec` and implementation.

## Destination

A single spec covering root causes and fixes for all three remaining in-game visual defects (stuck low-mip props, stuck low-LOD pickup meshes, and prep-room dark silhouette/crushed blacks) so Clash in the Clouds renders at true Ultra fidelity.

## Frontier (Open, Unblocked Tickets)

_(Empty — all decision tickets are resolved. Ready to hand off to `/to-spec`.)_

## Decisions So Far

- **INI persistence ruled out** (pre-map): `XEngine.ini` kept all 12 Ultra keys across the Wave 1–9 run; bugs are runtime/port behavior.
- **[Ticket 01: Texture mip promotion](ticket-01-texture-mip-promotion.md)** (Closed): `vram_mb=768` bypasses `PoolSize=1024` and clamps `pool_mb=628.2`, while `LODBias=-5` pegs `alloc_mb=631.4/628.2 MB` (100.5% full) and causes 4.0 GB of nonstop TFC thrashing / live mip popping.
- **[Ticket 02: Pickup mesh LOD](ticket-02-pickup-mesh-lod.md)** (Closed): `XCompat.ini` has no Intel HD 4000 downgrade rule; table Volley Guns look melted due to the same Ticket 01 texture-pool starvation on lower-poly world pickup meshes.
- **[Ticket 03: Prep-room lighting & Elizabeth](ticket-03-prep-room-lighting-elizabeth.md)** (Closed, HITL): Confirmed in-scope defects in `19.19.08`/`19.19.11` are **(a)** crushed blacks on Elizabeth's hair/sleeves/room and **(b)** the jagged dark silhouette shapes behind her.
- **[Ticket 04: Cond-wait & streaming coupling](ticket-04-cond-timeout-streaming-coupling.md)** (Closed): `caller=0x00055340` (`x86_sub_0005522a`) is `FEventMac::Wait(100ms)` on the render thread waiting for the game thread; directly coupled to the 4.0 GB TFC streaming thrash during bursts.
- **[Ticket 05: VRAM cap & fix boundary](ticket-05-vram-cap-fix-boundary.md)** (Closed): Two-part fix boundary — reset `TEXTUREGROUP_*` `LODBias=-5` → `0` in `XEngine.ini`, and lift the `768 MB` / `628.2 MB` `GTexturePoolSize` clamp in `src/recomp/thunk_bridge.c` (default ~`1536 MB`, `BS_POOL_MB` overrideable).
- **[Ticket 06: Crushed blacks & dark silhouettes](ticket-06-crushed-blacks-silhouettes.md)** (Closed): Ruled out dropped GL sRGB/blend state (`0` `[gl-guard]` drops); gate in spec with `BS_LUT_PROBE=1` + re-check after lifting the texture pool (since `TEXTUREGROUP_Lightmap` is also subject to the 628 MB pool overflow).

## Not Yet Specified (Fog of War)

_(Cleared — verification loop is folded into the handoff spec: `BS_TEX_PROBE=1` asserting `pool_mb >= 1400`, `alloc_mb < 0.75 * pool_mb`, steady-state TFC reads near zero, plus `BS_LUT_PROBE=1` in Wave 9 prep room and visual check of control console, table Volley Guns, and Elizabeth alcove.)_

## Out of Scope

- Pure frame-pacing / FPS optimizations unrelated to visual bugs (any residual post-pool `cond` waits belong in a separate perf pass).
- Steam `GameData` modifications or hand-editing `src/recomp/x86_shards/`.
