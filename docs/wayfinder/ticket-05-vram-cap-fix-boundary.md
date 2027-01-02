# Ticket 05: VRAM Cap & Fix Boundary

- **Type**: `wayfinder:research`
- **Mode**: AFK
- **Map**: [visual-bugs-map.md](visual-bugs-map.md)
- **Status**: Closed

## Question

What writes `768` into `vram_mb` (`*(int64_t*)MEM32(0x01a3d584u)`) despite `CGLDescribeRenderer` returning `1920 MB` / `2048 MB`, and which fix boundary should the spec choose?

## Resolution

- **Exact guest behavior (`x86_shard_420.c:7183–7338`)**:
  - `GTexturePoolSize` (`*0x01a3d688` and `0x01bdd130`) is computed as `(vram_mb - MemoryMargin) << 20` whenever `vram_mb > 0`, **bypassing `PoolSize=1024` in `XEngine.ini`** (`L_0067d56b`).
  - Because `vram_mb` (`*0x01a3d584`) is clamped to `768` MB by Aspyr's 32-bit OpenGL VRAM detection (despite `thunk_CGLDescribeRenderer` returning `1920 MB` for props `120`/`121`), `GTexturePoolSize` is locked to **`628.2 MB`**.
  - Simultaneously, all 20 `TEXTUREGROUP_*` entries in `XEngine.ini` have `LODBias=-5`, forcing every texture in the level toward max cooked resolution (4096×4096) and overflowing the 628.2 MB pool (`alloc_mb=631.4 / 628.2 MB`, 4.0 GB TFC thrash).
- **Recommended fix boundary for `/to-spec` (two-part, zero `x86_shards/` edits)**:
  1. **`XEngine.ini` (`[SystemSettings]`)**: Reset `TEXTUREGROUP_*` `LODBias=-5` → `0` (standard UE3 Ultra default) so non-hero/distant textures don't force-evict close-up props.
  2. **`src/recomp/thunk_bridge.c`**: Lift the `768 MB` VRAM / `628.2 MB` pool clamp (e.g. patch `GTexturePoolSize` at `*0x01a3d688` / `0x01bdd130` or `*0x01a3d584` once initialized, with optional `BS_POOL_MB` env knob defaulting to `1536` MB) so `pool_mb` has comfortable headroom (`alloc_mb < 75%` of `pool_mb`, near-zero TFC thrashing).
