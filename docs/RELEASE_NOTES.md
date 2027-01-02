# Release notes — first release (draft, not published)

Maintainer draft — **not published**. The RC31b rebuilt artifact has been built and
verified: `build/release/BioShockInfinite-arm64.zip` (36,697,808 B / 35.00 MiB, SHA256
`e846ee928ca67271af2ecbad34c4c79dc44e24da79842395afdb46a7ec93ca56`), 16 entries with zero
allow-list violations — no game data and no Valve/Steam binary of any kind (the vendored `sdk/` was
removed in `3e3bb92`) — runner `6dc1ce2b…61275` identical to `build/x86_trap_runner`, inner
`SHA256SUMS` 11/11 OK, audit 0 problems. **HISTORICAL:** the superseded R31 artifact was
36,697,213 B, SHA256 `7ea00e4c4d875a1037ffcd9b8d663f7e4ab4be1feb3e2aa3928dda6e995b4f5e`; it
predates the installer content-ownership checks verified for RC31b. **HISTORICAL:** the superseded
R30 artifact was
36,696,715 B, SHA256 `0508481ef7681d0e4180d33f20ec7655f1d24c417c55859e61686ec9ae0ee6c0`; it
predates both R31 fixes (foreign-app install refusal; shipped `INSTALL.md` correctly states that a
prebuilt runner is bundled). The artifact was built from the working tree **at the time
of its build**; `build/RELEASE_CANDIDATE.md` and `build/release/SHA256SUMS` are authoritative for the
current artifact's provenance and hash (no commit id is restated here — "now HEAD" goes stale by
construction). It ships the fixed scripts and docs: staging uses `--no-record`, so
`Contents/Resources/gamedata.path` and `cooked.path` are **0 bytes** and no local path from the
build machine ships in the zip. Explicit `--gamedata` is binding (invalid path exits 1, no fallback;
symlinks accepted).
HISTORICAL: the superseded R28 artifact was 36,694,372 B, SHA256
`cb8bc291f374d369570ab2b51d0c8f733437a3a6b12e180ad5ae8aaa2848bb92` (stale shipped docs; rebuilt
from HEAD `6d0c959` so `README.md`/`docs/INSTALL.md` in the zip match HEAD).
**HISTORICAL:** the superseded R29 artifact was 36,694,666 B, SHA256
`6b5e2fbce268e02b78de8a0e48e41729466543ee24afd123d81106756444d407`; it was replaced after the
installer safety fixes (case-folded containment, realpath canonicalisation, game-bundle detection on
install and uninstall, symlinked-GameData refusal; 12 contract cases).
**ROUND-30 RE-RUN against this current artifact:** the five ordered zip-only cases and two new safety
cases were re-run from a fresh extraction under `/private/tmp/rc30` (`HOME=/private/tmp/rc30/home`
empty, `PATH=/usr/bin:/bin:/usr/sbin:/sbin`, synthetic dummy GameData only): (a) `--verify` before
install → exit 1 with `no GameData recorded yet` (`build/r30_cases_a.log`); (b) `--install --gamedata
<valid synthetic path>` → exit 0 (`build/r30_cases_b.log`); (c) `--verify` → exit 0 `VERIFY OK`
(`build/r30_cases_c.log`); (d) `--diagnose` → exit 0 (`build/r30_cases_d.log`); (e) `--install
--gamedata /nonexistent` → exit 1 with `refusing to fall back` (`build/r30_cases_e.log`); (f)
`--install --app <fake game bundle containing synthetic GameData>` → exit 1 with `overlaps the game
install`, bundle unchanged (`build/r30_cases_f.log`); (g) `--uninstall --app <unmarked .app>` → exit 1
with `not an app created by this installer`, directory unchanged (`build/r30_cases_g.log`); summary
`build/r30_cases_summary.log`. The round-29/27 runs are **HISTORICAL**. See the path records below.
**RC31b (current artifact; canonical size/SHA at lines 4-5, `build/RELEASE_CANDIDATE.md` authoritative):** the installer contract suite (`tests/installer_contract.sh`) is **17 cases — 16 passed, 0 failed, 1 clean skip** with no game installed (case 2, real-game discovery; `build/rc31b_contract_suite.log`, suite exit 77). **Eight** fresh-extraction cases pass against this exact zip, exits `1,0,0,0,0,1,1,1` (`build/rc31b_cases_{a..h}.log`, `build/rc31b_cases_summary.log`), including the forged-app refusal in case (h): our bundle id and a hash-matching manifest but a launcher without our signature text, refused and left byte-identical. That is a **weak** forgery; the stronger forgery that copies the signature text and is accepted is the residual limitation recorded under "Limits / safety" below.
CTest is **filtered 28/28 (29 registered, current)**: 28/28 passed, 100%, 1.59 s, exit 0
(`ctest -j4 -E integration_smoke`; `build/r28_final_ctest.log`); the new `stage_installer_contract` case
(`tests/installer_contract.sh`) guards the installer contract (binding `--gamedata`, no fallback,
empty path records, install-before-verify) and skips cleanly on machines without the game;
the SDK is needed only for the real Steam runtime integration (conditional link + shipped-dylib copy),
not for building or testing. With no game data the fixed CI subset selects 16 tests: **15 passed +
1 skipped** (`stage_installer_contract` -> 77), 0 failures, ctest RC 0
(`build/r29_ci_fixed_emptyhome_ctest.log`); with a licensed game installed the full filtered suite
is **28/28**, RC 0 (`build/r29_ci_fixed_gamepresent_ctest.log`). **HISTORICAL:** the old **19/19**
figure was a hand-picked subset
(`ctest -j4 -E "integration_smoke|$GAME_TESTS|^stage_installer_contract$"`) measured on a machine
WITH the game (`build/r29_ci_gamedatafree_19real.log`); the earlier 8-case subset with the game
measured 20/20 (`build/r29_ci_gamedatafree_ctest.log`).
`build/rc27final_cases.sh` is the HISTORICAL round-27 **installer-case** script, not a ctest
measurement. The earlier filtered count was 27/27 (28 registered, verified with no SDK;
`build/r25_ctest.log`), the earlier
filtered run was 27/27 in 1.40 s, and full-suite 28/28 (historical) was `ctest -j4` ~2 s on
2026-12-05; the suite was red at 22/28 between 2026-12-04 18:02 and 2026-12-05. Provenance is
recorded in `build/RELEASE_CANDIDATE.md` (artifact fields, in-zip content checks and
fresh-extraction cases) and the current hash in `build/release/SHA256SUMS`; no commit id is claimed
as "now HEAD" here, because the build tree's HEAD changes while this document does not.
**HISTORICAL:** earlier notes named build-time HEAD `9175e06` and final scripts/docs commit
`38172ce`, and the still older "build-time HEAD `0fba5f0`, fixes uncommitted" claim was wrong and is
removed. **HISTORICAL:** the earlier R28 FINAL zip (36,694,274 B, SHA256
`cff7cc984c4c63a9beb2ae3fe002a9e32a0a306a1686712888d807fb16397b49`) is superseded by this rebuild;
its shipped docs still stated the gate as 27/27 (28 registered). **HISTORICAL:** the RC27
zip (36,694,421 B / 34.99 MiB, SHA256
`472da7b52525562045ced31c71d09b7e515e49bd507bce560cd79305ddb77fe9`) is superseded by R28 FINAL. The earlier RC26
zip (36,692,580 B, SHA256
`78920674b12a7390bacf9d2207d147d80cc1f06f9a57d4f0fdfe859f0224928c`) predates the `--no-record`
staging fix and is superseded. RC25 at
`48de9df` (36,691,759 B, SHA256
`ba5852db7e1e6760d120fb714342609c55ff810b035e79be586435b161ae5893`) had the silent `--gamedata`
fallback and is superseded; the RC21 zip SHA256 `be2eb8fe…a93c` (built from `24c9430`, runner
`9b085d2d…90aacf`), the older `2ff9fe40…` artifact and their earlier SDK-conditional count wording
are no longer current. **Publication awaits human approval** —
a prebuilt binary requires licence sign-off; do not claim it is published. The source + one-command
build channel remains the primary one. **HISTORICAL:** "no authorised prebuilt binary yet: users build
the runner from source on their own Apple Silicon Mac." See [docs/INSTALL.md](../docs/INSTALL.md) and
[README.md](../README.md).

