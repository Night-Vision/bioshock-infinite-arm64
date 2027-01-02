# Ticket 01: Texture Mip Promotion

- **Type**: `wayfinder:research`
- **Mode**: AFK
- **Map**: [visual-bugs-map.md](visual-bugs-map.md)
- **Status**: Closed

## Question

Why do specific world/prop textures (control console in `19.10.09`/`19.14.34`, table Volley Guns in `19.13.29`, cash register in `19.36.39`) stay stuck at their lowest mipmap or visibly pop between low-res and hi-res on the fly even with `PoolSize=1024` persisted in `XEngine.ini`?

## Resolution

**Root cause proven via `build/tex_probe_ultra.log` + `src/recomp/x86_shards/x86_shard_420.c:7183–7295`:**

1. **TFC I/O & GL mip thunks are healthy** (31/31 TFC opens, 0 misses; `base>0=0`, `max=4096x4096`, `aniso max=16.0`).
2. **`PoolSize=1024` in `XEngine.ini` is bypassed at runtime**: In `x86_shard_420.c:7183–7295`, the engine checks `vram_mb` (`*(int64_t*)MEM32(0x01a3d584u)`). Only when `vram_mb <= 0` (or the cmdline flag at `0x16926cc` is set) does it read `PoolSize` (`L_0067d56b`). Because `vram_mb = 768`, it takes `L_0067d5c4` and clamps `GTexturePoolSize` to **`628.2 MB`**.
3. **100% pool saturation + continuous TFC thrashing**: `build/tex_probe_ultra.log` shows `pool_mb=628.2` vs `alloc_mb=608.3..631.4` (**97–100.5% full**), reading **4,034.7 MB across 117,671 TFC reads** in 9,800 frames (+70–90 `c_lvl0(<=64)` evictions every 100 frames). Compounded by `LODBias=-5` on all 20 `TEXTUREGROUP_*` lines in `XEngine.ini`, the pool overflows constantly, forcing live mip evictions ("low-res → hi-res on the fly") and leaving lower-priority props stuck at base mip.

**Graduated follow-up**: [Ticket 05: VRAM cap & fix boundary](ticket-05-vram-cap-fix-boundary.md).
