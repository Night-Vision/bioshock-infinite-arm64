# Installing the ARM64 Steam Mod (macOS BioShock Infinite)

This is a **clean-room, source-first** Apple Silicon port. Releases ship **only**
clean-room source code, the static x86-to-C lifter (`recomp/lift_x86.py`,
`recomp/lift_cleanroom.py`), the ARM64 runtime/platform shims, and installer
tooling — **zero** BioShock Infinite game assets, **zero** pre-translated
`x86_shards/*.c` files, **zero** prebuilt `x86_trap_runner` binaries, and
**zero** Valve/Steam binaries.

On your Mac, `scripts/build_from_steam.sh` reads your legitimate Steam
`BioShock3` executable read-only, lifts and compiles the native ARM64 runner
locally, and installs a self-contained `BioShockInfinite.app` bundle (with
bundled `SDL2`/`FFmpeg` frameworks and local ad-hoc signing). Your Steam install
is **never copied or modified**.

## Requirements

- A legitimate Steam macOS copy of BioShock Infinite installed normally.
- Apple Silicon Mac (`arm64`), macOS 12 or later.
- Xcode Command Line Tools (`xcode-select --install`) and Homebrew dependencies:

```bash
brew install cmake pkg-config sdl2 ffmpeg simde
```

## 1. One-Command Clean-Room Build & Install

From the repository root (or extracted clean-room release archive):

```bash
./scripts/build_from_steam.sh
```

What this does:
1. Verifies Xcode CLT, `cmake`, `pkg-config`, `sdl2`, `ffmpeg`, and locates your
   Steam `BioShock3` binary and `GameData` read-only via `scripts/find_gamedata.sh`.
2. Creates a local `build/.lift_venv` with `capstone` (if not already installed)
   and lifts `BioShock3` in parallel across all CPU cores via
   `recomp/lift_cleanroom.py` (skipped automatically on rebuilds when the SHA-256
   stamp matches).
3. Configures and compiles `build/x86_trap_runner` with `-DBS_ENABLE_LTO=OFF` by
   default for a fast local build (pass `--lto` to enable ThinLTO).
4. Runs `scripts/install.sh` to assemble `~/Applications/BioShockInfinite.app`,
   bundling Homebrew `SDL2`/`FFmpeg` dylibs into `Contents/Frameworks/` with
   `@executable_path/../Frameworks/` rpath rewrites and local ad-hoc `codesign`.

Useful flags:
- `--app /path/to/BioShockInfinite.app` — custom destination bundle path.
- `--gamedata "/path/to/BioShock3.app/Contents/GameData"` — explicit GameData override.
- `--steam-dylib /path/to/libsteam_api.dylib` — stage your own arm64 `libsteam_api.dylib` beside a Steam-linked runner.
- `--lto` — enable ThinLTO (slower first build, slightly smaller binary).
- `--force-lift` — force re-lifting from `BioShock3`.
- `--skip-install` — build `build/x86_trap_runner` only.

## 2. Launch from Steam (`%command%` Launch Options)

At the end of installation, `scripts/install.sh` prints the exact Steam Launch
Options line for your `.app` bundle. To launch natively from Steam's green
**Play** button (with playtime tracking, Steam Cloud saves, and achievements):

1. Open Steam → right-click **BioShock Infinite** → **Properties…** → **General**.
2. Paste the printed line into **Launch Options**:

```text
"/Users/<you>/Applications/BioShockInfinite.app/Contents/MacOS/BioShockInfinite" # %command%
```

3. Click **Play** in Steam (or launch `~/Applications/BioShockInfinite.app` directly).

**Steam Overlay:** The `.app` launcher defaults to `BS_STEAM_OVERLAY=0` (stripping
`gameoverlayrenderer.dylib` if Steam injects it) for maximum stability. To opt in
to Steam's Shift+Tab overlay, prepend `BS_STEAM_OVERLAY=1`:

```text
BS_STEAM_OVERLAY=1 "/Users/<you>/Applications/BioShockInfinite.app/Contents/MacOS/BioShockInfinite" # %command%
```

**Default Apple Silicon OpenGL performance preset (`XEngine.ini`):** During
installation, `scripts/install.sh` automatically applies a verified OpenGL
performance preset to
`~/Documents/Aspyr/BioShock Infinite/XGame/Config/XEngine.ini` (creating a
one-time `XEngine.ini.bak` backup first, while preserving native resolution and
Ultra `TextureDetailLevel=4`). This cuts `>16.67 ms` GPU spikes nearly 3× and
reduces `<35 FPS` dips. Pass `--no-tune-config` to opt out, or run:

```bash
python3 scripts/apply_perf_config.py --apply    # apply preset (creates .bak)
python3 scripts/apply_perf_config.py --restore  # restore original XEngine.ini.bak
```

The installer also checks for Aspyr's washed-out display defaults (`DisplayGamma`
and `UseLowPrecisionColorBuffer`) and alerts you if present:

```ini
DisplayGamma=2.200000
UseLowPrecisionColorBuffer=False
```

## 3. Manual Install / Verify / Diagnose / Uninstall

If you built `build/x86_trap_runner` manually (`cmake -B build && cmake --build build --target x86_trap_runner -j"$(sysctl -n hw.ncpu)"`), you can invoke the installer directly:

```bash
scripts/install.sh --install \
  --app "$HOME/Applications/BioShockInfinite.app" \
  --runner "$PWD/build/x86_trap_runner"
```

Verify checksums, GameData presence, and arm64 architecture:

```bash
scripts/install.sh --app "$HOME/Applications/BioShockInfinite.app" --verify
scripts/install.sh --app "$HOME/Applications/BioShockInfinite.app" --diagnose
```

Uninstall (deletes only the `.app` bundle; never touches your Steam install):

```bash
scripts/install.sh --app "$HOME/Applications/BioShockInfinite.app" --uninstall
```

## 4. Clean-Room Release Packaging (Maintainers)

Maintainers can produce the clean-room source/tooling release archive:

```bash
tools/make_release.sh
```

This creates `build/release/BioShockInfinite-arm64-cleanroom.tar.gz` and
`build/release/SHA256SUMS`, and **fails closed** if any `.xxx`, `.tfc`, `.bik`,
`.bundle`, `.dylib`, `GameData`, `BioShock3.app`, `x86_trap_runner`,
`steam_appid.txt`, or lifted `src/recomp/*shards*/*.c` file is present.

## Legal & Steam Safety

- **No game data or translated game code is redistributed.** You must own a
  legitimate Steam copy of BioShock Infinite; your Mac lifts and compiles the
  runner locally from your own `BioShock3` binary.
- **Read-only Steam integration.** Steam updates or "Verify integrity of game
  files" cannot break the port because nothing inside `BioShock3.app` is ever
  modified.
- **Not affiliated with** 2K Games, Irrational Games, Aspyr, or Valve/Steam.
  Trademarks belong to their respective owners.
