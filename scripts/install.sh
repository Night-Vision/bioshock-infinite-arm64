#!/bin/bash
# Assemble a launcher app around a locally built arm64 runner.
# HARD CONTRACT: the game install is READ-ONLY. No game file is copied or written.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

APP_DIR="${BS_APP_DIR:-$PWD/BioShockInfinite.app}"
RUNNER_SOURCE=""
STEAM_DYLIB=""
GAMEDATA_OVERRIDE="${BS_GAMEDATA:-}"
ACTION="install"
DO_BUILD=0
NO_RECORD=0
BUNDLE_LIBS=1
TUNE_CONFIG=1

usage() {
  cat <<'USAGE' >&2
Usage: scripts/install.sh [--install|--verify|--diagnose|--uninstall] [options]
  --app DIR        app bundle to create/inspect/remove (default: ./BioShockInfinite.app)
  --runner PATH    locally built arm64 runner (default: build/x86_trap_runner)
  --gamedata PATH  explicit GameData override (also BS_GAMEDATA); install/verify/diagnose treat it
                   as binding: invalid path aborts, no fallback to recorded or Steam path
  --steam-dylib PATH  user-supplied libsteam_api.dylib to stage beside a Steam-linked runner
                   (never shipped by default; writes steam_appid.txt 8870)
  --install        assemble the app (default action)
  --no-record       stage with empty path records (used by make_release.sh; --install later records them)
  --no-bundle-libs do not copy Homebrew SDL2/FFmpeg dylibs into Contents/Frameworks
  --no-tune-config do not apply the Apple Silicon OpenGL perf preset to XEngine.ini
  --verify         recheck manifest checksums, GameData presence and runner arch
  --diagnose       print environment, paths, checksum and next step
  --uninstall      delete the app directory only; never touches the game
  --build          if the runner is missing and a toolchain exists, build it first
  (a zip-only copy has no source: pass --runner with a locally built runner)
USAGE
}

while (( $# )); do
  case "$1" in
    --app|--runner|--gamedata|--steam-dylib)
      opt_name="$1"
      if (( $# < 2 )) || [[ -z "$2" ]]; then
        echo "error: $opt_name requires a path" >&2
        usage
        exit 2
      fi
      case "$opt_name" in
        --app)      APP_DIR="$2" ;;
        --runner)   RUNNER_SOURCE="$2" ;;
        --gamedata) GAMEDATA_OVERRIDE="$2" ;;
        --steam-dylib) STEAM_DYLIB="$2" ;;
      esac
      shift 2 ;;
    --install)        ACTION="install"; shift ;;
    --no-record)      NO_RECORD=1; shift ;;
    --no-bundle-libs) BUNDLE_LIBS=0; shift ;;
    --no-tune-config) TUNE_CONFIG=0; shift ;;
    --verify)         ACTION="verify"; shift ;;
    --diagnose)       ACTION="diagnose"; shift ;;
    --uninstall)      ACTION="uninstall"; shift ;;
    --build)          DO_BUILD=1; shift ;;
    -h|--help)        usage; exit 0 ;;
    *) echo "ERROR: unknown option: $1" >&2; usage; exit 2 ;;
  esac
done

CONTENTS="$APP_DIR/Contents"
MACOS_DIR="$CONTENTS/MacOS"
RESOURCES_DIR="$CONTENTS/Resources"
LAUNCHER="$MACOS_DIR/BioShockInfinite"
RUNNER_TARGET="$RESOURCES_DIR/runner"
MANIFEST="$RESOURCES_DIR/manifest.sha256"
GAMEDATA_FILE="$RESOURCES_DIR/gamedata.path"
COOKED_FILE="$RESOURCES_DIR/cooked.path"

sha256_file() {
  if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | awk '{print $1}'
  elif command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  else
    echo "ERROR: no sha256 tool available" >&2
    return 1
  fi
}

normalize_app_dir() {
  local parent base
  parent="$(cd "$(dirname "$APP_DIR")" 2>/dev/null && pwd)" || parent="$(dirname "$APP_DIR")"
  base="$(basename "$APP_DIR")"
  APP_DIR="$parent/$base"
  CONTENTS="$APP_DIR/Contents"
  MACOS_DIR="$CONTENTS/MacOS"
  RESOURCES_DIR="$CONTENTS/Resources"
  LAUNCHER="$MACOS_DIR/BioShockInfinite"
  RUNNER_TARGET="$RESOURCES_DIR/runner"
  MANIFEST="$RESOURCES_DIR/manifest.sha256"
  GAMEDATA_FILE="$RESOURCES_DIR/gamedata.path"
  COOKED_FILE="$RESOURCES_DIR/cooked.path"
}

write_manifest() {
  local rel
  : > "$MANIFEST"
  # Self-hash is impossible, so the manifest covers every other installed file.
  while IFS= read -r rel; do
    printf '%s  %s\n' "$(sha256_file "$APP_DIR/$rel")" "$rel" >> "$MANIFEST"
  done < <(cd "$APP_DIR" && find . -type f ! -name manifest.sha256 -print | sed 's#^\./##' | sort)
}

