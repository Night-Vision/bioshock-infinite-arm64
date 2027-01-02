#!/usr/bin/env bash
# One-command clean-room local lifter, builder, and .app installer for Apple Silicon.
# Reads the user's own Steam BioShock3 binary read-only; never copies or modifies Steam files.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

APP_DIR="${BS_APP_DIR:-$HOME/Applications/BioShockInfinite.app}"
GAMEDATA_OVERRIDE="${BS_GAMEDATA:-}"
BIN_OVERRIDE="${BS_MACHO_PATH:-}"
STEAM_DYLIB=""
ENABLE_LTO="OFF"
FORCE_LIFT=0
SKIP_INSTALL=0
TUNE_CONFIG=1
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"

usage() {
  cat <<'USAGE' >&2
Usage: scripts/build_from_steam.sh [options]
  --app DIR           Destination .app bundle (default: ~/Applications/BioShockInfinite.app)
  --gamedata PATH     Explicit Steam GameData directory override (also BS_GAMEDATA)
  --bin PATH          Explicit path to Steam BioShock3 i386 Mach-O binary
  --steam-dylib PATH  Optional user-supplied arm64 libsteam_api.dylib
  --lto               Enable ThinLTO (-DBS_ENABLE_LTO=ON; slower first build, smaller binary)
  --no-lto            Disable ThinLTO (default for fast local builds)
  --force-lift        Force full re-lift from BioShock3 even if shards already exist
  --skip-install      Lift and build build/x86_trap_runner only; skip .app installation
  --no-tune-config    Do not apply the Apple Silicon OpenGL perf preset to XEngine.ini
  --jobs N            Parallel workers for lifting and compiling (default: CPU count)
  -h, --help          Show this help
USAGE
}

while (( $# )); do
  case "$1" in
    --app)         APP_DIR="$2"; shift 2 ;;
    --gamedata)    GAMEDATA_OVERRIDE="$2"; shift 2 ;;
    --bin)         BIN_OVERRIDE="$2"; shift 2 ;;
    --steam-dylib) STEAM_DYLIB="$2"; shift 2 ;;
    --lto)         ENABLE_LTO="ON"; shift ;;
    --no-lto)      ENABLE_LTO="OFF"; shift ;;
    --force-lift)  FORCE_LIFT=1; shift ;;
    --skip-install) SKIP_INSTALL=1; shift ;;
    --no-tune-config) TUNE_CONFIG=0; shift ;;
    --jobs)        JOBS="$2"; shift 2 ;;
    -h|--help)     usage; exit 0 ;;
    *) echo "ERROR: unknown option: $1" >&2; usage; exit 2 ;;
  esac
done

echo "==> [1/5] Preflight checks"
if [[ "$(uname -s)" != "Darwin" || "$(uname -m)" != "arm64" ]]; then
  echo "ERROR: Apple Silicon (arm64 macOS 12+) is required; detected $(uname -s)/$(uname -m)." >&2
  exit 1
fi

missing_tools=()
for tool in clang cmake pkg-config python3; do
  command -v "$tool" >/dev/null 2>&1 || missing_tools+=("$tool")
