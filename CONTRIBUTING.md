# Contributing

Thanks for helping with the port. Keep changes small, measured and reproducible.

## Build steps

From the repository root:

```bash
cmake -B build
cmake --build build --target x86_trap_runner -j$(sysctl -n hw.ncpu)
cmake --build build -j$(sysctl -n hw.ncpu)   # also builds the CTest executables
```

Requirements (Apple Silicon macOS 12+, CMake ≥ 3.24, SDL2, FFmpeg, pkg-config)
and the installer flow are in [docs/INSTALL.md](docs/INSTALL.md); the build
target and test registrations are in [CMakeLists.txt](CMakeLists.txt).

## Gates — both must pass before a change lands

```bash
python3 tools/audit_thunk_map.py
# must end with: audited hand-written registrations; problems: 0

(cd build && ctest -j4 -E integration_smoke --output-on-failure)
# must report 28/28 with 29 registered (integration_smoke excluded; no SDK needed; evidence build/r28_final_ctest.log)
# includes stage_installer_contract (tests/installer_contract.sh), which skips cleanly (exit 77) without game data
# SDK is only for real Steam runtime integration (conditional link + dylib copy)
# game-data-free CI excludes 12 game-data-dependent cases: 16 selected, 15 passed,
# 1 skipped (stage_installer_contract -> 77), 0 failed, RC 0 (build/r29_ci_fixed_emptyhome_ctest.log)
```

The `integration_smoke` teardown hang is a **known flake** (the prebuilt
hybrid binary prints `Clean exit` then blocks in teardown), so it is excluded
from this gate. Do not treat its timeout as a regression and do not silently
drop other tests to get a green number. CI runs `ctest -E integration_smoke`
and, on its game-data-free runner, excludes 12 game-data-dependent cases
in [.github/workflows/build.yml](.github/workflows/build.yml): **15 passed + 1 skipped**
(`stage_installer_contract` -> 77), 0 failures, ctest RC 0
(`build/r29_ci_fixed_emptyhome_ctest.log`); with a licensed game installed the full filtered suite
is **28/28**, RC 0 (`build/r29_ci_fixed_gamepresent_ctest.log`). HISTORICAL: the old **19/19**
claim was a hand-picked subset on a machine WITH the game
(`build/r29_ci_gamedatafree_19real.log`). Locally the gate is
**28/28 (29 registered, integration_smoke excluded; evidence build/r28_final_ctest.log)**
and includes the new `stage_installer_contract` case in
[tests/installer_contract.sh](tests/installer_contract.sh). The SDK is needed only for
real Steam runtime integration (conditional link + shipped-dylib copy),
not for building or testing.

## Rules

- **No game data.** Never copy, modify, commit or redistribute any file from
  the user's Steam install. Locate it read-only with
  `scripts/find_gamedata.sh`; for data experiments use the
  `BS_ASSET_OVERRIDE=<dir>` override instead of touching `GameData`.
- **Never hand-edit `src/recomp/x86_shards/`.** It is generated C. Put
  durable patches in `src/recomp/extra_shards/` or change the lifter
  (`recomp/lift_x86.py`) and regenerate.
- **One writer, build lock.** There is exactly one checkout and one `build/`
  tree. Serialise every command that writes `build/` (cmake, builds, links,
  relifts, CTest) by holding an exclusive Python `fcntl.flock` on
  `build/.build.lock`. macOS ships no `flock`(1) binary, so use
  `python3` with `fcntl.flock(lock, fcntl.LOCK_EX)` rather than a shell
  lock. Do not run two builds, Ghidra sessions or shard edits in parallel.
- Check [docs/STATE.md](docs/STATE.md) and [LEDGER.md](LEDGER.md) for the
  current verified facts and decisions before re-litigating a known result;
  [HANDOFF.md](HANDOFF.md) is the round-by-round history and has a single
  writer.
- State honestly what is unverified: the menu is not reachable, audio is
  silent, and gameplay is untested. See
  [docs/RELEASE_NOTES.md](docs/RELEASE_NOTES.md).
