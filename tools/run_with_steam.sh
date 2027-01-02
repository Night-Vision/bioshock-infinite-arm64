#!/usr/bin/env bash
# Launch BioShock Infinite (ARM64) with live Steamworks integration and,
# when an arm64 slice is available, Steam's Shift+Tab overlay renderer.
#
# Environment variables:
#   X86_ALARM=0|45            Alarm timeout in seconds (0 = unrestricted)
#   BS_STEAM=1                Enable verbose Steamworks bridge trace
#   BS_RS_TRACE=1             Enable RemoteStorage call trace
#   BS_STEAM_CLOUD=0          Disable live Steam Cloud (local filesystem only)
#   BS_STEAM_OVERLAY=0        Skip injecting Steam gameoverlayrenderer.dylib
#   BS_STEAM_OVERLAY_DYLIB=   Explicit path to gameoverlayrenderer.dylib
#   BS_PERF_LOG=1             Enable periodic frame/GL perf telemetry
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RUNNER="$REPO_ROOT/build/x86_trap_runner"

if [[ ! -x "$RUNNER" ]]; then
  echo "[run_with_steam] missing executable: $RUNNER" >&2
  echo "[run_with_steam] build first with: cmake --build build --target x86_trap_runner -j" >&2
  exit 1
fi

# SteamAPI_Init() checks steam_appid.txt in the current working directory
# (in addition to SteamAppId/SteamGameId env vars).
if [[ ! -f "$REPO_ROOT/steam_appid.txt" ]]; then
  printf '8870\n' > "$REPO_ROOT/steam_appid.txt"
fi

export SteamAppId="${SteamAppId:-8870}"
export SteamGameId="${SteamGameId:-8870}"

OVERLAY_DYLIB="${BS_STEAM_OVERLAY_DYLIB:-$HOME/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/gameoverlayrenderer.dylib}"

if [[ "${BS_STEAM_OVERLAY:-1}" != "0" && -f "$OVERLAY_DYLIB" ]]; then
  if lipo -archs "$OVERLAY_DYLIB" 2>/dev/null | grep -qw arm64; then
    if [[ -n "${DYLD_INSERT_LIBRARIES:-}" ]]; then
      export DYLD_INSERT_LIBRARIES="$OVERLAY_DYLIB:$DYLD_INSERT_LIBRARIES"
    else
      export DYLD_INSERT_LIBRARIES="$OVERLAY_DYLIB"
    fi
  else
    echo "[run_with_steam] note: $OVERLAY_DYLIB has no arm64 slice; launching without Shift+Tab overlay injection (Cloud saves & achievements still active)." >&2
  fi
fi

exec "$RUNNER" "$@"