verify_manifest() {
  local expected rel actual failed=0
  [[ -f "$MANIFEST" ]] || { echo "FAIL manifest missing: $MANIFEST"; return 1; }
  while read -r expected rel; do
    [[ -n "$rel" ]] || continue
    if [[ ! -f "$APP_DIR/$rel" ]]; then
      echo "FAIL missing file: $rel"; failed=1; continue
    fi
    actual="$(sha256_file "$APP_DIR/$rel")"
    if [[ "$actual" == "$expected" ]]; then
      echo "OK sha256: $rel"
    else
      echo "FAIL sha256 mismatch: $rel"; failed=1
    fi
  done < "$MANIFEST"
  return "$failed"
}

# Empty or comment-only record means "no install recorded yet" — never a path.
recorded_gamedata() {
  local value
  value="$(cat "$GAMEDATA_FILE" 2>/dev/null || true)"
  case "$value" in
    ''|\#*) printf '%s\n' "" ;;
    *) printf '%s\n' "$value" ;;
  esac
}

package_count() {
  local gamedata_dir="$1"
  [[ -d "$gamedata_dir" ]] || { echo 0; return; }
  find "$gamedata_dir" -type f -name '*.xxx' -print 2>/dev/null | wc -l | tr -d '[:space:]'
}

# Case-fold for comparison: macOS filesystems are case-insensitive by default,
# and 'cd X && pwd -P' may echo the caller's spelling of the very same inode.
case_fold() {
  printf '%s' "$1" | tr '[:upper:]' '[:lower:]'
}

