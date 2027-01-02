# Steam Mod Ticket 03: GL Polish — Exit-to-Desktop Hang & `DLCA` Verification

- **Map**: [steam-mod-release-map.md](steam-mod-release-map.md)
- **Label**: `wayfinder:research`
- **Mode**: AFK / HITL
- **Status**: **DONE (2026-12-29)** — Live Mac verified (`DLCA` arena + clean exit-to-desktop)
- **Blocked by**: None

## Root-Cause Findings (2026-12-29)

Comparing `build/ab9_atrium_no_overlay_live.log` (hang: rendering stopped at `[gl-swap] count=21530`, zero `[thread] exit` lines appeared over the next 40+ seconds while `__psynch_cvwait` and `mach_msg2_trap` climbed in `BS_ALL_PROF`) against `build/ab10_slice2_live.log` (clean exit: immediately after `[gl-swap] count=13410`, the three Wwise audio threads `0x00129d60`, `0x001470d0`, `0x001a6e60` exited, followed by `XEngine.ini` save, `[steam] SteamAPI_Shutdown() complete`, and `[x86-trap] Exited cleanly eax=0`) identified three teardown hazards in Wwise/CoreAudio and Mach synchronization shims:

1. **CoreAudio `render_callback` ↔ `AUGraphStop()` AB-BA deadlock (`src/platform/audio_coreaudio.c`, `src/recomp/thunk_bridge.c`)**:
   - The Wwise CoreAudio render callback `x86_sub_0012a940` (`x86_shard_101.c:2424`), invoked via `audio_coreaudio.c:render_callback()` → `wwise_on_buffer_consumed()`, acquires Wwise's mutex (`_pthread_mutex_lock` at `0x013f033eu` on `inRefCon + 0x1c`).
   - During `FEngineLoop::Exit()` → Wwise teardown (`x86_sub_0012ab30`, `x86_shard_101.c:2918-2954`), calling `AudioOutputUnitStop()` (`bs_audio_stop()`) synchronously blocks in `mach_msg2_trap` waiting for CoreAudio's IO thread to exit `render_callback()`, while `render_callback()` could enter or re-enter `wwise_on_buffer_consumed()` and block in `__psynch_cvwait` / `_pthread_mutex_lock` on Wwise's shutting-down audio state.
   - **Fix**: Added `_Atomic bool stopping` in `BioShockAudioState` (`src/platform/audio_coreaudio.c`) and `g_wwise_stopping` (`src/recomp/thunk_bridge.c`). Both are set before `AudioOutputUnitStop()` / `bs_audio_stop()` / `bs_audio_shutdown()` (`thunk_AUGraphStop`, `thunk_AudioOutputUnitStop`, `thunk_AudioUnitUninitialize`, `thunk_AUGraphClose`), causing `render_callback()` and `wwise_on_buffer_consumed()` to immediately emit silence and return without re-entering guest x86 code during teardown. Cleared on `bs_audio_start()` / `thunk_AUGraphStart()`.
2. **Mach `semaphore_destroy` missing wakeup (`src/recomp/thunk_bridge.c`)**:
   - Wwise thread teardown (`x86_sub_00129d60`, `x86_shard_101.c:820`) calls `semaphore_destroy` (`0x013f03c8u`). Real macOS Mach `semaphore_destroy` wakes all blocked `semaphore_wait` waiters with `KERN_TERMINATED` (`37`).
   - Previously, `bs_sem_t` did not broadcast `s->cv` or mark the semaphore destroyed; it called `pthread_cond_destroy` (failing with `EBUSY`) and freed `s` while waiters stayed parked in `__psynch_cvwait` (permanent hang + UAF).
   - **Fix**: Added `waiters` and `destroyed` tracking to `bs_sem_t`. `thunk_semaphore_destroy()` locks `s->mu`, sets `s->destroyed = 1`, broadcasts `s->cv`, and frees `s` only when `waiters == 0` (otherwise the last waking `thunk_semaphore_wait()` waiter frees `s` and returns `37u` / `KERN_TERMINATED`).
3. **`thunk_pthread_cond_destroy` UAF/hang hazard (`src/recomp/thunk_bridge.c`)**:
   - Previously called `pthread_cond_destroy(c)` and unconditionally `free(c)` without broadcasting or checking `rc == 0`.
   - **Fix**: Broadcast `c` before `pthread_cond_destroy(c)` and only `free(c)` when `rc == 0`.
4. **Optional shutdown trace (`BS_EXIT_TRACE=1`, default OFF)**:
   - Added env-gated `[exit-trace]` stderr logging in `thunk_AUGraphStop`, `thunk_AUGraphClose`, `thunk_pthread_join`, and `thunk_semaphore_destroy` (when waking waiters) to pinpoint any residual shutdown delay if one ever recurs. Silent when unset.
5. **`DLCA` (Clash in the Clouds) static audit**:
   - Verified `BS_APPID_DLC_DLCA = 214930u` (`DLC/DLCA`) is already wired in `bs_steam_dlc_installed()` (`src/recomp/thunk_bridge.c:2299-2319`) alongside `DLCB` (`214931`) and `DLCC` (`214932`).
   - With Ticket 04 complete (`100.00%` static lifting / `0` fallbacks, `100.0%` callable import thunks / `1,047/1,047`), no unlifted opcodes or unwired stubs can trap `DLCA`.

## Question to Decide

Before calling the OpenGL 4.1 port release-ready for a Steam mod:
1. **Intermittent exit-to-desktop shutdown hang**: Resolved in code (see Root-Cause Findings above); needs repeated live Mac quit-cycle confirmation (`eax=0` and `SteamAPI_Shutdown() complete`).
2. **Clash in the Clouds (`DLCA`) parity**: Statically wired and 100% thunk/lifter covered; needs one live Mac playtest log confirming arena load, combat, HUD, audio, and clean exit with `glErr=0x0`.

## Constraints

- Locate Steam `GameData` read-only via `scripts/find_gamedata.sh`; never modify `GameData`.
- Any diagnostic/shutdown trace probe must be env-gated, default OFF, and silent when unset.
- Must pass `python3 tools/audit_thunk_map.py` (`problems: 0`) and `ctest --test-dir build -j4 -E integration_smoke --output-on-failure`.

## Why This Blocks the Route

Requiring users to Force Quit on exit or shipping an untested DLC breaks the "playable mod" bar, and both issues can be resolved directly on the existing `58.8 FPS` OpenGL backend without waiting on Metal.

## Resolution Criteria

- [x] Root-cause and implement fix for the intermittent exit-to-desktop hang (`src/platform/audio_coreaudio.c`, `src/recomp/thunk_bridge.c`), passing `audit_thunk_map.py` (`problems: 0`, `1047/1047`).
- [x] Verify repeated live Mac quit cycles exit cleanly (`[steam] SteamAPI_Shutdown() complete`, `[x86-trap] Exited cleanly eax=0`, no 40s hang) — confirmed live on Mac (2026-12-29).
- [x] Capture/confirm live `DLCA` (Clash in the Clouds) arena playtest with clean exit — confirmed live on Mac (2026-12-29).
