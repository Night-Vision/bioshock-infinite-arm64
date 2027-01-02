#!/bin/sh
# Task 1 + Task 2 probe-silence regression: with every BS_* probe variable
# unset the runner must emit zero [pe#] and zero [mv#] lines. One game
# instance only; run serially.
# Usage: sh tests/test_probe_quiet.sh [seconds]   (default 12, watchdog via X86_ALARM)
set -u

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" 2>/dev/null && pwd) || exit 1
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." 2>/dev/null && pwd) || exit 1
RUNNER="$REPO_ROOT/build/x86_trap_runner"
LOG="$REPO_ROOT/build/task1_silent.log"
GD=${PROBE_QUIET_GAMEDATA:-"/Users/ilyaashirov/Library/Application Support/Steam/steamapps/common/BioShock Infinite/BioShock3.app/Contents/GameData"}
SECONDS_TO_RUN=${1:-${PROBE_QUIET_SECONDS:-12}}

if [ ! -x "$RUNNER" ]; then
    printf 'SKIP probe quiet: runner missing (%s)\n' "$RUNNER" >&2
    exit 77
fi
if [ ! -d "$GD" ]; then
    printf 'SKIP probe quiet: GameData absent (%s); set PROBE_QUIET_GAMEDATA\n' "$GD" >&2
    exit 77
fi
if env | grep -q '^BS_'; then
    printf 'FAIL probe quiet: unset all BS_* variables first\n' >&2
    exit 1
fi

: > "$LOG" || exit 1
(cd "$GD" && X86_ALARM="$SECONDS_TO_RUN" "$RUNNER") >> "$LOG" 2>&1
RUNNER_RC=$?
printf 'EXIT=%s\n' "$RUNNER_RC" >> "$LOG"
if [ "$RUNNER_RC" -ne 142 ]; then
    printf 'FAIL probe quiet: expected watchdog EXIT=142, got %s (see %s)\n' "$RUNNER_RC" "$LOG" >&2
    exit 1
fi

PE_LINES=$(grep -c '\[pe#\]' "$LOG" || true)
MV_LINES=$(grep -c '\[mv#\]' "$LOG" || true)
F3_LINES=$(grep -c '\[f3a7#\]' "$LOG" || true)
printf 'PE_LINES=%s\n' "$PE_LINES"
printf 'MV_LINES=%s\n' "$MV_LINES"
printf 'F3_LINES=%s\n' "$F3_LINES"
printf 'LOG=%s\n' "$LOG"
if [ "$PE_LINES" -ne 0 ] || [ "$MV_LINES" -ne 0 ] || [ "$F3_LINES" -ne 0 ]; then
    printf 'FAIL probe quiet: %s [pe#] / %s [mv#] / %s [f3a7#] lines with no BS_* env\n' \
        "$PE_LINES" "$MV_LINES" "$F3_LINES" >&2
    exit 1
fi

# A zero is only meaningful if the run got far enough for the probe to be able to
# fire. BS_FLA3A7 emits one [f3a7#] line per tick, so the gate is proof of liveness:
# re-run briefly WITH the gate and require that it emitted at least one tick sample.
# That also positively proves the group is wired (a mistyped env var would fail here).
LIVE_LOG="$REPO_ROOT/build/task1_silent_live.log"
: > "$LIVE_LOG" || exit 1
(cd "$GD" && BS_FLA3A7=1 X86_ALARM="$SECONDS_TO_RUN" "$RUNNER") >> "$LIVE_LOG" 2>&1 || true
LIVE_RC=$?
printf 'EXIT=%s\n' "$LIVE_RC" >> "$LIVE_LOG"
# The group emits at least the shutdown TOTAL lines when gated (4 x TOTAL + engine
# + a final sample), even on a run that never reaches a wrapper - so this proves
# the group is wired and the env var is spelled correctly without needing a long run.
F3_LIVE_LINES=$(grep -c '\[f3a7#\]' "$LIVE_LOG" || true)
printf 'F3_LIVE_LINES=%s\n' "$F3_LIVE_LINES"
if [ "$F3_LIVE_LINES" -lt 5 ]; then
    printf 'FAIL probe quiet: BS_FLA3A7=1 emitted %s [f3a7#] lines, expected the 4 TOTAL + engine + final sample (see %s)\n' \
        "$F3_LIVE_LINES" "$LIVE_LOG" >&2
    exit 1
fi
printf 'PASS probe quiet: zero [pe#]/[mv#]/[f3a7#] with no BS_* env, and the group is live when gated\n'
