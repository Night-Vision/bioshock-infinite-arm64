# Wayfinder Map: Steam Mod Release (Phase 1)

- **Label**: `wayfinder:map`
- **Status**: **CLEARED (2026-12-29 — All 4 Phase 1 tickets DONE; ready for implementation)**
- **Location**: `docs/wayfinder/`
- **Rule**: Plan only — resolve the four decision tickets below before handing off to `/to-spec` → `/to-tickets`.

## Destination

A clean-room, legally distributable, end-to-end **Steam Mod / ARM64 Launcher** for owners of BioShock Infinite on macOS (Apple Silicon, macOS 12+), built on the already-playable **`58.8 FPS` OpenGL 4.1 backend** (`ab10_slice2_live.log`, heavy atrium `58.1 FPS`, `0.0% <55 FPS`, `glErr=0x0`, live Steam achievements and playtime) — with **100% honest lifter & thunk coverage** in `README.md`, zero redistributed copyrighted game code/assets, seamless Steam Play integration, clean shutdown, and full Base Game + `DLCA` + `DLCB` + `DLCC` verification.

Once Phase 1 ships, **[metal-backend-map.md](metal-backend-map.md)** becomes Phase 2 (future-proofing / retiring OpenGL / 2K–Aspyr native Metal pitch).

## Current Verified Baseline (2026-12-29)

- **Runtime & Performance (`67ed678`, `ab10_slice2_live.log`, `BS_STEAM_OVERLAY=0`)**:
  - `all >=300 draws/f`: `58.8 FPS` median (`2.5% <55 FPS`)
  - `ultra >=1400 draws/f`: `59.1 FPS` median (`0.0% <55 FPS`)
  - `atrium >=1600 draws/f`: `58.1 FPS` median (`0.0% <55 FPS`)
  - Steam achievements (`Twofer`, `Dead Drop`) and playtime verified live.
- **Lifter & Thunk Coverage (COMPLETE 2026-12-29 across `1,612` shards / `100,264` functions):**
  - **Lifter (`100.00%` lifted, `0` fallbacks):** `100,261 / 100,264` clean functions with `0` `x86_reentry_fallback()` sites; the only `3` standalone traps are intentional `ud2`/`int3` assert traps from the original binary (plus `553` inline `div`/`idiv` divide-by-zero guards).
  - **Import thunks (`1,047 / 1,047` = `100.0%` callable stubs wired, `0` unwired):** `627` existing wires + `420` new wires in `src/recomp/thunk_coverage.c` (`102` Tier 1 real native thunks + `318` Tier 2 audited explicit shims), enforced by `tools/audit_thunk_map.py` (`problems: 0`).
- **GL Polish & Content Parity (COMPLETE 2026-12-29)**:
  - Intermittent exit-to-desktop shutdown hang (`__psynch_cvwait` / `mach_msg2_trap`) — **DONE** (`ff4f435`: CoreAudio/Wwise stop guard, Mach `semaphore_destroy` `KERN_TERMINATED` wakeup, `pthread_cond_destroy` broadcast/UAF guard; live Mac exit-to-desktop confirmed).
  - Full DLC parity — **DONE**: Base Game, `DLCA` (Clash in the Clouds, `214930`), `DLCB` (Burial at Sea Ep. 1, `214931`), and `DLCC` (Burial at Sea Ep. 2, `214932`) all verified live on Mac.

## Repo Invariants & Mandatory Gates

- **No game data (`CONTRIBUTING.md`)**: Never copy, modify, commit, or redistribute any file from Steam `GameData`, original `BioShock3` binary, or Valve binaries; locate read-only via `scripts/find_gamedata.sh`.
- **No hand-edited shards (`CONTRIBUTING.md`)**: All shard changes come from `recomp/lift_x86.py` or `src/recomp/extra_shards/`.
- **Single-writer & build lock (`CONTRIBUTING.md`, `AGENTS.md`)**: Serialize all `build/` writes with `build/.build.lock`.
- **Env-gated probes**: Default OFF and silent when unset.
- **Mandatory gates**: `python3 tools/audit_thunk_map.py` (`problems: 0`) and `ctest --test-dir build -j4 -E integration_smoke --output-on-failure` (28/28 locally; 15 passed + 1 skipped on game-data-free CI).

## Frontier (All 4 Phase 1 Decision Tickets Cleared)

- **[Steam Mod Ticket 01: Clean-room distribution architecture](steam-mod-ticket-01-clean-room-distribution.md)** (**DONE** 2026-12-29) — **Option A (Clean-Room Local Lifter/Builder)**: ship clean-room source + tooling only (zero `x86_shards/*.c` or prebuilt `x86_trap_runner`), lift & compile locally from the user's Steam `BioShock3` binary within a ≤ 10 min Apple Silicon build budget.
- **[Steam Mod Ticket 02: Steam Play integration, packaging & first-run UX](steam-mod-ticket-02-steam-integration-packaging.md)** (**DONE** 2026-12-29) — **Option A (`%command%` Steam Launch Options)** backed by locally installed `BioShockInfinite.app` with bundled `SDL2`/`FFmpeg` dylibs (`@rpath` + local ad-hoc codesign), `libsteam_api.dylib` from Steam, `BS_STEAM_OVERLAY=0` default (opt-in `=1`), and non-destructive `XEngine.ini` guidance.
- **[Steam Mod Ticket 03: GL polish — exit-to-desktop hang & `DLCA` verification](steam-mod-ticket-03-gl-polish-and-dlca.md)** (**DONE** 2026-12-29) — Exit-to-desktop Wwise/CoreAudio + Mach `semaphore_destroy` deadlock fixed (`ff4f435`) and live Mac verified alongside `DLCA` (Clash in the Clouds) arena playtest.
- **[Steam Mod Ticket 04: 100% lifter & import thunk coverage](steam-mod-ticket-04-100pct-lifter-and-thunks.md)** (**DONE** 2026-12-29) — `100%` static lifting (`0 / 100,264` fallbacks) and `100%` callable import thunk coverage (`1,047 / 1,047`, `0` unwired), CI-enforced by `tools/audit_thunk_map.py`.

## Out of Scope (Deferred to Phase 2)

- Native Metal backend (`BS_BACKEND=metal`), `glslang`/`SPIRV-Cross`, `MTLBinaryArchive`, and MetalFX — tracked in [metal-backend-map.md](metal-backend-map.md) after Phase 1 closes.
- Modifying Steam `GameData` files or committing copyrighted game assets/binaries.
- Writing production release code inside this map (belongs downstream of `/to-spec` → `/to-tickets`).