# Canonical absolute path: collapse '..' and resolve existing components.
# python3 ships with macOS; the pure-shell fallback refuses (never guesses)
# when it cannot resolve a path safely.
canonical_dir() {
  local target="$1" resolved="" parent resolved_parent
  case "$target" in
    /*) ;;
    *) echo "ERROR: refusing relative path (cannot canonicalise): $target" >&2; return 1 ;;
  esac
  if command -v python3 >/dev/null 2>&1; then
    resolved="$(python3 -c 'import os,sys;print(os.path.realpath(sys.argv[1]))' "$target")" || {
      echo "ERROR: cannot canonicalise path: $target" >&2; return 1
    }
  else
    # Pure-shell fallback: refuse '..' and any parent we cannot cd into.
    case "/$target/" in
      */../*) echo "ERROR: cannot resolve '..' without python3: $target" >&2; return 1 ;;
    esac
    if [[ -d "$target" ]]; then
      resolved="$(CDPATH= cd -- "$target" 2>/dev/null && pwd -P)" || {
        echo "ERROR: cannot canonicalise path: $target" >&2; return 1
      }
    else
      parent="$(dirname "$target")"
      resolved_parent="$(CDPATH= cd -- "$parent" 2>/dev/null && pwd -P)" || {
        echo "ERROR: cannot canonicalise parent of: $target" >&2; return 1
      }
      resolved="$resolved_parent/$(basename "$target")"
    fi
  fi
  [[ -n "$resolved" ]] || { echo "ERROR: empty canonical path for: $target" >&2; return 1; }
  case "/$resolved/" in
    */../*) echo "ERROR: unresolved '..' component in: $target" >&2; return 1 ;;
  esac
  printf '%s\n' "$resolved"
}

# $1 equals or contains $2 (boundary-aware; "/" contains every absolute path).
# Case-fold both sides so GAME.app and Game.app cannot slip past the guard;
# -ef adds a same-inode check when both paths exist.
path_contains() {
  local outer inner
  outer="$(case_fold "$1")"
  inner="$(case_fold "$2")"
  if [[ "$inner" == "$outer" || "$inner" == "$outer"/* || "$outer" == "/" ]]; then
    return 0
  fi
  if [[ -e "$1" && -e "$2" && "$1" -ef "$2" ]]; then return 0; fi
  return 1
}

# Nearest .app ancestor of GameData: the game bundle we must never write into.
game_bundle_root() {
  local dir="$1"
  while [[ "$dir" != "/" ]]; do
    [[ "$(basename "$dir")" == *.app ]] && { printf '%s\n' "$dir"; return 0; }
    dir="$(dirname "$dir")"
  done
  printf '%s\n' "$1"
}

# Every *.app ancestor of an UNRESOLVED path. realpath() of a symlinked
# Contents/GameData lands outside the bundle, so the raw spelling must be
# checked too; include every ancestor, not only the nearest one.
game_bundle_roots() {
  local dir="$1"
  while [[ "$dir" != "/" && -n "$dir" ]]; do
    [[ "$(basename "$dir")" == *.app ]] && printf '%s\n' "$dir"
    dir="$(dirname "$dir")"
  done
}

# All spellings that must not overlap the app for one GameData path: the
# unresolved argument, its canonical target, and every *.app ancestor of both.
game_overlap_paths() {
  local raw="$1" resolved dir
  printf '%s\n' "$raw"
  resolved="$(canonical_dir "$raw")" || return 1
  printf '%s\n' "$resolved"
  for dir in "$raw" "$resolved"; do
    game_bundle_roots "$dir"
  done
}

# Bundle non-system Homebrew dylibs (SDL2, FFmpeg, transitive deps; never libsteam_api.dylib)
# into Contents/Frameworks/, rewrite rpaths, and ad-hoc sign BEFORE write_manifest().
# No-op for runners with no /opt/homebrew or /usr/local dependencies (e.g. test fixtures).
bundle_frameworks() {
  local runner="$1" fw_dir="$2"
  command -v otool >/dev/null 2>&1 || return 0
  command -v install_name_tool >/dev/null 2>&1 || return 0

  local queue=() seen="|" dep base dep_dir target dylib subdep subbase resolved
  while IFS= read -r dep; do
    [[ -n "$dep" ]] || continue
    [[ "$dep" == *libsteam_api* ]] && continue
    queue+=("$dep")
  done < <(otool -L "$runner" 2>/dev/null | awk 'NR>1 {print $1}' | grep -E '^(/opt/homebrew/|/usr/local/)' || true)

  if (( ${#queue[@]} == 0 )); then
    return 0
  fi

  mkdir -p "$fw_dir"
  local idx=0
  while (( idx < ${#queue[@]} )); do
    dep="${queue[$idx]}"
    idx=$((idx + 1))
    [[ -f "$dep" ]] || continue
    base="$(basename "$dep")"
    case "$seen" in
      *"|$base|"*) continue ;;
    esac
    seen="${seen}${base}|"
    dep_dir="$(dirname "$dep")"
    target="$fw_dir/$base"
    cp -fL "$dep" "$target"
    chmod 755 "$target"
    install_name_tool -id "@loader_path/$base" "$target" 2>/dev/null || true

    while IFS= read -r subdep; do
      [[ -n "$subdep" ]] || continue
      [[ "$subdep" == *libsteam_api* ]] && continue
      subbase="$(basename "$subdep")"
      resolved=""
      case "$subdep" in
        /opt/homebrew/*|/usr/local/*) resolved="$subdep" ;;
        @loader_path/*) resolved="$dep_dir/${subdep#@loader_path/}" ;;
        @rpath/*)
          for cand in "$dep_dir/${subdep#@rpath/}" "/opt/homebrew/lib/${subdep#@rpath/}" "/usr/local/lib/${subdep#@rpath/}"; do
            if [[ -f "$cand" ]]; then resolved="$cand"; break; fi
          done ;;
      esac
      if [[ -n "$resolved" && -f "$resolved" ]]; then
        install_name_tool -change "$subdep" "@loader_path/$subbase" "$target" 2>/dev/null || true
        case "$seen" in
          *"|$subbase|"*) ;;
          *) queue+=("$resolved") ;;
        esac
      fi
    done < <(otool -L "$target" 2>/dev/null | awk 'NR>1 {print $1}' | grep -E '^(/opt/homebrew/|/usr/local/|@rpath/|@loader_path/)' || true)
  done

  while IFS= read -r dep; do
    [[ -n "$dep" ]] || continue
    [[ "$dep" == *libsteam_api* ]] && continue
    base="$(basename "$dep")"
    if [[ -f "$fw_dir/$base" ]]; then
      install_name_tool -change "$dep" "@executable_path/../Frameworks/$base" "$runner" 2>/dev/null || true
    fi
  done < <(otool -L "$runner" 2>/dev/null | awk 'NR>1 {print $1}' | grep -E '^(/opt/homebrew/|/usr/local/)' || true)

  if command -v codesign >/dev/null 2>&1; then
    for dylib in "$fw_dir"/*.dylib; do
      [[ -f "$dylib" ]] && codesign --force --sign - "$dylib" >/dev/null 2>&1 || true
    done
    codesign --force --sign - "$runner" >/dev/null 2>&1 || true
  fi
}

# Apply the Apple Silicon OpenGL performance preset to the user's local XEngine.ini
# (creates a one-time XEngine.ini.bak; never touches Steam GameData; opt out with --no-tune-config).
apply_xengine_perf_config() {
  local ini="$HOME/Documents/Aspyr/BioShock Infinite/XGame/Config/XEngine.ini"
  [[ -f "$ini" && -w "$ini" ]] || return 0
  if [[ -f "$SCRIPT_DIR/apply_perf_config.py" ]] && command -v python3 >/dev/null 2>&1; then
    python3 "$SCRIPT_DIR/apply_perf_config.py" --apply --ini "$ini" || true
  fi
}

# Non-destructive XEngine.ini display & perf-preset check (read-only).
check_xengine_ini() {
  local ini="$HOME/Documents/Aspyr/BioShock Infinite/XGame/Config/XEngine.ini"
  [[ -f "$ini" && -r "$ini" ]] || return 0
  local gamma lowprec
  gamma="$(grep -i '^DisplayGamma=' "$ini" 2>/dev/null | head -n 1 | tr -d '\r' || true)"
  lowprec="$(grep -i '^UseLowPrecisionColorBuffer=' "$ini" 2>/dev/null | head -n 1 | tr -d '\r' || true)"
  if [[ "$gamma" == *2.7* || "$lowprec" == *[Tt][Rr][Uu][Ee]* ]]; then
    echo "  note: XEngine.ini ($ini) has washed-out Aspyr defaults (${gamma:-DisplayGamma=unset}, ${lowprec:-UseLowPrecisionColorBuffer=unset})."
    echo "        For accurate colors, consider setting DisplayGamma=2.200000 and UseLowPrecisionColorBuffer=False."
  fi
  if [[ -f "$SCRIPT_DIR/apply_perf_config.py" ]] && command -v python3 >/dev/null 2>&1; then
    python3 "$SCRIPT_DIR/apply_perf_config.py" --check --ini "$ini" || true
  fi
}

do_install() {
  normalize_app_dir
  # Refuse before writing anything if the runner is missing or not arm64.
  [[ -n "$RUNNER_SOURCE" ]] || RUNNER_SOURCE="$REPO_ROOT/build/x86_trap_runner"
  if [[ ! -f "$RUNNER_SOURCE" && "$RUNNER_SOURCE" == "$REPO_ROOT/build/x86_trap_runner" ]]; then
    if (( DO_BUILD )) && command -v cmake >/dev/null 2>&1; then
      [[ -f "$REPO_ROOT/CMakeLists.txt" ]] || {
        echo "ERROR: --build needs the source checkout (no CMakeLists.txt at $REPO_ROOT)" >&2
        return 1
      }
      echo "Runner missing; building x86_trap_runner (toolchain present)..."
      [[ -f "$REPO_ROOT/build/CMakeCache.txt" ]] || cmake -S "$REPO_ROOT" -B "$REPO_ROOT/build"
      cmake --build "$REPO_ROOT/build" --target x86_trap_runner -j"$(sysctl -n hw.ncpu)"
    else
      echo "ERROR: runner not found: $RUNNER_SOURCE" >&2
      echo "  Build it: cmake --build build --target x86_trap_runner -j$(sysctl -n hw.ncpu)" >&2
      echo "  Or pass --runner /path/to/x86_trap_runner (required for a zip-only copy)" >&2
      return 1
    fi
  fi
  if [[ ! -f "$RUNNER_SOURCE" ]]; then
    echo "ERROR: runner not found: $RUNNER_SOURCE" >&2
    return 1
  fi

  # Resolve (and export) GameData + cooked content dir from find_gamedata.sh.
  unset BS_GAMEDATA_DIR BS_COOKED_CONTENT_DIR
  export BS_GAMEDATA="$GAMEDATA_OVERRIDE"
  # find_gamedata.sh returns non-zero on a rejected explicit path; with set -e
  # that would abort before this message, so consume the status here.
  if ! source "$SCRIPT_DIR/find_gamedata.sh" || [[ -z "${BS_GAMEDATA_DIR:-}" ]]; then
    echo "ERROR: GameData not found or invalid; refusing to install." >&2
    return 1
  fi

  # Never place (or write) the app inside the game install.
  case "$APP_DIR" in
    "$BS_GAMEDATA_DIR"|"$BS_GAMEDATA_DIR"/*)
      echo "ERROR: --app must not be inside GameData: $APP_DIR" >&2; return 1 ;;
  esac

  # Keep the raw check above; also refuse the inverse relationship (app containing
  # GameData/the game bundle). Check raw and canonical spellings plus every
  # *.app ancestor, so a GameData symlink cannot hide the bundle from realpath().
  local app_real gamedata_real bundle_real app_gamedata_link="" guard_path guard_source
  local recorded_raw="$(recorded_gamedata)"
  app_real="$(canonical_dir "$APP_DIR")" || return 1
  gamedata_real="$(canonical_dir "$BS_GAMEDATA_DIR")" || return 1
  if path_contains "$gamedata_real" "$app_real"; then
    echo "ERROR: --app must not be inside GameData: $APP_DIR" >&2; return 1
  fi
  bundle_real="$(game_bundle_root "$gamedata_real")"

  # An existing Contents/GameData entry (directory OR symlink) in the app can
  # point at the real game data; resolve it and apply the same two-way guard.
  if [[ -e "$app_real/Contents/GameData" ]]; then
    app_gamedata_link="$(canonical_dir "$app_real/Contents/GameData")" || return 1
  fi

  while IFS= read -r guard_path; do
    [[ -n "$guard_path" ]] || continue
    if path_contains "$app_real" "$guard_path" || path_contains "$guard_path" "$app_real"; then
      echo "ERROR: --app $APP_DIR overlaps the game install (GameData $gamedata_real, app bundle $bundle_real, conflict $guard_path); this installer never writes into the game install" >&2
      return 1
    fi
  done < <(
    for guard_source in "$BS_GAMEDATA_DIR" "$recorded_raw" "$app_gamedata_link"; do
      [[ -n "$guard_source" ]] && game_overlap_paths "$guard_source"
    done
  )

  # Close the whole family, not just the symlink spelling: a bundle carrying
  # GameData, BioShock3 or *.xxx is never an install target.
  if looks_like_game_bundle "$app_real"; then
    echo "ERROR: refusing to install into $app_real: looks like the game bundle (Contents/GameData, Contents/MacOS/BioShock3, or *.xxx packages); this installer never writes into the game install" >&2
    return 1
  fi

  # Ownership guard, before the first mkdir/cp/write: only a path that does not
  # exist yet, an existing EMPTY directory, or an app that is already ours by
  # the strict is_our_app() test (re-install/upgrade) may be written. Without
  # this, --install hijacks another bundle's Info.plist and a later --uninstall
  # deletes whatever files of theirs remain. Fail closed if inspection fails.
  if [[ -e "$app_real" ]]; then
    local existing_entry="" inspect_status=0
    if [[ -d "$app_real" ]]; then
      existing_entry="$(find "$app_real" -mindepth 1 -print -quit 2>/dev/null)" || inspect_status=$?
      if (( inspect_status != 0 )); then
        echo "ERROR: cannot inspect --app $APP_DIR ($app_real); refusing to modify it" >&2
        return 1
      fi
    else
      existing_entry="$app_real"
    fi
    if [[ -n "$existing_entry" ]] && ! is_our_app "$app_real"; then
      echo "ERROR: refusing to install into $APP_DIR ($app_real): this installer will not modify an app it did not create; pass a different --app (a nonexistent path, an empty directory, or an app previously created by this installer)" >&2
      return 1
    fi
  fi

  # Steam linkage gate (validated BEFORE creating any files in --app):
  # a runner linked against @loader_path/libsteam_api.dylib dies at dyld load
  # if the bundle ships no dylib beside it. Refuse loudly unless the user
  # supplies one with --steam-dylib (never ship a Valve binary by default).
  # Absent otool => stub-mode (never fail on a missing probe tool).
  # Avoid `otool -L ... | grep -q` under `set -o pipefail`: grep -q exits on
  # the first match, which can SIGPIPE (141) otool and make the condition false.
  local otool_out="" needs_steam_dylib=0
  if command -v otool >/dev/null 2>&1; then
    otool_out="$(otool -L "$RUNNER_SOURCE" 2>/dev/null || true)"
  fi
  if [[ "$otool_out" == *libsteam_api* ]]; then
    if [[ -z "$STEAM_DYLIB" ]]; then
      echo "error: runner is linked against libsteam_api.dylib but the bundle does not ship it; refusing to create a .app that would die at dyld load. Rebuild without the Steam dylib (stub mode) or pass --steam-dylib <path>." >&2
      return 1
    fi
    if [[ ! -f "$STEAM_DYLIB" ]]; then
      echo "error: --steam-dylib not found: $STEAM_DYLIB" >&2
      return 1
    fi
    needs_steam_dylib=1
  fi

  mkdir -p "$MACOS_DIR" "$RESOURCES_DIR"
  cp -f "$RUNNER_SOURCE" "$RUNNER_TARGET"
  chmod 755 "$RUNNER_TARGET"
  if (( needs_steam_dylib )); then
    cp -f "$STEAM_DYLIB" "$RESOURCES_DIR/libsteam_api.dylib"
    printf '8870\n' > "$RESOURCES_DIR/steam_appid.txt"
  fi
  if (( BUNDLE_LIBS )); then
    bundle_frameworks "$RUNNER_TARGET" "$CONTENTS/Frameworks"
  fi
  if (( NO_RECORD )); then
    # Release staging: ship no install record; a user --install writes both files.
    # write_manifest (below) hashes these empty files, so inner sums still verify.
    : > "$GAMEDATA_FILE"
    : > "$COOKED_FILE"
  else
    printf '%s\n' "$BS_GAMEDATA_DIR" > "$GAMEDATA_FILE"
    printf '%s\n' "$BS_COOKED_CONTENT_DIR" > "$COOKED_FILE"
  fi

  cat > "$CONTENTS/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleExecutable</key>
  <string>BioShockInfinite</string>
  <key>CFBundleIdentifier</key>
  <string>local.bioshockinfinite.arm64</string>
  <key>CFBundleName</key>
  <string>BioShock Infinite (ARM64)</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleVersion</key>
  <string>0.1</string>
  <key>LSMinimumSystemVersion</key>
  <string>12.0</string>
</dict>
</plist>
PLIST

  cat > "$LAUNCHER" <<'LAUNCHER_SCRIPT'
#!/bin/bash
# Launch from the game's own GameData cwd; no game file is copied or modified.
set -euo pipefail
LAUNCHER_DIR="$(cd "$(dirname "$0")" && pwd)"
RESOURCES="$LAUNCHER_DIR/../Resources"
GAMEDATA_DIR="$(cat "$RESOURCES/gamedata.path")"
COOKED_CONTENT_DIR="$(cat "$RESOURCES/cooked.path")"
if [[ -z "$GAMEDATA_DIR" ]]; then
  echo "error: no GameData recorded yet — run install.sh --install (or --gamedata <path>) first." >&2
  exit 1
fi
[[ -x "$RESOURCES/runner" ]] || { echo "runner missing: $RESOURCES/runner" >&2; exit 1; }
[[ -d "$GAMEDATA_DIR" ]] || { echo "GameData missing: $GAMEDATA_DIR" >&2; exit 1; }
cd "$GAMEDATA_DIR"
export BS_GAMEDATA_DIR="$GAMEDATA_DIR"
export BS_COOKED_CONTENT_DIR="$COOKED_CONTENT_DIR"
export SteamAppId="${SteamAppId:-8870}"
export SteamGameId="${SteamGameId:-8870}"
# Default BS_STEAM_OVERLAY=0 in the .app wrapper for maximum stability.
# Set BS_STEAM_OVERLAY=1 to opt in to Steam's Shift+Tab overlay.
if [[ "${BS_STEAM_OVERLAY:-0}" == "0" ]]; then
  if [[ -n "${DYLD_INSERT_LIBRARIES:-}" ]]; then
    _filtered_dyld="$(printf '%s' "$DYLD_INSERT_LIBRARIES" | tr ':' '\n' | grep -v 'gameoverlayrenderer\.dylib' | paste -sd ':' - || true)"
    if [[ -n "$_filtered_dyld" ]]; then
      export DYLD_INSERT_LIBRARIES="$_filtered_dyld"
    else
      unset DYLD_INSERT_LIBRARIES
    fi
  fi
else
  _overlay_dylib="${BS_STEAM_OVERLAY_DYLIB:-$HOME/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/gameoverlayrenderer.dylib}"
  if [[ -f "$_overlay_dylib" ]] && lipo -archs "$_overlay_dylib" 2>/dev/null | grep -qw arm64; then
    if [[ "${DYLD_INSERT_LIBRARIES:-}" != *"$_overlay_dylib"* ]]; then
      export DYLD_INSERT_LIBRARIES="${_overlay_dylib}${DYLD_INSERT_LIBRARIES:+:$DYLD_INSERT_LIBRARIES}"
    fi
  fi
fi
# Derive BS_MACHO_PATH from the recorded GameData parent so runner never depends on argv[1].
_contents_parent="$(cd "$GAMEDATA_DIR/.." && pwd)"
if [[ -z "${BS_MACHO_PATH:-}" && -f "$_contents_parent/MacOS/BioShock3" ]]; then
  export BS_MACHO_PATH="$_contents_parent/MacOS/BioShock3"
fi
# Steam on macOS tokenizes Launch Options directly (without /bin/sh), so "#",
# the expanded %command% path (BioShock3.app / BioShock3), or Finder's -psn_*
# arrive in "$@". Strip them before exec so runner never mistakes them for a
# Mach-O path in argv[1].
_clean_args=()
for _arg in "$@"; do
  case "$_arg" in
    "#"|"--") break ;;
    -psn_*) continue ;;
    *BioShock3.app|*BioShock3.app/*|*/BioShock3) continue ;;
    *) _clean_args+=("$_arg") ;;
  esac
