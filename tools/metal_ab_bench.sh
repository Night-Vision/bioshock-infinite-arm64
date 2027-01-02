#!/usr/bin/env bash
# One-command A/B benchmark & flame graph runner for BioShock Infinite ARM64.
#
# Usage:
#   ./tools/metal_ab_bench.sh
#   ALARM=0 ./tools/metal_ab_bench.sh
#   BS_BACKEND=gl ALARM=45 ./tools/metal_ab_bench.sh
#   BASELINE_JSON=build/metal_baseline_20261230.json \
#     BASELINE_FOLDED=build/flamegraph_20261230_221905.folded \
#     ./tools/metal_ab_bench.sh

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

BS_BACKEND="${BS_BACKEND:-metal}"
ALARM="${ALARM:-45}"
OUT_DIR="${OUT_DIR:-${REPO_ROOT}/build}"
STAMP="$(date +%Y%m%d_%H%M%S)"
PERF_LOG="${PERF_LOG:-/tmp/bs_${BS_BACKEND}_perf_${STAMP}.log}"
REPORT_JSON="${REPORT_JSON:-${OUT_DIR}/perf_report_${BS_BACKEND}_${STAMP}.json}"
BASELINE_JSON="${BASELINE_JSON:-}"
BASELINE_FOLDED="${BASELINE_FOLDED:-}"

if [ "$ALARM" -gt 0 ] 2>/dev/null; then
    DEFAULT_INTERVAL=15
else
    DEFAULT_INTERVAL=60
fi
INTERVAL="${INTERVAL:-$DEFAULT_INTERVAL}"
DURATION="${DURATION:-10}"

mkdir -p "$OUT_DIR"

MARKER_FILE="$(mktemp)"
cleanup() {
    rm -f "$MARKER_FILE"
    if [ -n "${WATCH_PID:-}" ] && kill -0 "$WATCH_PID" 2>/dev/null; then
        wait "$WATCH_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT

echo "[ab-bench] backend=${BS_BACKEND} alarm=${ALARM}s interval=${INTERVAL}s duration=${DURATION}s"
echo "[ab-bench] log=${PERF_LOG}"
echo "[ab-bench] report_json=${REPORT_JSON}"

FLAMEGRAPH="${FLAMEGRAPH:-1}"
if [ "$FLAMEGRAPH" != "0" ]; then
    FLAMEGRAPH=1 INTERVAL="$INTERVAL" DURATION="$DURATION" OUT_DIR="$OUT_DIR" \
        "${SCRIPT_DIR}/perf_watch.sh" &
    WATCH_PID=$!
fi

set +e
X86_ALARM="$ALARM" BS_BACKEND="$BS_BACKEND" BS_PERF_LOG=1 BS_GPU_PROF=1 \
    "${REPO_ROOT}/build/x86_trap_runner" 2>&1 | tee "$PERF_LOG"
RUNNER_RC=${PIPESTATUS[0]}
set -e

if [ "$BS_BACKEND" = "metal" ] && [ "$PERF_LOG" != "/tmp/bs_metal_perf.log" ]; then
    cp "$PERF_LOG" /tmp/bs_metal_perf.log 2>/dev/null || true
fi

if [ -n "${WATCH_PID:-}" ]; then
    echo "[ab-bench] runner exited rc=${RUNNER_RC}; waiting for perf_watch..."
    wait "$WATCH_PID" 2>/dev/null || true
    WATCH_PID=""
else
    echo "[ab-bench] runner exited rc=${RUNNER_RC}"
fi

NEW_FOLDED="$(find "$OUT_DIR" -maxdepth 1 -name 'flamegraph_*.folded' -newer "$MARKER_FILE" -print 2>/dev/null | sort | tail -n 1 || true)"

REPORT_ARGS=(--log "$PERF_LOG" --json "$REPORT_JSON")
if [ -n "$NEW_FOLDED" ] && [ -f "$NEW_FOLDED" ]; then
    REPORT_ARGS+=(--folded "$NEW_FOLDED")
fi
if [ -n "$BASELINE_JSON" ] && [ -f "$BASELINE_JSON" ]; then
    REPORT_ARGS+=(--compare-json "$BASELINE_JSON")
fi

python3 "${SCRIPT_DIR}/metal_perf_report.py" "${REPORT_ARGS[@]}"

if [ -n "$BASELINE_FOLDED" ] && [ -f "$BASELINE_FOLDED" ] && [ -n "$NEW_FOLDED" ] && [ -f "$NEW_FOLDED" ]; then
    DIFF_SVG="${OUT_DIR}/flamegraph_diff_${BS_BACKEND}_${STAMP}.svg"
    if python3 "${SCRIPT_DIR}/flamegraph.py" --folded --diff "$BASELINE_FOLDED" "$NEW_FOLDED" -o "$DIFF_SVG"; then
        echo "[ab-bench] differential flamegraph -> ${DIFF_SVG}"
    fi
fi