done
if (( ${#missing_tools[@]} > 0 )); then
  echo "ERROR: missing required tools: ${missing_tools[*]}" >&2
  echo "  Install Xcode CLT: xcode-select --install" >&2
  echo "  Install Homebrew deps: brew install cmake pkg-config sdl2 ffmpeg simde glslang spirv-cross" >&2
  exit 1
fi

if ! pkg-config --exists sdl2 libavformat libavcodec libavutil libswscale libswresample simde spirv-cross-c; then
  echo "ERROR: missing required pkg-config packages (SDL2, FFmpeg, simde, or spirv-cross)." >&2
  echo "  Install via Homebrew: brew install cmake pkg-config sdl2 ffmpeg simde glslang spirv-cross" >&2
  exit 1
fi

_brew_prefix="$(brew --prefix 2>/dev/null || echo /opt/homebrew)"
if [[ ! -f "$_brew_prefix/include/glslang/Include/glslang_c_interface.h" && \
      ! -f "/opt/homebrew/include/glslang/Include/glslang_c_interface.h" && \
      ! -f "/usr/local/include/glslang/Include/glslang_c_interface.h" ]]; then
  echo "ERROR: missing glslang headers (glslang/Include/glslang_c_interface.h)." >&2
  echo "  Install via Homebrew: brew install cmake pkg-config sdl2 ffmpeg simde glslang spirv-cross" >&2
  exit 1
fi

# Locate Steam GameData and BioShock3 binary read-only.
unset BS_GAMEDATA_DIR BS_COOKED_CONTENT_DIR
export BS_GAMEDATA="$GAMEDATA_OVERRIDE"
if ! source "$SCRIPT_DIR/find_gamedata.sh" || [[ -z "${BS_GAMEDATA_DIR:-}" ]]; then
  echo "ERROR: Could not locate your Steam BioShock Infinite installation." >&2
  echo "  Install BioShock Infinite via Steam, or pass --gamedata \"/path/to/BioShock3.app/Contents/GameData\"." >&2
  exit 1
fi

if [[ -n "$BIN_OVERRIDE" ]]; then
  BIOSHOCK_BIN="$BIN_OVERRIDE"
else
  BIOSHOCK_BIN="$(cd "$BS_GAMEDATA_DIR/.." && pwd)/MacOS/BioShock3"
fi
if [[ ! -f "$BIOSHOCK_BIN" ]]; then
  echo "ERROR: BioShock3 executable not found at: $BIOSHOCK_BIN" >&2
  exit 1
fi
echo "  GameData : $BS_GAMEDATA_DIR (read-only)"
echo "  BioShock3: $BIOSHOCK_BIN (read-only)"
echo "  Workers  : $JOBS | ThinLTO: $ENABLE_LTO"

echo "==> [2/5] Preparing clean-room local lifter"
SHARD_DIR="$REPO_ROOT/src/recomp/x86_shards"
NEED_LIFT=0
if (( FORCE_LIFT )); then
  NEED_LIFT=1
elif [[ ! -f "$SHARD_DIR/x86_shards_reg.c" ]]; then
  NEED_LIFT=1
elif [[ -f "$SHARD_DIR/.cleanroom_stamp" ]]; then
  NEED_LIFT=1
fi

if (( NEED_LIFT )); then
  LIFT_PYTHON=""
  if python3 -c "import capstone" >/dev/null 2>&1; then
    LIFT_PYTHON="python3"
  else
    VENV_DIR="$REPO_ROOT/build/.lift_venv"
    if [[ ! -x "$VENV_DIR/bin/python3" ]]; then
      echo "  Creating local Python venv for capstone at build/.lift_venv..."
      mkdir -p "$REPO_ROOT/build"
      python3 -m venv "$VENV_DIR"
    fi
    if ! "$VENV_DIR/bin/python3" -c "import capstone" >/dev/null 2>&1; then
      echo "  Installing capstone into build/.lift_venv..."
      "$VENV_DIR/bin/pip" install --quiet capstone
    fi
    LIFT_PYTHON="$VENV_DIR/bin/python3"
  fi

  LIFT_ARGS=(--bin "$BIOSHOCK_BIN" --shard-dir "$SHARD_DIR" --jobs "$JOBS")
  if (( FORCE_LIFT )); then
    LIFT_ARGS+=(--force)
  fi
  "$LIFT_PYTHON" "$REPO_ROOT/recomp/lift_cleanroom.py" "${LIFT_ARGS[@]}"
else
  echo "  Using existing lifted shards in src/recomp/x86_shards/ (pass --force-lift to regenerate)."
fi

echo "==> [3/5] Configuring CMake (BS_ENABLE_LTO=$ENABLE_LTO)"
mkdir -p "$REPO_ROOT/build"
if [[ -n "$STEAM_DYLIB" ]]; then
  if [[ ! -f "$STEAM_DYLIB" ]]; then
    echo "ERROR: --steam-dylib not found: $STEAM_DYLIB" >&2
    exit 1
  fi
  cp -f "$STEAM_DYLIB" "$REPO_ROOT/build/libsteam_api.dylib"
fi
LOCK_DIR="$REPO_ROOT/build/.build.lock"
if ! mkdir "$LOCK_DIR" 2>/dev/null; then
  echo "ERROR: another build is in progress ($LOCK_DIR exists). Wait for it to finish or remove the stale lock." >&2
  exit 1
fi
trap 'rmdir "$LOCK_DIR" 2>/dev/null || true' EXIT

cmake -S "$REPO_ROOT" -B "$REPO_ROOT/build" -DBS_ENABLE_LTO="$ENABLE_LTO"

echo "==> [4/5] Compiling native ARM64 runner (x86_trap_runner)"
cmake --build "$REPO_ROOT/build" --target x86_trap_runner -j"$JOBS"

if (( SKIP_INSTALL )); then
  echo "==> [5/5] Build complete (--skip-install): $REPO_ROOT/build/x86_trap_runner"
  exit 0
fi

echo "==> [5/5] Installing BioShockInfinite.app"
INSTALL_ARGS=(--install --app "$APP_DIR" --runner "$REPO_ROOT/build/x86_trap_runner")
if (( ! TUNE_CONFIG )); then
  INSTALL_ARGS+=(--no-tune-config)
fi
if [[ -n "$GAMEDATA_OVERRIDE" ]]; then
  INSTALL_ARGS+=(--gamedata "$GAMEDATA_OVERRIDE")
fi
if [[ -z "$STEAM_DYLIB" && -f "$REPO_ROOT/build/libsteam_api.dylib" ]] && command -v otool >/dev/null 2>&1; then
  _runner_otool="$(otool -L "$REPO_ROOT/build/x86_trap_runner" 2>/dev/null || true)"
  if [[ "$_runner_otool" == *libsteam_api* ]]; then
    STEAM_DYLIB="$REPO_ROOT/build/libsteam_api.dylib"
  fi
fi
if [[ -n "$STEAM_DYLIB" ]]; then
  INSTALL_ARGS+=(--steam-dylib "$STEAM_DYLIB")
fi
"$SCRIPT_DIR/install.sh" "${INSTALL_ARGS[@]}"
