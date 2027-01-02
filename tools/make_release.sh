#!/bin/bash
# Produce a clean-room source/tooling release archive (default) or legacy local runner zip.
# Clean-room mode fails closed if any game assets, translated shards, or prebuilt binaries leak in.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
RUNNER_SOURCE="${BS_RUNNER:-$REPO_ROOT/build/x86_trap_runner}"
OUT_DIR="${BS_RELEASE_DIR:-$REPO_ROOT/build/release}"
STAGING_DIR=""
MODE="clean-room"
DO_BUILD=0
NO_BUILD=0

usage() {
  cat <<'USAGE' >&2
Usage: tools/make_release.sh [--clean-room|--legacy-binary] [options]
  --clean-room     (default) package clean-room source + lifter + runtime + scripts + docs
                   as BioShockInfinite-arm64-cleanroom.tar.gz (zero game assets, zero lifted
                   shards, zero prebuilt x86_trap_runner binaries)
  --legacy-binary  stage a local BioShockInfinite-arm64.zip around an existing arm64 runner
  --runner PATH    existing arm64 runner for --legacy-binary (default: build/x86_trap_runner)
  --out DIR        artifact directory (default: build/release)
  --staging DIR    staging directory (optional)
  --build          (--legacy-binary) force a runner build when missing
  --no-build       (--legacy-binary) never build; fail if the runner is missing
USAGE
}

while (( $# )); do
  case "$1" in
    --clean-room)    MODE="clean-room"; shift ;;
    --legacy-binary) MODE="legacy-binary"; shift ;;
    --runner)        RUNNER_SOURCE="$2"; shift 2 ;;
    --out)           OUT_DIR="$2"; shift 2 ;;
    --staging)       STAGING_DIR="$2"; shift 2 ;;
    --build)         DO_BUILD=1; shift ;;
    --no-build)      NO_BUILD=1; shift ;;
    -h|--help)       usage; exit 0 ;;
    *) echo "ERROR: unknown option: $1" >&2; usage; exit 2 ;;
  esac
done