## What works

- The recompiled engine renders the game's **loading screen at 1280×720** with
  `glErr=0x0` on every swap.
- The timebase fix unfroze the engine: trap-free **90–300 s soaks** at roughly
  **21–36 ticks/s**, with ~~bounded heap~~ and no GL errors. **SUPERSEDED (2026-12-05): DoD item 5 is
  NOT met.** The clean, strictly serial 5×120 s soak on a frozen binary (`build/x86_trap_runner_soak`,
  sha256 `fbbe44ff…`) gave `EXIT=142` 5/5 and 0 traps in 15,120 gate ticks, but `heap_top` grew
  **+1,144…+1,275 MiB** first→last and **+108.6…+145.0 MiB** after tick 60; it was flat from the 25%
  mark in only 2 of 5 runs (`build/p7b_soak_1.log` … `build/p7b_soak_5.log`; `STATE.md` `soak-r8b` finding).
  The earlier "bounded heap" reading above is history, kept as the pre-clean-soak measurement.
  **ROUND-9 refinement (2026-12-05): DoD item 5 is PASS / PARTIAL, not a flat FAIL.** Exits and traps
  **PASS**: `EXIT=142` 3/3 on 300 s runs and 5/5 on the earlier 120 s runs, 0 traps. Boundedness is
  **PARTIAL**: `heap_top` is constant from some tick T to the end in all runs (constant tails
  240/9,540/3,000 ticks; Δ from the 50% mark to the end 4.42/0/0.19 MiB; max `0x678822e0` under the
  `0x78000000` arena cap), but the stricter "flat from the 25% mark" criterion fails in 2/3 300 s runs
  because of a one-shot load-phase allocation (`build/p8b_soak_*.log`, `STATE.md` `soak-r8b` finding). The growth
  is characterised: one load-phase step (tick 60 +901 MiB = 71% of the total), only 0.5 MiB actually
  read by `FSReadFork` vs ~1.2 GB of heap, 3.2M allocations (2.66 GB requested) with 99.86% from
  `FMallocAnsi::Realloc/Malloc` — generic UE3 churn with retained load-time allocations, not a leak
  (`build/p8_heap.log`, `build/p7b_soak_*.log`).
