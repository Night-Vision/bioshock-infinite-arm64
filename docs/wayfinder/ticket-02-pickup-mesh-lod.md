# Ticket 02: Pickup Mesh LOD

- **Type**: `wayfinder:research`
- **Mode**: AFK
- **Map**: [visual-bugs-map.md](visual-bugs-map.md)
- **Status**: Closed

## Question

Why do both Volley Guns on the Wave 7 prep table (`19.13.29`) render as blocky, collapsed low-poly LOD meshes with blurry textures at arm's length, despite `LODDistanceBiasLevel=4`, `StaticMeshLODDistanceBias=0.100000`, `SkeletalMeshLODDistanceBias=0.100000`, and `MassiveLODDistanceBias=0.100000` persisting in `XEngine.ini`?

## Resolution

- **Runtime INI/AppCompat override ruled out**: `XEngine.ini` persists `DetailMode=2`, `SkeletalMeshLODBias=0`, `LODDistanceBiasLevel=4`, and `StaticMeshLODDistanceBias=0.100000`. `XCompat.ini` `[AppCompatGPU-0x8086]` ends at Intel 4 Series (`0x2E13`) and has no Intel HD 4000 (`0x00024400` / `0x0166`) downgrade rule.
- **Root cause**: Shared with [Ticket 01](ticket-01-texture-mip-promotion.md). UE3's world-pickup weapon mesh is lower-poly than the first-person viewmodel by design; when its diffuse/normal/specular textures are starved at mip 4–5 (~32×32) by the 100%-saturated 628.2 MB texture pool, it loses all surface definition and reads as a melted low-poly blob. Resolving [Ticket 05](ticket-05-vram-cap-fix-boundary.md) addresses both Ticket 01 and Ticket 02 (verify on the Wave 7 table Volley Guns).
