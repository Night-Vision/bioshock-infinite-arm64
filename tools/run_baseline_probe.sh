#!/bin/bash
# Run the trap runner in the documented baseline configuration and write one log.
#
#   tools/run_baseline_probe.sh <out-log> [env-mode]
#     env-mode: documented (default) | no-tolerant | no-probe
#
# Contract: exit 0 once a log was written AND the runner's own guest-cmdline line
# matched the baseline; exit 1 on any setup error or on that mismatch. The log
# path is echoed on stdout. The log is self-describing - runner, cwd, env-mode,
# the env actually exported, the cap - then the runner's own output, then
# `EXIT=<n>` holding the **runner's** status, not the status of head.
#
# Do NOT set BS_GUEST_ARGV: it is a boolean knob ('1' forwards argv[1..]), not a
# cmdline string, so setting it to the cmdline text is silently ignored and
# setting it to 1 would drop -forcePretendUserHasDX10Card. The documented cmdline
# is the runner's own default, and the post-run check measures it.
#
# Output is capped by construction at 16,000,000 bytes of runner output - above the
# 4,209,162 B documented baseline (build/p4_gfxlife.log) this harness reproduces
# whole, and above the 8 MB that a reproducing run can reach. When the cap cuts a
# run the log carries `[baseline-probe] TRUNCATED=1` plus a WARNING naming the cap,
# and EXIT= then holds the runner status the cap caused (141 = SIGPIPE, not a
# guest signal).
#
# Every arm also exports BS_FRAME_DUMP with the two ticks the documented baseline
# shows black (Ruling 7), so the frames are comparable run to run; the header
# echoes that value rather than leaving it implied.
#
# The watchdog defaults to 60 s, not 30: the dumps are at ticks 1200/2400 and a
# run that dies before 2400 produces only half the frame pair. Override with
# BS_BASELINE_ALARM=<seconds>; the header echoes the effective value.
#
# Reproduces the configuration recorded at build/p4_gfxlife.log:6 (ROUND-3/4 in
# docs/AGENTS.md) so the 2026-12-10/11 zeros can be re-tested against it.
# Plan: docs/superpowers/plans/2026-12-11-config-baseline-retest.md (Task 1).
#
# Deliberately no `set -e`: a crash is a sample, not a setup error - the status
# is captured into EXIT= instead of aborting the harness.
set -u

BODY_CAP_BYTES=16000000
DEFAULT_ALARM_SECONDS=60
# Effective watchdog: the runner reads X86_ALARM, and the header echoes this same
# value, so the log states the runtime it was given rather than 30 s by habit.
ALARM_SECONDS="${BS_BASELINE_ALARM:-$DEFAULT_ALARM_SECONDS}"
# The ticks build/p4_gfxlife.log records as black (var=0.00). Exported as
# BS_FRAME_DUMP and echoed in the log header from this one value.
FRAME_DUMP_TICKS="1200,2400"
# Composed by the runner itself from its own default (x86_trap.c: "[runner] guest
# cmdline: %ls") - the cmdline build/p4_gfxlife.log:6 recorded. Measured after the
# run, never asserted by setting an env var (see the BS_GUEST_ARGV note above).
EXPECTED_GUEST_CMDLINE='[runner] guest cmdline: BioShock3 -forcePretendUserHasDX10Card'

# A set CDPATH makes `cd` print the directory to stdout, which would corrupt the
# one-line stdout contract below and the SCRIPT_DIR resolution.
unset CDPATH

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

DEFAULT_RUNNER="$REPO_ROOT/build/x86_trap_runner"
# docs/AGENTS.md §1: the runner must start with cwd = the Steam GameData tree.
DEFAULT_GAMEDATA="${HOME:-}/Library/Application Support/Steam/steamapps/common/BioShock Infinite/BioShock3.app/Contents/GameData"

usage() {
  printf 'usage: tools/run_baseline_probe.sh <out-log> [env-mode]\n' >&2
  printf '       env-mode: documented (default) | no-tolerant | no-probe\n' >&2
}

fail() {
  printf 'ERROR: %s\n' "$*" >&2
  exit 1
}

if [ "$#" -lt 1 ] || [ -z "${1:-}" ]; then
  usage
  fail "missing <out-log> argument"
fi

OUT_LOG_ARGUMENT="$1"
ENV_MODE="${2:-documented}"

# An arm sets exactly the variables it names; the others are unset before the run
# so an ambient BS_CONFIG_TOLERANT/BS_GFX_PROBE cannot make two arms identical.
# (Three identical arms would answer the plan's question with a false negative.)
case "$ENV_MODE" in
  documented)  CONFIG_TOLERANT=1; GFX_PROBE=1 ;;
  no-tolerant) CONFIG_TOLERANT=0; GFX_PROBE=1 ;;
  no-probe)    CONFIG_TOLERANT=1; GFX_PROBE=0 ;;
  *) usage; fail "unknown env-mode: $ENV_MODE" ;;
esac

RUNNER="${BS_BASELINE_RUNNER:-$DEFAULT_RUNNER}"
GAMEDATA="${BS_BASELINE_GAMEDATA:-$DEFAULT_GAMEDATA}"

[ -f "$RUNNER" ] || fail "runner not found: $RUNNER"
[ -x "$RUNNER" ] || fail "runner not executable: $RUNNER"
[ -d "$GAMEDATA" ] || fail "gamedata not found: $GAMEDATA (override with BS_BASELINE_GAMEDATA)"

