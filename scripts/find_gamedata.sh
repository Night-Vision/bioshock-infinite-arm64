#!/bin/bash
# Locate the player's EXISTING Steam-macOS BioShock Infinite GameData directory.
# Read-only contract: never writes to, or modifies, the game install.
# stdout = exactly one requested value; diagnostics go to stderr.
set -u

BS_STEAM_GAMEDATA_DEFAULT="${HOME}/Library/Application Support/Steam/steamapps/common/BioShock Infinite/BioShock3.app/Contents/GameData"

bs_log() { printf '%s\n' "$*" >&2; }

bs_gamedata_reason() {
  # stdout = why the path is unusable (empty when valid); status 0 means valid.
  bs_reason_path="$1"
  if [ ! -d "$bs_reason_path" ]; then
    printf '%s\n' 'path does not exist or is not a directory'
    return 1
  fi
  # -L: follow a GameData symlink to the real package tree (do not weaken the .xxx check).
  if [ -z "$(find -L "$bs_reason_path" -type f -name '*.xxx' -print -quit 2>/dev/null)" ]; then
    printf '%s\n' 'no .xxx packages found (not a GameData directory)'
    return 1
  fi
  if [ ! -x "$bs_reason_path/../MacOS/BioShock3" ]; then
    printf '%s\n' "missing $bs_reason_path/../MacOS/BioShock3 executable (not a GameData directory)"
    return 1
  fi
  return 0
}

bs_is_valid_gamedata() {
  bs_gamedata_reason "$1" >/dev/null 2>&1
}

bs_collect_candidates() {
  local user_path="$1" root
  # ponytail: an explicit path must be able to override a valid Steam default.
  [[ -n "$user_path" ]] && printf '%s\n' "$user_path"
  printf '%s\n' "$BS_STEAM_GAMEDATA_DEFAULT"
  for root in \
    "${HOME}/Library/Application Support/Steam/steamapps/common" \
    "${HOME}/Library/Application Support/Steam" \
    "${HOME}/Applications" /Applications /Volumes; do
    [[ -d "$root" ]] || continue
    find "$root" -maxdepth 5 -type d -name GameData -print 2>/dev/null | head -40
  done
}

bs_find_cooked_content_dir() {
  local gamedata_dir="$1" cooked_dir count score best_dir="" best_score=-1
  while IFS= read -r cooked_dir; do
    [[ -d "$cooked_dir" ]] || continue
    count="$(find "$cooked_dir" -maxdepth 1 -type f -name '*.xxx' -print 2>/dev/null | wc -l | tr -d '[:space:]')"
    [[ "$count" -gt 0 ]] || continue
    score="$count"
    # Main game content beats DLC-local content; no locale suffix is hardcoded.
    [[ "$cooked_dir" == "$gamedata_dir/XGame/"* ]] && score=$((score + 1000000))
    if (( score > best_score )); then best_score="$score"; best_dir="$cooked_dir"; fi
  done < <(find -L "$gamedata_dir" -type d -name 'CookedPCConsole*' -print 2>/dev/null | head -40)
  [[ -n "$best_dir" ]] || return 1
  printf '%s\n' "$best_dir"
}

bs_resolve_gamedata() {
  local user_path="${1:-${BS_GAMEDATA:-}}" candidate cooked reason
  # Explicit CLI/env path is binding: validate it and stop; never fall back.
  if [ -n "$user_path" ]; then
    if ! reason="$(bs_gamedata_reason "$user_path")"; then
      bs_log "error: --gamedata $user_path: $reason"
      return 1
    fi
    if cooked="$(bs_find_cooked_content_dir "$user_path")"; then
      BS_GAMEDATA_DIR="$user_path"
      BS_COOKED_CONTENT_DIR="$cooked"
      export BS_GAMEDATA_DIR BS_COOKED_CONTENT_DIR
      return 0
    fi
    bs_log "error: --gamedata $user_path: no CookedPCConsole* dir with .xxx files (not a GameData directory)"
    return 1
  fi
  while IFS= read -r candidate; do
    [[ -n "$candidate" ]] || continue
    if bs_is_valid_gamedata "$candidate"; then
      if cooked="$(bs_find_cooked_content_dir "$candidate")"; then
        BS_GAMEDATA_DIR="$candidate"
        BS_COOKED_CONTENT_DIR="$cooked"
        export BS_GAMEDATA_DIR BS_COOKED_CONTENT_DIR
        return 0
      fi
      bs_log "find_gamedata: $candidate has packages but no CookedPCConsole* dir with .xxx files"
    fi
  done < <(bs_collect_candidates "$user_path")
  return 1
}