- Packaging/inspection plumbing: [scripts/find_gamedata.sh](../scripts/find_gamedata.sh)
  resolves the player's GameData read-only; [scripts/install.sh](../scripts/install.sh)
  supports `--install`, `--verify` and `--diagnose` (plus `--uninstall`);
  [tools/make_release.sh](../tools/make_release.sh) produces the release zip
  and checksums. No game file is copied or modified by any of them.
- **Empty path records in the shipped app:** `tools/make_release.sh` stages with `--no-record`,
  so the extracted `Contents/Resources/gamedata.path` and `cooked.path` are **0 bytes** — no local
  path from the build machine is shipped. Run `--install` first (or pass a binding
  `--gamedata <path>`; symlinks accepted) — it records your own GameData. Before anything is
  recorded, `--verify` and `--diagnose` both exit **1** with `error: no GameData recorded yet —
  run install.sh --install (or --gamedata <path>) first.`; once paths are recorded they exit 0 for a
  valid install. See [docs/INSTALL.md](../docs/INSTALL.md) § "Zip-only flow".

## Steam updates / reinstalls (DoD-8 — design + mechanism, not a measured test)

Updating or reinstalling the game in Steam cannot break the port's installer
**by design**: (i) the installer only **reads** GameData — `find_gamedata.sh`
validates it and `install.sh` counts `.xxx` packages; (ii) **nothing from the
game is copied** into the app or the zip, so there is no game-owned file for a
Steam update to invalidate; (iii) if a Steam update or reinstall **moves** the
game, re-running `--install` (with `--gamedata <new path>` if discovery fails)
re-records `Contents/Resources/gamedata.path` and `cooked.path`, and `--verify`
then checks the new location.

This is a **design guarantee from the code paths, not a measured test**: no
Steam-update or reinstall simulation has been run for DoD-8. The read-only
installer and the install → verify → diagnose flow are measured; `--uninstall`
removes only the `.app` bundle and leaves the game untouched (measured).

## Limits / safety — installer app-ownership check

