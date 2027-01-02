#!/usr/bin/env bash
# Periodic macOS `sample` profiler for x86_trap_runner.
# Usage:
#   ./tools/perf_watch.sh                # auto-attaches to running x86_trap_runner
#   ./tools/perf_watch.sh <pid>          # attaches to specific PID
# Env knobs (all optional):
#   INTERVAL=60   seconds between capture starts (default 60)
#   DURATION=10   seconds per `sample` burst (default 10)
#   OUT_DIR=build directory for timestamped sample files (default build)
#   FLAMEGRAPH=1  generate interactive SVG + folded stacks at exit (default OFF)

set -euo pipefail

INTERVAL="${INTERVAL:-60}"
DURATION="${DURATION:-10}"
OUT_DIR="${OUT_DIR:-build}"
mkdir -p "$OUT_DIR"

PID="${1:-}"
if [ -z "$PID" ]; then
    echo "[perf_watch] waiting for x86_trap_runner..."
    while [ -z "$PID" ]; do
        PID="$(pgrep -n x86_trap_runner || true)"
        [ -n "$PID" ] || sleep 1
    done
fi

echo "[perf_watch] attached to pid=$PID (burst=${DURATION}s every ${INTERVAL}s -> ${OUT_DIR}/perf_watch_*.txt)"

SESSION_STAMP="$(date +%Y%m%d_%H%M%S)"
CAPTURED_FILES=()
SEQ=0
while kill -0 "$PID" 2>/dev/null; do
    START_TS="$(date +%s)"
    STAMP="$(date +%Y%m%d_%H%M%S)"
    OUT_FILE="${OUT_DIR}/perf_watch_${STAMP}_${SEQ}.txt"
    echo "[perf_watch] #${SEQ} sampling pid=${PID} for ${DURATION}s -> ${OUT_FILE}"
    if ! sample "$PID" "$DURATION" 1 -file "$OUT_FILE" >/dev/null 2>&1; then
        echo "[perf_watch] sample exited (process likely terminated)"
        break
    fi
    CAPTURED_FILES+=("$OUT_FILE")
    # Compact 1-line summary of top non-wait self-time function
    python3 - "$OUT_FILE" "$SEQ" << 'PYEOF' || true
import re, sys
path, seq = sys.argv[1], sys.argv[2]
WAIT = {
    "__psynch_cvwait", "__workq_kernreturn", "mach_msg2_trap",
    "semaphore_wait_signal_trap", "semaphore_wait_trap", "__semwait_signal",
    "__psynch_mutexwait", "kevent_id", "kevent", "kevent64", "__select",
    "__ulock_wait", "start_wqthread", "swtch_pri", "poll", "read", "pread",
    "mach_msg_overwrite_trap", "mach_msg_trap", "bsdthread_ctl"
}
with open(path, "r", errors="replace") as f:
    lines = f.read().splitlines()
idx = next((i for i, l in enumerate(lines) if l.startswith("Sort by top of stack")), None)
if idx is not None:
    act = []
    tot = 0
    for l in lines[idx+1:]:
        if not l.strip() or l.startswith("Binary Images:"):
            break
        m = re.match(r"^\s+(.+?)\s+\(in ([^\)]+)\)\s+(\d+)\s*$", l)
        if not m:
            continue
        fn, cnt = m.group(1).strip(), int(m.group(3))
        if fn in WAIT:
            continue
        tot += cnt
        act.append((cnt, fn))
    top3 = ", ".join(f"{fn}({100.0*c/tot:.1f}%)" for c, fn in act[:3]) if tot else "idle"
    print(f"[perf_watch] #{seq} active_samples={tot} top3: {top3}")
PYEOF
    SEQ=$((SEQ + 1))
    ELAPSED=$(( $(date +%s) - START_TS ))
    SLEEP_FOR=$(( INTERVAL - ELAPSED ))
    if [ "$SLEEP_FOR" -gt 0 ]; then
        for _ in $(seq 1 "$SLEEP_FOR"); do
            kill -0 "$PID" 2>/dev/null || break 2
            sleep 1
        done
    fi
done

echo "[perf_watch] done (${SEQ} captures saved in ${OUT_DIR})"
if [ "${FLAMEGRAPH:-0}" = "1" ] && [ "${#CAPTURED_FILES[@]}" -gt 0 ]; then
    FG_OUT="${OUT_DIR}/flamegraph_${SESSION_STAMP}.svg"
    SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
    if python3 "${SCRIPT_DIR}/flamegraph.py" "${CAPTURED_FILES[@]}" -o "$FG_OUT"; then
        echo "[perf_watch] flamegraph -> ${FG_OUT}"
    fi
fi