do_clean_room() {
  mkdir -p "$OUT_DIR"
  if [[ -z "$STAGING_DIR" ]]; then
    STAGING_DIR="$(mktemp -d "${TMPDIR:-/tmp}/bsi-cleanroom.XXXXXX")"
  fi
  local stage_root="$STAGING_DIR/bioshock-infinite-arm64"
  rm -rf "$stage_root"
  mkdir -p "$stage_root"

  echo "Exporting clean-room source tree into $stage_root"
  if git -C "$REPO_ROOT" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    git -C "$REPO_ROOT" archive --format=tar HEAD | tar -xf - -C "$stage_root"
  else
    cp -R "$REPO_ROOT"/. "$stage_root"/
  fi

  # Strip all translated/lifted guest code shards, binary dumps, local builds, SDKs, and internal dev scratch.
  rm -rf \
    "$stage_root/.git" \
    "$stage_root/build" \
    "$stage_root/sdk" \
    "$stage_root/steam_appid.txt" \
    "$stage_root/analysis" \
    "$stage_root/ghidra" \
    "$stage_root/src/recomp/x86_shards" \
    "$stage_root/src/recomp/extra_shards" \
    "$stage_root/src/recomp/extra_shards2" \
    "$stage_root/src/recomp/shards" \
    "$stage_root/src/recomp/lifted_boot.c" \
    "$stage_root/src/recomp/lifted_engine_boot.c" \
    "$stage_root/src/recomp/lifted_sample.c" \
    "$stage_root/AGENTS.md" \
    "$stage_root/docs/AGENTS.md" \
    "$stage_root/docs/archive" \
    "$stage_root/tools/start-ghidra-gui.sh" \
    "$stage_root/tools/start-ghidra-headless.sh"
  mkdir -p "$stage_root/src/recomp/x86_shards"
  printf 'Generated locally by scripts/build_from_steam.sh from your Steam BioShock3 binary.\n' \
    > "$stage_root/src/recomp/x86_shards/README.txt"

  local tar_path="$OUT_DIR/BioShockInfinite-arm64-cleanroom.tar.gz"
  local sums_path="$OUT_DIR/SHA256SUMS"
  rm -f "$tar_path" "$sums_path"
  COPYFILE_DISABLE=1 tar -czf "$tar_path" -C "$STAGING_DIR" bioshock-infinite-arm64

  # Fail closed: verify zero game assets, zero lifted C shards/files, zero binary dumps, zero prebuilt binaries, zero Valve dylibs.
  local entries bad
  entries="$(tar -tzf "$tar_path")"
  bad="$(printf '%s\n' "$entries" | grep -Ei \
    '(\.(xxx|tfc|bik|bundle|dylib|gpr|rep)(/|$)|(^|/)(GameData|BioShock3\.app|x86_trap_runner|steam_appid\.txt|analysis|ghidra)(/|$)|src/recomp/(x86_shards|extra_shards|extra_shards2|shards)/.*\.c$|src/recomp/lifted_.*\.c$)' || true)"
  if [[ -n "$bad" ]]; then
    echo "ERROR: refusing to publish clean-room archive; forbidden entries detected:" >&2
    printf '  %s\n' "$bad" >&2
    rm -f "$tar_path"
    exit 1
  fi

  (cd "$OUT_DIR" && shasum -a 256 "$(basename "$tar_path")" > SHA256SUMS)
  echo "CLEAN-ROOM archive check: OK (0 game assets, 0 lifted .c files, 0 binary dumps, 0 prebuilt binaries)"
  echo "CLEAN-ROOM entries: $(printf '%s\n' "$entries" | wc -l | tr -d '[:space:]')"
  echo "RELEASE artifacts:"
  echo "  archive: $tar_path"
  echo "  sha256sums: $sums_path"
  echo "  sha256: $(awk '{print $1}' "$sums_path")"
}