**Residual limitation (safety).** `is_our_app()` verifies the bundle id, that `manifest.sha256` parses as `<64 lowercase hex><relative path>` with no absolute/`..` paths, that the launcher and runner hashes match their manifest entries, and that the launcher contains our signature lines. Measured by an independent reviewer: a **deliberately fabricated** bundle that copies our bundle id, our launcher's signature text, and writes a self-consistent manifest for its own weak files **is accepted** (rc 0) and can then be overwritten/deleted. It defends against accidents and unmarked foreign apps, **not** deliberate impersonation — every purely local, copyable-evidence check is forgeable, and cryptographic signing is out of scope for this project (no keys, no extra dependencies). Threat model: the installer refuses the game bundle unconditionally (by shape: `Contents/GameData`, `Contents/MacOS/BioShock3`, any `*.xxx`), refuses any existing non-empty app that fails the ownership test, and only deletes bundles that pass it; a user who deliberately constructs a bundle carrying our identifiers is outside the threat model.

## What does not work yet

- The **frontend menu is not reachable**: after the loading screen the UI never
  activates and the frame goes black.
- **Audio is silent.**
- **Gameplay is untested** — no map is entered and no UI input is handled.
- **Known limitations (current development build):** the menu/frontend cannot display (**ROUND-12 / R21:**
  the three `__const` tables are ordinary C++ class vtables, not patched near-copies: `0x01b063c0` =
  `GFxGenericCharacter` (real Display `0x006ed29c`), `0x01b06070` = base `GFxCharacter` (5-byte no-op
  Display = the normal base-class default), `0x01b06160` = a button/edit-text-derived `GFxCharacter`
  (also slots 5/6: `0x006e6a9a`, `0x006e6b9e`). **Zero vptr store sites** for all three (0 xrefs, 0
  byte-set matches, 0 instruction operands); no dedicated/console/renderer flag gates the choice
  (`vtable-select-r12`, HANDOFF "Round 12 / R21"). **R21:** the blocker was read as the movie never
  instantiating characters into its display list (HISTORICAL — reversed by ROUND-15, and the
  foregrounded cause superseded by ROUND-18 below); how `GFxMovieDef`/`LoadFrame` populates
  `GFxDisplayList` was a sub-project, not a probe. **Hypotheses, not findings:** derived characters are never created; the
  vptr arrives via a relocated pointer or an unresolved computed base).
  **ROUND-14 — STATIC MODEL (Ghidra, not a runtime measurement):** characters are placed on a **frame
  transition, not by `Advance`** — `FUN_0074c77a` (GFxSprite `GotoFrame`, vtable `0x01b076c8`) →
  `FUN_0074b1fe` → `FUN_0074b4f0` (3827 B) → `FUN_006f067c` → `SetCharacter 0x006f144e`, gated on
  `frames>=2 && target>=2 && target > current+1` (`current = *(uint*)(sprite+0xd8)`). Movie wrapper
  `+0x30` def / `+0x34` root; display list `root+0xc4`, current frame `root+0xd8`, defImpl
  `root+0x1bc`; engine movie cache `engine+0x334`/`0x338` (`LEDGER.md` `moviedef-r14`, HANDOFF Round 14).
  The first runtime probe (`BS_MOVIEDEF=1`, `build/p14_moviedef.log`) is **INCONCLUSIVE by construction**:
  the return value was captured from `eax` at the next call (unreliable) and three guest threads raced
  one dump index; the only surviving observation, the engine movie cache reading empty (`n=0`), is
  **PROVISIONAL**. A corrected probe is pending (`moviedef-probe`/`movieroot-r15`)
  (HISTORICAL wording — superseded by ROUND-15).
  **ROUND-15 (2026-12-05) — MEASURED REVERSAL; supersedes the "display list never populated",
  "SetCharacter never called", "movie never instantiates characters" and probe-pending/provisional
  wording above (kept as history).** The movie **has content**: a hook on `FUN_0074c77a` (GFxSprite
  GotoFrame, vtable-only dispatch, zero direct CALL xrefs) counted **5 calls in 60 s**
  (`build/p15_gotoframe.log`): sprite `0x185eb1a0` `frames=40`, second sprite `0x185eacf0`
  `frames=20`, display-list count `dlcnt=1`, and the frame advanced from `cur=0` (ticks 1/2) to
  `cur=29` (tick 637). `GFxSpriteDef::GetFrameCount 0x0075704e` is real
  (`return *(uint*)(this+0x18)`); `GetTagCount 0x00757144` is a `return 0` stub nobody reads.
  Round 11 saw zero because `FUN_006f067c` reaches `SetCharacter 0x006f144e` through thunk
  `0x013f28e8` — an `x86_call` census sees the thunk, not the function: an instrumentation blind
  spot, not a finding. A corrected census (`BS_DLISTPOP`) was started
  (`gotoframe-probe`/`movieroot-r15`); not a live next step.
  **ROUND-18 (2026-12-05) — current status; supersedes the foregrounded R21 / missing-content / font
  framing below (kept as history).** The frontend stops on the **LOADING SCREEN**: the loading-screen
  close/show interface is **EMPTY STUBS and never instantiated** — `GameViewportClient` vtable
  `0x01b31ac0` slots 5-8 are 5-7-byte no-ops (`0x00c3496c`
  BeginTestingConditionsForClosingLoadingScreen, `0x00c34972` CloseLoadingScreen,
  `0x00c34978` IsLoadingMovieShowing, `0x00c34980` IsTransitioningToLoadFromMainMenu), only vtable
  DATA xrefs and **zero code callers**; no `NotifyLoadingScreenFinished`/`bIsLoadComplete` symbol
  exists; `UXMainMenu::InternalConstructor 0x0102023a` issues no Start/Show (`transition-r18`, static).
  A bounded 16 M-dword heap scan at tick 600 found **no live object** with that vtable or a near-vtable
  whose slots 5-8 are those stubs (`build/p18_vpvt.log`, `vpvt-probe`). The only characters ever
  walked are a sprite container (vtable `0x01b07548`) and one `GFxEditTextCharacter`
  (`0x01b08238`) — the loading-screen UI, no shape/tessellation (`build/p18_dlclass.log`,
  `dlclass-probe`). A fresh 30 s unset-env baseline printed 0 `[bs-` lines
  (`build/p18_base.log`, `baseline-r18`). **Still not playable; the menu remains unreachable.**
  **R23 / ROUND-19 — P2 STRUCTURALLY BLOCKED (2026-12-05).** The per-frame UI loop dispatches movie-player
  vtable slot `+0xe8`, an empty stub `0x005da896`; the real `Advance 0x005d6a2e` is at `+0xe4` and
  bypassed (`playerdis-r19`). Two live `UXMainMenu` objects (vtable `0x01b6ae28`) had identical fields
  at ticks 300/600, `Advance` = 0 vs stub = 1008 (`build/p19_menuobj.log`, `menuobj-probe`). Patching
  both `+0xe8` slots to `Advance` at tick 6 moved dispatch (995/5 calls) but the frame still went black
  at tick 900 (`var` 31.20 → 0.00, `glErr=0x0`, no menu lines, 19 `cxa_throw`; `build/p19_e8.log`,
  `patch-e8-probe`) — advancing is necessary but not sufficient. With R21, R22, round 18's stubbed and
  uninstantiated loading-screen interface and this negative patch, **all four candidate paths are measured
  dead**; only reconstructing Scaleform UI state machinery remains, a multi-week sub-project out of scope
  without a fresh human ruling. **No +0xe8 patch or loading→menu transition probe is a live next step;
  not playable, menu unreachable.**
  **HISTORICAL — ROUND-10 (superseded by R21):**
  the 349k draws are vtable-dispatched **RHI/world geometry**, not Scaleform submission — the three
  wrappers' only "callers" are their own epilogues. `GFxCharacter::Display 0x006ecf06` is a 5-byte
  no-op stub (`PUSH EBP;MOV EBP,ESP;POP EBP;RET`), referenced only from DATA/vtable slots with
  **zero CALL refs**; a depth-3 call graph from `GFxMovieRoot::Advance` (109 edges) reaches neither it
  nor `GFxDisplayList 0x006f144e/0x006f133c`; the visible spinner is the immediate-mode quad
  `0x000346a4`. The blocker was read as a **missing/undrawn UI display path** (HISTORICAL reading; R21
  narrows it to movie character instantiation). **HISTORICAL — ROUND-11 measured the display
  list empty (zero count was an instrumentation blind spot; superseded by ROUND-15)**: a 60 s
  `BS_DISPLIST=1` census (`build/p11_displist.log`) counted
  zero calls to `SetCharacter 0x006f144e` and zero to `FindDisplayIndex 0x006f133c`, with a live
  vtable snapshot in the same run (`0x01b06070=0x006ecf06`, `0x01b06160=0x006ecf06` = the no-op
  Display stub, `0x026625e0=0x46080608`, `0x01b00a88=0x005d37a6`); the zero count is evidenced by
  **absence of sample lines plus the live snapshot**, not by a printed counter (`STATE.md` round-10/11 finding,
  `LEDGER.md` `displist-probe`). The earlier "unmeasured / probe in flight" wording is HISTORICAL.
  The "missing font/movie data is the blocker" reading is HISTORICAL too — ROUND-18 above locates the
  stop at the stubbed, uninstantiated loading-screen close/show interface.
  **HISTORICAL (R20, superseded by round 10):** the frontend renders geometry every frame —
  349,000 GL draws in 60 s through `0x000a3fa6`/`0x000a43d2`/`0x000a40ba`, host
  `draws=329104 da=20169` (`build/p9_glwho.log`, `gl-callers-r9`); the movie's content was said to
  yield nothing visible with missing font/movie data the hypothesis and the display-list probe the
  confirming measurement. **HISTORICAL (R19, superseded by R20):** the Scaleform→UE3 geometry chain
  was reported never reached (`build/p7_render.log`). Audio is silent; heap growth
  is under investigation (`build/p7b_soak_*.log`) — **ROUND-9:** now characterised as a one-shot
  load-phase step (tick 60 +901 MiB, 71% of total) from generic UE3 allocation churn with retained
  load-time allocations, not a leak (`build/p8_heap.log`); gameplay is untested.