bs_usage() {
  cat <<'USAGE' >&2
Usage: scripts/find_gamedata.sh [--cooked|--all|--check] [GAMEDATA_PATH]
  (no flag)      print the resolved GameData directory
  --cooked       print the resolved CookedPCConsole* directory (no locale hardcoded)
  --all          print GAMEDATA=... and COOKED=...
  --check        print a one-line OK report
  GAMEDATA_PATH  explicit override (also BS_GAMEDATA); binding: invalid path aborts without fallback
  when sourced, returns non-zero and clears BS_GAMEDATA_DIR/BS_COOKED_CONTENT_DIR if the explicit path is rejected
USAGE
}

bs_cli() {
  local mode="path" user_path="" packages
  while (( $# )); do
    case "$1" in
      --cooked) mode="cooked" ;;
      --all)    mode="all" ;;
      --check)  mode="check" ;;
      -h|--help) bs_usage; return 0 ;;
      -*) bs_log "ERROR: unknown option: $1"; return 2 ;;
      *) user_path="$1" ;;
    esac
    shift
  done
  if ! bs_resolve_gamedata "$user_path"; then
    if [ -n "${user_path:-${BS_GAMEDATA:-}}" ]; then
      bs_log "ERROR: explicit GameData path rejected; refusing to fall back to another candidate."
    else
      bs_log "ERROR: BioShock Infinite GameData not found."
      bs_log "  Tried: explicit path (${BS_GAMEDATA:-none}), Steam default ($BS_STEAM_GAMEDATA_DEFAULT), common roots."
      bs_log "  Pass the GameData path as an argument or set BS_GAMEDATA."
      bs_log "  Valid means: <GameData>/../MacOS/BioShock3 executable plus at least one .xxx package."
    fi
    return 1
  fi
  case "$mode" in
    path)   printf '%s\n' "$BS_GAMEDATA_DIR" ;;
    cooked) printf '%s\n' "$BS_COOKED_CONTENT_DIR" ;;
    all)    printf 'GAMEDATA=%s\nCOOKED=%s\n' "$BS_GAMEDATA_DIR" "$BS_COOKED_CONTENT_DIR" ;;
    check)  packages="$(find "$BS_GAMEDATA_DIR" -type f -name '*.xxx' -print 2>/dev/null | wc -l | tr -d '[:space:]')"
            printf 'OK gamedata=%s cooked=%s packages=%s\n' "$BS_GAMEDATA_DIR" "$BS_COOKED_CONTENT_DIR" "$packages" ;;
  esac
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
  bs_cli "$@"
  exit $?
fi

# Sourced: resolve once and export BS_GAMEDATA_DIR / BS_COOKED_CONTENT_DIR to the caller.
# An explicit path is binding: on rejection clear any values left by an earlier
# resolution and fail the sourcing shell, so a check of BS_GAMEDATA_DIR cannot
# accept a stale/rejected path. Discovery-mode failure remains a log-only no-op.
if ! bs_resolve_gamedata "${BS_GAMEDATA:-}"; then
  if [ -n "${BS_GAMEDATA:-}" ]; then
    bs_log "find_gamedata: explicit GameData path rejected; refusing to fall back."
    unset BS_GAMEDATA_DIR BS_COOKED_CONTENT_DIR
    return 1
  fi
  bs_log "find_gamedata: GameData not found (set BS_GAMEDATA or pass a path to the CLI)"
fi