do_legacy_binary() {
  if [[ ! -f "$RUNNER_SOURCE" ]]; then
    if (( NO_BUILD )); then
      echo "ERROR: runner missing and --no-build set: $RUNNER_SOURCE" >&2; exit 1
    fi
    if (( DO_BUILD )) || command -v cmake >/dev/null 2>&1; then
      if [[ ! -f "$REPO_ROOT/CMakeLists.txt" ]]; then
        echo "ERROR: no CMakeLists.txt to build the runner from" >&2; exit 1
      fi
      echo "Runner missing; building x86_trap_runner (toolchain present)..."
      [[ -f "$REPO_ROOT/build/CMakeCache.txt" ]] || cmake -S "$REPO_ROOT" -B "$REPO_ROOT/build"
      cmake --build "$REPO_ROOT/build" --target x86_trap_runner -j"$(sysctl -n hw.ncpu)"
    else
      echo "ERROR: runner missing and no toolchain: $RUNNER_SOURCE" >&2; exit 1
    fi
  fi
  [[ -f "$RUNNER_SOURCE" ]] || { echo "ERROR: runner still missing: $RUNNER_SOURCE" >&2; exit 1; }

  if [[ -z "$STAGING_DIR" ]]; then
    STAGING_DIR="$(mktemp -d "${TMPDIR:-/tmp}/bsi-release.XXXXXX")"
  fi
  mkdir -p "$STAGING_DIR" "$OUT_DIR"
  APP_DIR="$STAGING_DIR/BioShockInfinite.app"
  rm -rf "$APP_DIR"

  echo "Staging app into $APP_DIR"
  "$REPO_ROOT/scripts/install.sh" --install --no-record --app "$APP_DIR" --runner "$RUNNER_SOURCE"

  cp "$REPO_ROOT/scripts/install.sh" "$STAGING_DIR/install.sh"
  cp "$REPO_ROOT/scripts/find_gamedata.sh" "$STAGING_DIR/find_gamedata.sh"
  cp "$REPO_ROOT/docs/INSTALL.md" "$STAGING_DIR/INSTALL.md"
  cp "$REPO_ROOT/README.md" "$STAGING_DIR/README.md"
  cp "$REPO_ROOT/LICENSE" "$STAGING_DIR/LICENSE"
  chmod 755 "$STAGING_DIR/install.sh" "$STAGING_DIR/find_gamedata.sh"

  (
    cd "$STAGING_DIR"
    {
      find BioShockInfinite.app -type f -print | sort
      printf '%s\n' install.sh find_gamedata.sh INSTALL.md README.md LICENSE
    } | while IFS= read -r rel; do shasum -a 256 "$rel"; done
  ) > "$STAGING_DIR/SHA256SUMS"

  ZIP_PATH="$OUT_DIR/BioShockInfinite-arm64.zip"
  SUMS_PATH="$OUT_DIR/SHA256SUMS"
  rm -f "$ZIP_PATH" "$SUMS_PATH"
  (cd "$STAGING_DIR" && zip -q -r -y "$ZIP_PATH" BioShockInfinite.app install.sh find_gamedata.sh INSTALL.md README.md LICENSE SHA256SUMS)

  ENTRIES="$(unzip -Z1 "$ZIP_PATH")"
  BAD="$(printf '%s\n' "$ENTRIES" | grep -Ei '(\.(xxx|tfc|bik|bundle)(/|$)|(^|/)(GameData|BioShock3\.app)(/|$))' || true)"
  ALLOWED_RE='^(BioShockInfinite\.app/|install\.sh$|find_gamedata\.sh$|INSTALL\.md$|README\.md$|LICENSE$|SHA256SUMS$)'
  STRAY="$(printf '%s\n' "$ENTRIES" | grep -Ev "$ALLOWED_RE" || true)"
  if [[ -n "$BAD" || -n "$STRAY" ]]; then
    echo "ERROR: refusing to publish; zip contains game-owned or unexpected entries:" >&2
    [[ -z "$BAD" ]] || printf '  game-owned: %s\n' "$BAD" >&2
    [[ -z "$STRAY" ]] || printf '  unexpected entry: %s\n' "$STRAY" >&2
    rm -f "$ZIP_PATH"
    exit 1
  fi
  for path_entry in BioShockInfinite.app/Contents/Resources/gamedata.path BioShockInfinite.app/Contents/Resources/cooked.path; do
    path_bytes=0
    if printf '%s\n' "$ENTRIES" | grep -Fxq "$path_entry"; then
      path_bytes="$(unzip -p "$ZIP_PATH" "$path_entry" | wc -c | tr -d '[:space:]')"
    fi
    if [[ "$path_bytes" != "0" ]]; then
      echo "ERROR: refusing to publish; $path_entry is not empty ($path_bytes bytes)" >&2
      rm -f "$ZIP_PATH"
      exit 1
    fi
  done
  echo "zip path records check: OK (gamedata.path/cooked.path empty; no packager paths)"
  echo "zip content check: OK (no .xxx/.tfc/.bik/.bundle/GameData entries; only the app, five payload files and SHA256SUMS)"
  echo "zip entries: $(printf '%s\n' "$ENTRIES" | wc -l | tr -d '[:space:]')"

  (cd "$OUT_DIR" && shasum -a 256 "$(basename "$ZIP_PATH")" > SHA256SUMS)
  echo "RELEASE artifacts:"
  echo "  zip: $ZIP_PATH"
  echo "  sha256sums: $SUMS_PATH"
  echo "  staging: $STAGING_DIR"
  echo "  sha256: $(cat "$SUMS_PATH" | awk '{print $1}')"
}

case "$MODE" in
  clean-room)    do_clean_room ;;
  legacy-binary) do_legacy_binary ;;
esac
