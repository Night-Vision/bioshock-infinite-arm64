# Spec: Remaining Compatibility & Performance Pass (2026-12-24)

## Context & Decisions Already Made

This spec records the decisions settled in the 2026-12-24 performance, crash-triage, and lifting session so follow-up sessions can execute each slice cleanly without re-litigating root causes.

Current verified baseline (`033a12f`):
- **Lifting coverage**: `99.217%` clean (`99,479 / 100,264` functions).
- **Performance & telemetry**: `x86_call` cold paths outlined + `x86_lookup` inlined + `X86_CALL_AUDIT=1` gated; `glUnmapBuffer` dirty-page coalescing landed; `glBindFramebuffer` / `glEnable` / `glDisable` cached for `glBlitFramebuffer`; env-gated `BS_PERF_LOG=1` / `BS_HITCH_LOG=1` and `tools/perf_watch.sh` landed; `src/runner/x86_trap.c` now dumps per-thread TLS `g_x86_current_cpu` (`src=tls` vs `src=main`).
- **Burial at Sea – Episode 1 (`DLCB`)**: Boots and plays cleanly past the intro/noir transition without Elizabeth's dress flicker or fullscreen scaling bugs; `sig=14(SIGALRM)` during DLC continue was `X86_ALARM=45` expiring mid-load (not a crash).
- **Burial at Sea – Episode 2 (`DLCC`)**: Wired in `src/recomp/thunk_bridge.c` (`BS_APPID_DLC_DLCC = 214932u`, `DLC/DLCC`), not yet playtested end-to-end.

---

## Testing Seams (Agreed Before Implementation)

All work under this spec is verified through **two existing seams** (no new test frameworks):

1. **Offline unit & contract seam**:
   - `python3 tools/audit_thunk_map.py` (`problems: 0`).
   - `./build/test_r153_regressions` + `/opt/homebrew/bin/ctest --test-dir build --output-on-failure -E integration_smoke` (holding `build/.build.lock` via Python `fcntl.flock` for builds/tests).
2. **Live runtime & profiling seam**:
   - `X86_ALARM=45 BS_PERF_LOG=1 ./build/x86_trap_runner` (bounded smoke / menu-to-gameplay check) and `X86_ALARM=0 BS_PERF_LOG=1 ./build/x86_trap_runner` (interactive playtest, paired with `./tools/perf_watch.sh` for 10s-per-60s `sample` bursts).

---

## Implementation Decisions (Remaining Compatibility & Perf Work)

### 1. Fix `0xfffffdfc` `SIGSEGV` in `AXReactiveSkeletalMeshActor::~AXReactiveSkeletalMeshActor()` (`O` → `Esc` / shutdown)
- **Measured crash**: `fault_addr=0xfffffdfc` at unslid `pc = 0x10332be90` (`_x86_sub_01354b60+0xc4`, `src/recomp/x86_shards/x86_shard_1506.c:1078`, `str w10, [x8, x9]`), called via `_x86_call+0x32c` (`lr = 0x100821478`).
- **Root cause hypothesis to confirm with new `src=tls` crash dump**: `this = 0xfffffdfc` (`NULL - 0x204`) comes from a multiple-inheritance non-virtual destructor thunk (e.g., `0x00f950f8`/`0x00f95114` `AXProtectionObjectiveActor` or `0x013c0152`/`0x013c016e`) invoked with a `NULL` base pointer or stale vtable slot during task-menu (`O` → `Esc`) / actor teardown.
- **Required action**:
  1. Reproduce once with `033a12f` to capture the faulting thread's real TLS registers & EBP backtrace (`src=tls`).
  2. Identify the exact caller/thunk adjusting `NULL` by `-0x204` (or missing null-guard / wrong lifted instruction in the caller).
  3. Fix the root cause (lifter fix + relift if it is a lifted-code bug, or `extra_shards/` / runtime fix if it is a host-side thunk/object-lifecycle mismatch) and add a regression test in `tests/test_r153_regressions.c`.