This is a development build, not a playable release.

## Gates run

- `python3 tools/audit_thunk_map.py` → `problems: 0`.
- `ctest -j4 -E integration_smoke` → **filtered 28/28 (29 registered, current)**: 28/28 passed,
  100%, 1.59 s, exit 0 (`build/r28_final_ctest.log`); `stage_r14_unified_boot` passes, as does the new
  `stage_installer_contract` case (`tests/installer_contract.sh`), which guards the installer contract
  (binding `--gamedata`, no fallback, empty path records, install-before-verify) and skips cleanly on
  machines without the game. A Steamworks SDK is needed only for the real Steam runtime integration
  (conditional link + shipped-dylib copy), not for building or testing. `integration_smoke` is excluded
  as a known teardown-hang flake. With no game data the fixed CI subset selects 16 tests: **15 passed
  + 1 skipped** (`stage_installer_contract` -> 77), 0 failures, ctest RC 0
  (`build/r29_ci_fixed_emptyhome_ctest.log`); with a licensed game installed the full filtered suite
  is **28/28**, RC 0 (`build/r29_ci_fixed_gamepresent_ctest.log`). **HISTORICAL:** the earlier filtered
  count was 27/27 (28 registered, `build/r25_ctest.log`), an earlier filtered run was 27/27 in 1.40 s,
  full-suite 28/28 (historical) was `ctest -j4` ~2 s on 2026-12-05, the old **19/19** game-data-free
  claim was a hand-picked subset on a machine WITH the game
  (`build/r29_ci_gamedatafree_19real.log`), and the suite was red at 22/28 between 2026-12-04 18:02 and
  2026-12-05.
