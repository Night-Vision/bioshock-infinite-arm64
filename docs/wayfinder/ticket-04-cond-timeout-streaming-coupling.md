# Ticket 04: Cond-Wait & Streaming Coupling

- **Type**: `wayfinder:research`
- **Mode**: AFK
- **Map**: [visual-bugs-map.md](visual-bugs-map.md)
- **Status**: Closed

## Question

In `build/hitch_cond_sync.log`, `cond` accounts for 9,124.5 ms (43.4% of all hitch time) in exact ~100.8 ms chunks (`101.0(1)`, `202.0(2)`, `303.0(3)`, `403.1(4)`). Which guest callsite is executing that 100 ms `pthread_cond_timedwait` on the render thread, and is it coupled to the texture/mesh streaming worker or an independent game-thread sync?

## Resolution

- **Identified callsite**: `caller=0x00055340` inside `x86_sub_0005522a` (`src/recomp/x86_shards/x86_shard_036.c:163`) is **`FEventMac::Wait(DWORD WaitTime)`** (returns `0x102` = `WAIT_TIMEOUT`, calls `gettimeofday` at `0x013f01e2` + `pthread_cond_timedwait` at `0x013f02ea`).
- **Coupling verdict**: `FRenderingThread` calls `FEvent::Wait(100)` whenever the render command queue drains while waiting on the game thread. Because the 628.2 MB texture pool is currently thrashing **4.0 GB of TFC reads (117,671 reads)**, streaming bursts stall the game thread and directly trigger these 100.8 ms render-thread `cond` waits. Fixing [Ticket 05](ticket-05-vram-cap-fix-boundary.md) first will eliminate streaming-induced `cond` stalls and cleanly expose any residual non-streaming game-thread stalls.
