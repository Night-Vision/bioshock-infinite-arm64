# Steam Mod Ticket 02: Steam Play Integration, Packaging & First-Run UX

- **Map**: [steam-mod-release-map.md](steam-mod-release-map.md)
- **Label**: `wayfinder:grilling`
- **Mode**: HITL
- **Status**: **DONE (2026-12-29)** — Decision locked: **Option A (Steam Launch Options `%command%` primary) + bundled dylibs + ad-hoc sign + `BS_STEAM_OVERLAY=0` default**
- **Blocked by**: None (Ticket 01 DONE)

## Decision (2026-12-29)

1. **Primary Steam Launch Entry Point — Option A (`%command%` Launch Options)**:
   - Clicking **Play** in Steam is the primary UX: `scripts/install.sh` installs `BioShockInfinite.app` locally and prints the exact copy-paste **Steam → Properties → Launch Options** line (`"<app>/Contents/MacOS/BioShockInfinite" # %command%`) so Steam launches the ARM64 runner with live achievements and playtime without modifying any Steam `GameData` files.
   - `BioShockInfinite.app` remains a valid macOS bundle (so launching it directly with Steam open in the background still works as a fallback if Steam's 32-bit warning ever interferes).
2. **Runtime Dependency Bundling & Signing**:
   - Bundle `SDL2` and `FFmpeg` dylibs inside `BioShockInfinite.app/Contents/Frameworks/`, rewrite install names to `@executable_path/../Frameworks/` via `install_name_tool`, and apply local ad-hoc signing (`codesign --force --deep --sign -`) — no Developer ID / notarization required since the user compiles locally under Ticket 01 Option A.
   - Load `libsteam_api.dylib` from the user's Steam install / Steamworks path at runtime without redistributing Valve binaries.
3. **Clean First-Run Defaults**:
   - **Steam Overlay (`BS_STEAM_OVERLAY=0` default)**: Default OFF inside the `.app` launcher wrapper so users get the full `58–60 FPS` OpenGL performance while keeping Steam achievements, playtime, and desktop unlock chime; users can opt in with `BS_STEAM_OVERLAY=1` in Launch Options when they specifically want Shift+Tab.
   - **Gamma / visual defaults (`XEngine.ini`)**: Never silently overwrite existing user preferences; on first run (or via `scripts/install.sh --check`), detect and report washed-out defaults (`DisplayGamma=2.700000` → recommend `2.200000`, `UseLowPrecisionColorBuffer=False`) with an optional non-destructive helper flag.

## Question to Decide (Resolved)

BioShock Infinite has no Steam Workshop support, and Steam displays *"Your current macOS version is unable to run 32-bit games"* on macOS 12+.

- **Steam launch entry point**: **Option A — Steam Launch Options (`%command%` replacement)** — **SELECTED**.
- **Dylib bundling & signing**: Bundle `SDL2` + `FFmpeg` in `Contents/Frameworks/` + `@rpath` rewrite + local ad-hoc codesign; load `libsteam_api.dylib` from Steam.
- **First-run defaults**: `BS_STEAM_OVERLAY=0` default (opt-in `=1`) + non-destructive `XEngine.ini` guidance.

## Why This Blocks the Route

Without a smooth Steam launch path, self-contained dylib bundling, and sensible defaults, only developers with Homebrew and terminal comfort can run the port.

## Resolution Criteria

- [x] Primary Steam launch mechanism: **Option A (`%command%` Launch Options)** backed by locally installed `BioShockInfinite.app`.
- [x] Dylib bundling + codesign policy: Bundle `SDL2` + `FFmpeg` in `Contents/Frameworks/` with `@rpath` rewrite and local ad-hoc signing; load `libsteam_api.dylib` from Steam.
- [x] Default `BS_STEAM_OVERLAY=0` (opt-in `=1`) and non-destructive first-run `XEngine.ini` guidance.