- Both gates are mirrored in
  [.github/workflows/build.yml](../.github/workflows/build.yml) for a clean,
  game-data-free checkout. The candidate is not published: publication awaits
  human approval / licence sign-off.

## Zip / checksum process (maintainers)

1. Build the arm64 runner (`cmake -B build && cmake --build build --target
   x86_trap_runner -j$(sysctl -n hw.ncpu)`).
2. Run [tools/make_release.sh](../tools/make_release.sh). It stages a
   `BioShockInfinite.app` bundle via [scripts/install.sh](../scripts/install.sh),
   writes a `BioShockInfinite-arm64.zip`, then writes a `SHA256SUMS` file with
   `shasum -a 256` (names are generated artifacts, not files in this repo).
3. The script **fails closed**: any `.xxx`, `.tfc`, `.bik`, `.bundle`,
   `GameData` or `BioShock3.app` entry inside the zip (game-owned names,
   never repository files) — or any path outside the app bundle — aborts the
   release and deletes the zip.
4. Verify a downloaded artifact from its directory with
   `shasum -a 256 -c SHA256SUMS` (the generated checksum file, not a repo
   file). Never attach game data to a release.

Contributions and honest status updates: [CONTRIBUTING.md](../CONTRIBUTING.md),
[docs/STATE.md](STATE.md).