# Absolutise before the cd: a relative out-log would otherwise be created inside
# the game install, which must never be written to.
case "$OUT_LOG_ARGUMENT" in
  /*) OUT_LOG="$OUT_LOG_ARGUMENT" ;;
  *)  OUT_LOG="$PWD/$OUT_LOG_ARGUMENT" ;;
esac
OUT_LOG_DIR="$(dirname "$OUT_LOG")"
[ -d "$OUT_LOG_DIR" ] || mkdir -p "$OUT_LOG_DIR" || fail "cannot create log directory: $OUT_LOG_DIR"
: > "$OUT_LOG" || fail "cannot write log: $OUT_LOG"

shown() {
  if [ "$1" = 1 ]; then printf '1'; else printf '<unset>'; fi
}

{
  printf '[baseline-probe] start %s\n' "$(date '+%Y-%m-%dT%H:%M:%S%z')"
  printf '[baseline-probe] runner -> %s\n' "$RUNNER"
  printf '[runner] cwd -> %s\n' "$GAMEDATA"
  printf '[baseline-probe] env-mode -> %s\n' "$ENV_MODE"
  printf '[baseline-probe] env -> BS_CONFIG_TOLERANT=%s BS_GFX_PROBE=%s (BS_GUEST_ARGV/BS_ARGS/BS_START_MAP unset: the runner default is the documented cmdline)\n' \
    "$(shown "$CONFIG_TOLERANT")" "$(shown "$GFX_PROBE")"
  printf '[baseline-probe] alarm -> %ss\n' "$ALARM_SECONDS"
  printf '[baseline-probe] frames -> %s\n' "$FRAME_DUMP_TICKS"
  printf '[baseline-probe] cap -> head -c %s bytes\n' "$BODY_CAP_BYTES"
} >> "$OUT_LOG"
HEADER_BYTES="$(wc -c < "$OUT_LOG" | tr -d '[:space:]')"

unset BS_CONFIG_TOLERANT BS_GFX_PROBE
if [ "$CONFIG_TOLERANT" = 1 ]; then export BS_CONFIG_TOLERANT=1; fi
if [ "$GFX_PROBE" = 1 ]; then export BS_GFX_PROBE=1; fi
# All three would override the cmdline the baseline recorded: BS_GUEST_ARGV ('1'
# forwards argv[1..]) and BS_ARGS / BS_START_MAP (which take precedence over the
# default at x86_trap.c:356-382). Unset, so the documented default is what runs
# rather than whatever the caller's shell carries.
unset BS_GUEST_ARGV BS_ARGS BS_START_MAP
export X86_ALARM="$ALARM_SECONDS"
export BS_FRAME_DUMP="$FRAME_DUMP_TICKS"

cd "$GAMEDATA" || fail "cannot enter gamedata cwd: $GAMEDATA"

"$RUNNER" 2>&1 | head -c "$BODY_CAP_BYTES" >> "$OUT_LOG"
RUNNER_STATUS="${PIPESTATUS[0]}"

# A cap that cuts mid-line, and any runner killed mid-write (SIGSEGV, SIGBUS), leave
# the log without a trailing newline. The trailer below must start at column 1 or
# ^\[baseline-probe\] TRUNCATED=1 and ^EXIT= stop being greppable - exactly on the
# runs they matter for. `tail -c 1` strips a newline, so non-empty means "missing".
if [ -s "$OUT_LOG" ] && [ -n "$(tail -c 1 "$OUT_LOG")" ]; then
  printf '\n' >> "$OUT_LOG"
fi

BODY_BYTES="$(( $(wc -c < "$OUT_LOG" | tr -d '[:space:]') - HEADER_BYTES ))"
if [ "$BODY_BYTES" -ge "$BODY_CAP_BYTES" ]; then
  printf '[baseline-probe] TRUNCATED=1\n' >> "$OUT_LOG"
  printf '[baseline-probe] WARNING runner output hit the %s-byte cap: the log tail (and any probe line after it) is missing. EXIT= below is the RUNNER status; 141 means the cap killed it with SIGPIPE, not a guest signal.\n' "$BODY_CAP_BYTES" >> "$OUT_LOG"
  printf 'WARNING: %s hit the %s-byte cap; the runner log tail is missing (log carries TRUNCATED=1)\n' "$OUT_LOG" "$BODY_CAP_BYTES" >&2
fi

printf 'EXIT=%s\n' "$RUNNER_STATUS" >> "$OUT_LOG"

# "The cmdline matches the baseline" is a measurement, not an assumption: the
# runner prints the wide string it put in guest memory, so a changed default, a
# stray BS_ARGS/BS_START_MAP, or a runner that died before composing its cmdline
# all fail here instead of quietly yielding a different arm.
if ! grep -qxF "$EXPECTED_GUEST_CMDLINE" "$OUT_LOG"; then
  printf 'ERROR: guest cmdline mismatch: no line "%s"\n' "$EXPECTED_GUEST_CMDLINE" >&2
  observed="$(grep -m1 -F '[runner] guest cmdline: ' "$OUT_LOG" || true)"
  if [ -n "$observed" ]; then
    printf 'ERROR: the runner composed: %s\n' "$observed" >&2
  else
    printf 'ERROR: the runner printed no [runner] guest cmdline: line at all (it never got that far)\n' >&2
  fi
  printf 'ERROR: log kept for diagnosis: %s\n' "$OUT_LOG" >&2
  exit 1
fi

printf '%s\n' "$OUT_LOG"
exit 0