### 2. Implement `_GetCurrentEventQueue` (`0x013ef4bc`) & Remaining Boot Carbon/CF/Quartz Thunks — COMPLETE (`43beda6` + Steamworks bridge)
- **Progress (2026-12-29, verified in `4b9ca4e` / `build/play_4b9ca4e.log` + full Steamworks bridge)**:
  - `_GetCurrentEventQueue` (`0x013ef4bcu`) implemented (`thunk_GetCurrentEventQueue`).
  - `_CFDataCreate`, `_SetFrontProcess`, and the 5 `CGColorSpace`/`CGDataProvider`/`CGImage` boot thunks implemented in `43beda6`; `build/play_4b9ca4e.log` (34,070 frames) confirmed `0` non-Steam `[thunk] unimpl` calls.
  - Full native Steamworks integration landed across 4 zero-shard-recompile commits:
    - `ISteamRemoteStorage v004` (`bs_rs_dispatch`) bridged to live `SteamAPI_SteamRemoteStorage_v016` Steam Cloud (normalizing `SaveData\` → `savedata/`, clamping `GetQuota` `uint64_t` → `int32_t`, widening `g_rs_dummy_vma` vtable to 32 slots to eliminate `0xca11ab1e` missing target).
    - `ISteamUserStats` (`v013`, slots 0–14 & 19), `ISteamFriends` (`v018`, slots 19 & 21), `ISteamUtils` (`v011`, slots 5, 9, 10, 16), and `ISteamApps` (`v009`, live `BIsDlcInstalled` fallback) bridged via `dlsym`.
    - `_SteamAPI_RegisterCallback`, `_SteamAPI_UnregisterCallback`, `_SteamAPI_RegisterCallResult`, `_SteamAPI_UnregisterCallResult`, and `_SteamAPI_RunCallbacks` bridged via `SteamAPI_ManualDispatch_*`, with `GameOverlayActivated_t` (`331`) releasing/restoring macOS relative mouse lock for Shift+Tab overlay; unused dedicated-server getters (`_SteamGameServer`, `_SteamGameServerNetworking`, `_SteamMasterServerUpdater`) registered as `thunk_ret0` (`0` remaining `[thunk] unimpl`).
    - `tools/run_with_steam.sh` added to set `SteamAppId=8870` / `SteamGameId=8870`, ensure `steam_appid.txt`, and inject macOS `gameoverlayrenderer.dylib` when an `arm64` slice is present.

### 3. Close Remaining Lifter Gaps (`3` Intentional Traps + `781` Reentry-Fallback Functions)
- **Progress (2026-12-27, `a58953d` + `e46b760`; confirmed `reentry_fallback=0` across 56,670 frames in `ab8` and 34,070 frames in `play_4b9ca4e.log`)**:
  - `0x0081a230u` (`div cl` in `src/recomp/x86_shards/x86_shard_533.c:1870`) is lifted and sweep-patched (`e46b760`).
  - Remaining `3` standalone traps (`0x000524ceu`, `0x00f6ae18u`, `0x004c3357u`) are confirmed intentional `ud2` / `int3` assert sites.
- **Measured reentry-fallback sites**: `1,732` `x86_reentry_fallback()` calls across `781` functions (dynamic jump-table / PIC switch targets).
- **Required action**:
  1. Never hand-edit `src/recomp/x86_shards/`; regenerate affected shards through the lifter and commit cleanly.
  2. Only expand dynamic jump-table lifting for functions that actually log `[x86] REENTRY FALLBACK` during base-game or DLC playtests.

### 4. Burial at Sea – Episode 2 (`DLCC`) End-to-End Verification
- **Progress (2026-12-29, `4b9ca4e` / `build/play_4b9ca4e.log`)**:
  - Bink ring widened to `131072` frames (`2.73s`) and `[audio-probe]` gated behind `BS_AUDIO_PROBE=1` (`85ec4c8`); fullscreen `NSWindow` WindowServer shadow disabled (`4b9ca4e`).
  - Verified live across 34,070 frames (~10 min, Burial at Sea Ep. 2 Manta Ray Lounge): `glErr=0x0`, `nerrs=0`, `audio-probe=0`, `reentry=0`, `24.75M` draws, `16.45M` GL maps (`faults=0`), clean exit `eax=0`; gameplay (`df>=200`): `med=58.2 p10=56.0 <55=4.9%`, heavy (`df>=900`): `med=59.9 p10=55.8 <55=8.2%`.
- **Required action**:
  1. Rebuild `x86_trap_runner` incrementally and verify live Steamworks integration (Steam Cloud save sync, achievement unlock/store, Shift+Tab overlay + mouse release/restore) via `./tools/run_with_steam.sh`.
  2. Continue playtesting deeper into Rapture checkpoints, pause/task menus, and save/reload; capture any `[x86] MISSING` or `src=tls` trap logs.

### 5. Follow-Up Performance Pass — COMPLETE (`dfe84e4`, `ab8_fast_thunks_live.log`)
- **Closed via [`docs/spec-2026-12-27-perf-60fps.md`](spec-2026-12-27-perf-60fps.md) and [`docs/spec-2026-12-29-x86-call-cpu-hotpath.md`](spec-2026-12-29-x86-call-cpu-hotpath.md)**:
  - GL write-watch replaced by RW host mirror (`0` faults across `31.4M` maps); `x86_call` reduced from `20.8–23.3%` to `7.9%`; `x86_thunk_cdecl_dispatch` reduced from `4.0%` to `0.9%` (`x86_thunk_cdecl_dispatch_fast`).
  - Gameplay (`df>=200`): `58.7 FPS` median (`<55=5.0%`, `<50=0.8%`); heavy (`df>=900`): `59.9 FPS` median (`<40=0.0%`).
  - Remaining GPU/driver ceiling (`iokit_user_client_trap` `5.0%`, `_platform_memmove` `3.1%`) is OpenGL-on-Metal driver overhead; native Metal replacement remains explicitly deferred.

---

## Out of Scope (Explicitly Deferred / Refused)

- **Hand-editing generated shards (`src/recomp/x86_shards/`)**: Forbidden by `CONTRIBUTING.md`; all shard changes must come from `recomp/lift_x86.py` or `src/recomp/extra_shards/`.
- **Modifying `GameData` or committing Steam assets**: Forbidden by `CONTRIBUTING.md`; use `BS_ASSET_OVERRIDE` only.
- **Always-on stderr logging**: All performance, hitch, and diagnostic probes (`BS_PERF_LOG`, `BS_HITCH_LOG`, `X86_CALL_AUDIT`) remain env-gated and silent when unset.
- **Replacing the OpenGL backend with native Metal**: Out of scope for this compatibility pass; stay on the existing SDL2/OpenGL bridge.
- **Touching unrelated uncommitted repo files** (`.gitignore`, `README.md`, `plan.md`, `docs/superpowers/plans/...`): Never stage or modify them.
