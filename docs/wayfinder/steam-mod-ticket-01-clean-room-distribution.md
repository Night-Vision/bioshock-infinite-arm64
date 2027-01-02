# Steam Mod Ticket 01: Clean-Room Distribution Architecture

- **Map**: [steam-mod-release-map.md](steam-mod-release-map.md)
- **Label**: `wayfinder:grilling`
- **Mode**: HITL
- **Status**: **DONE (2026-12-29)** — Decision locked: **Option A (Clean-Room Local Lifter/Builder)**
- **Blocked by**: None

## Decision (2026-12-29)

**Chosen Model: Option A — Clean-Room Local Lifter/Builder (Public Mod).**

1. **Distribution Architecture**:
   - Ship **only clean-room source + tooling** (`recomp/lift_x86.py`, `tools/auto_relift.py`, runtime `src/recomp/` minus `x86_shards/`, `src/platform/`, `src/rhi/`, `src/runner/`, `scripts/find_gamedata.sh`, `scripts/install.sh`, and a one-command local builder).
   - Zero copyrighted translated `src/recomp/x86_shards/*.c` files and zero prebuilt `x86_trap_runner` binaries are distributed in public releases or public git mirrors.
   - On first run, the local builder locates the user's legitimate Steam `BioShock3` Mach-O binary read-only via `scripts/find_gamedata.sh`, verifies its expected binary hash, runs the lifter locally on the user's Mac to generate `src/recomp/x86_shards/*.c` (`100%` lifted / `0` fallbacks), compiles `x86_trap_runner` across all CPU cores, and hands off to `scripts/install.sh` to assemble `BioShockInfinite.app`.
2. **Public Repo & Release Hygiene Rule**:
   - `src/recomp/x86_shards/` is treated as a **locally generated build artifact** for public distribution: excluded from public release tarballs/zips (and excluded from any public clean-room branch/repo export).
   - `tools/make_release.sh` must be updated for clean-room releases to fail closed if any game asset (`.xxx`, `.tfc`, `.bik`, `GameData`), translated shard (`x86_shards/*.c`), or prebuilt `x86_trap_runner` Mach-O binary is present in the release archive.
3. **Target First-Time User Build-Time Budget**:
   - **≤ 10 minutes end-to-end** on Apple Silicon (M1–M4, 8–16 cores) from one-command invocation to a launchable `BioShockInfinite.app` (local lift + parallel `-O2` compile across `sysctl -n hw.ncpu`, skipping slow ThinLTO on user builds by default, with preflight checks for Xcode CLT, Python 3/`capstone` venv, `cmake`, `sdl2`, and `ffmpeg`).

## Question to Decide (Resolved)

Because `src/recomp/x86_shards/*.c` (and any precompiled `x86_trap_runner` binary linked from them) are static translations of 2K/Irrational/Aspyr's copyrighted 32-bit x86 `BioShock3` Mach-O executable, we **cannot** legally redistribute prebuilt binaries or generated shards in a public Steam mod release.

- **Option A — Clean-Room Local Lifter/Builder (Public Mod)** — **SELECTED**.
- **Option B — Official 2K / Aspyr Pitch Path** — Not selected for Phase 1.
- **Option C — Hybrid** — Not selected for Phase 1.

## Why This Blocks the Route

Distribution legality dictates everything downstream: whether end users need Xcode CLT / local lifting speed optimization (`1,612` shards compile time), how GitHub releases are packaged, and what `README.md` / `docs/INSTALL.md` promise.

## Resolution Criteria

- [x] Chosen distribution model: **Option A (Clean-Room Local Lifter/Builder)**.
- [x] Public repo/release hygiene rule for `src/recomp/x86_shards/*.c` and prebuilt `x86_trap_runner`: excluded from public release artifacts and generated locally from the user's own Steam `BioShock3` binary.
- [x] Target first-time user build-time budget: **≤ 10 minutes end-to-end** on Apple Silicon (`-O2` parallel build, no ThinLTO default, automated preflight).