done
if (( ${#_clean_args[@]} )); then
  set -- "${_clean_args[@]}"
else
  set --
fi
# X86_ALARM=0 disables the debug watchdog: the game runs until the user quits.
# A caller-provided X86_ALARM (e.g. X86_ALARM=45) is preserved.
: "${X86_ALARM:=0}"; export X86_ALARM
exec "$RESOURCES/runner" "$@"
LAUNCHER_SCRIPT
  chmod 755 "$LAUNCHER"

  write_manifest
  echo "INSTALLED app=$APP_DIR"
  if (( NO_RECORD )); then
    echo "  records: empty (release staging; run --install on the destination Mac)"
  else
    echo "  gamedata=$BS_GAMEDATA_DIR (referenced only; nothing copied or modified)"
    echo "  cooked=$BS_COOKED_CONTENT_DIR"
    echo "  steam launch options: \"$LAUNCHER\" # %command%"
    if (( TUNE_CONFIG )); then
      apply_xengine_perf_config
    fi
    check_xengine_ini
  fi
  echo "  runner=$RUNNER_TARGET sha256=$(sha256_file "$RUNNER_TARGET")"
}

do_verify() {
  normalize_app_dir
  local failed=0 gamedata_dir file_info
  if [ -z "$GAMEDATA_OVERRIDE" ] && [ -z "$(recorded_gamedata)" ]; then
    echo "error: no GameData recorded yet — run install.sh --install (or --gamedata <path>) first." >&2
    return 1
  fi
  if [ -n "$GAMEDATA_OVERRIDE" ]; then
    # Honour an explicit path here too; never silently verify the recorded path.
    unset BS_GAMEDATA_DIR BS_COOKED_CONTENT_DIR
    export BS_GAMEDATA="$GAMEDATA_OVERRIDE"
    if ! . "$SCRIPT_DIR/find_gamedata.sh" || [ -z "${BS_GAMEDATA_DIR:-}" ]; then
      echo "FAIL --gamedata $GAMEDATA_OVERRIDE: invalid path; refusing to verify the recorded GameData." >&2
      return 1
    fi
    gamedata_dir="$BS_GAMEDATA_DIR"
  else
    gamedata_dir="$(recorded_gamedata)"
  fi
  [[ -d "$APP_DIR" ]] || { echo "FAIL app missing: $APP_DIR"; return 1; }
  verify_manifest || failed=1

  if [ -n "$GAMEDATA_OVERRIDE" ]; then
    echo "NOTE verifying explicit --gamedata path: $gamedata_dir (recorded: $(recorded_gamedata))"
  fi
  if [[ -n "$gamedata_dir" && -d "$gamedata_dir" ]]; then
    echo "OK gamedata present: $gamedata_dir (.xxx packages: $(package_count "$gamedata_dir"))"
  else
    echo "FAIL GameData missing: ${gamedata_dir:-<not recorded>}"; failed=1
  fi

  file_info="$(file -b "$RUNNER_TARGET" 2>/dev/null || true)"
  if [[ "$file_info" == *arm64* ]]; then
    echo "OK runner arch arm64: $file_info"
  else
    echo "FAIL runner is not arm64: ${file_info:-<unreadable>}"; failed=1
  fi

  if (( failed )); then echo "VERIFY FAIL"; return 1; fi
  echo "VERIFY OK"
}

do_diagnose() {
  normalize_app_dir
  local gamedata_dir cooked file_info
  if [ -z "$GAMEDATA_OVERRIDE" ] && [ -z "$(recorded_gamedata)" ]; then
    echo "error: no GameData recorded yet — run install.sh --install (or --gamedata <path>) first." >&2
    return 1
  fi
  if [ -n "$GAMEDATA_OVERRIDE" ]; then
    # Honour an explicit path here too; never silently report the recorded path.
    unset BS_GAMEDATA_DIR BS_COOKED_CONTENT_DIR
    export BS_GAMEDATA="$GAMEDATA_OVERRIDE"
    if ! . "$SCRIPT_DIR/find_gamedata.sh" || [ -z "${BS_GAMEDATA_DIR:-}" ]; then
      echo "FAIL --gamedata $GAMEDATA_OVERRIDE: invalid path; refusing to fall back." >&2
      return 1
    fi
    gamedata_dir="$BS_GAMEDATA_DIR"
    cooked="${BS_COOKED_CONTENT_DIR:-<not recorded>}"
  else
    gamedata_dir="$(recorded_gamedata)"
    cooked="$(cat "$COOKED_FILE" 2>/dev/null || echo '<not recorded>')"
  fi
  echo "BioShock Infinite ARM64 installer diagnostics"
  if [ -n "$GAMEDATA_OVERRIDE" ]; then
    echo "  gamedata override: $gamedata_dir (recorded: $(recorded_gamedata))"
  fi
  echo "  date: $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
  echo "  macOS: $(sw_vers -productVersion 2>/dev/null || echo unknown) build $(sw_vers -buildVersion 2>/dev/null || echo unknown)"
  echo "  arch: $(uname -m)"
  echo "  app: $APP_DIR"
  echo "  gamedata: ${gamedata_dir:-<not recorded>} (present=$([[ -d "$gamedata_dir" ]] && echo yes || echo no), .xxx packages=$(package_count "$gamedata_dir"))"
  echo "  cooked: $cooked"
  echo "  runner: $RUNNER_TARGET"
  if [[ -f "$RUNNER_TARGET" ]]; then
    echo "  runner_sha256: $(sha256_file "$RUNNER_TARGET")"
    file_info="$(file -b "$RUNNER_TARGET" 2>/dev/null || echo unreadable)"
    echo "  runner_file: $file_info"
  else
    echo "  runner_sha256: MISSING"
  fi
  check_xengine_ini
  echo "  steam launch options: \"$LAUNCHER\" # %command%"
  echo "  glow/GL notes: glow/bloom is guest-rendered; installer ships no shaders and patches no effects"
  echo "  glow/GL notes: renderer requires OpenGL 4.1 Core (SDL2-compat / Metal-backed on Apple Silicon); see PLAYABLE_BUILD_PLAN.md"
  echo "  next step: run 'scripts/install.sh --app $APP_DIR --runner <built-runner>' then open $APP_DIR"
  echo "             if --verify fails, re-copy a fresh arm64 runner and re-run --verify"
}

# Ownership is a CONTENT property, not a set of filenames: our manifest must
# list and match our launcher and runner, and the plist must carry our bundle id.
# Only those two files are hashed (never the whole tree); every manifest line is
# parsed, and any absolute/'..' entry, unparsable line or unreadable file fails
# closed. Manifest hashes are self-authored, so the launcher must also carry
# the signature this installer writes — a forged, self-consistent manifest is
# still not ours. Both --install (upgrade) and --uninstall use this one test.
is_our_app() {
  local app="$1" plist="$1/Contents/Info.plist"
  local manifest="$1/Contents/Resources/manifest.sha256"
  local launcher_rel="Contents/MacOS/BioShockInfinite"
  local runner_rel="Contents/Resources/runner"
  local hash rel line launcher_expected="" runner_expected=""

  command -v shasum >/dev/null 2>&1 || command -v sha256sum >/dev/null 2>&1 || return 1
  [[ -f "$plist" && -r "$plist" ]] || return 1
  [[ -f "$manifest" && -r "$manifest" ]] || return 1
  [[ -f "$app/$launcher_rel" && -r "$app/$launcher_rel" && ! -L "$app/$launcher_rel" ]] || return 1
  [[ -f "$app/$runner_rel" && -r "$app/$runner_rel" && ! -L "$app/$runner_rel" ]] || return 1

  awk '
    /<key>CFBundleIdentifier<\/key>/ { next_line=1; next }
    next_line { next_line=0; index($0, "<string>local.bioshockinfinite.arm64<\/string>") && found=1 }
    END { exit(found ? 0 : 1) }
  ' "$plist" || return 1

  # Our write_manifest() format is "<64 lowercase hex>  <bundle-relative path>".
  while IFS= read -r line || [[ -n "$line" ]]; do
    hash="${line%%  *}"
    rel="${line#*  }"
    [[ "$line" == "$hash  $rel" ]] || return 1
    [[ ${#hash} -eq 64 && "$hash" != *[!0-9a-f]* ]] || return 1
    [[ -n "$rel" ]] || return 1
    case "$rel" in
      /*|*..*) return 1 ;;
    esac
    case "$rel" in
      "$launcher_rel") launcher_expected="$hash" ;;
      "$runner_rel")   runner_expected="$hash" ;;
    esac
  done < "$manifest"
  [[ -n "$launcher_expected" && -n "$runner_expected" ]] || return 1

  # Per-line equivalent of shasum -a 256 -c, limited to launcher and runner.
  [[ "$(sha256_file "$app/$launcher_rel" 2>/dev/null)" == "$launcher_expected" ]] || return 1
  [[ "$(sha256_file "$app/$runner_rel" 2>/dev/null)" == "$runner_expected" ]] || return 1

  # Content signature of the launcher our installer actually writes.
  grep -Fq "# Launch from the game's own GameData cwd; no game file is copied or modified." \
       "$app/$launcher_rel" || return 1
  grep -Fq 'exec "$RESOURCES/runner" "$@"' "$app/$launcher_rel" || return 1
  return 0
}

# Unconditional: a path that looks like the real game bundle is never
# deletable by this installer, regardless of records or discovery.
looks_like_game_bundle() {
  local app="$1"
  if [[ -e "$app/Contents/GameData" ]]; then return 0; fi
  if [[ -e "$app/Contents/MacOS/BioShock3" ]]; then return 0; fi
  if [[ -n "$(find "$app" -type f -name '*.xxx' -print -quit 2>/dev/null)" ]]; then return 0; fi
  return 1
}

do_uninstall() {
  normalize_app_dir
  local gamedata_dir app_real gamedata_real bundle_real
  case "$APP_DIR" in
    ""|"/"|"$HOME"|"$REPO_ROOT") echo "ERROR: refusing to remove unsafe path: $APP_DIR" >&2; return 1 ;;
  esac
  [[ "$APP_DIR" == *.app ]] || { echo "ERROR: refusing to remove non-.app path: $APP_DIR" >&2; return 1; }
  app_real="$(canonical_dir "$APP_DIR")" || return 1
  if [[ ! -d "$app_real" ]]; then echo "UNINSTALL no-op: $APP_DIR does not exist"; return 0; fi

  if looks_like_game_bundle "$app_real"; then
    echo "ERROR: refusing to remove $app_real: looks like the game bundle (Contents/GameData, Contents/MacOS/BioShock3, or *.xxx packages); this installer never deletes the game install" >&2
    return 1
  fi

  # Containment guard must also work for --no-record staging (empty records):
  # use an explicit override, the record, or a read-only discovery as available.
  gamedata_dir="${GAMEDATA_OVERRIDE:-$(recorded_gamedata)}"
  if [[ -z "$gamedata_dir" ]]; then
    gamedata_dir="$(bash "$SCRIPT_DIR/find_gamedata.sh" 2>/dev/null || true)"
  fi
  if [[ -n "$gamedata_dir" ]]; then
    gamedata_real="$(canonical_dir "$gamedata_dir")" || return 1
    bundle_real="$(game_bundle_root "$gamedata_real")"
    if path_contains "$app_real" "$gamedata_real" || path_contains "$app_real" "$bundle_real" \
       || path_contains "$gamedata_real" "$app_real" || path_contains "$bundle_real" "$app_real"; then
      echo "ERROR: refusing to remove a path containing or inside the game install: $app_real (GameData $gamedata_real, app bundle $bundle_real)" >&2
      return 1
    fi
  fi
  if ! is_our_app "$app_real"; then
    echo "ERROR: refusing to remove $app_real: not an app created by this installer (needs CFBundleIdentifier local.bioshockinfinite.arm64 plus launcher, runner and manifest)" >&2
    return 1
  fi
  rm -rf "$app_real"
  echo "UNINSTALL removed $app_real (game install untouched)"
}

case "$ACTION" in
  install)   do_install ;;
  verify)    do_verify ;;
  diagnose)  do_diagnose ;;
  uninstall) do_uninstall ;;
esac
