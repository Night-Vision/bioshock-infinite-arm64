#!/usr/bin/env python3
"""Frame-rate metrics from runner logs (Python 3 standard library only).

Two timestamp sources are supported:

* Explicit per-swap lines carrying both tick=<int> and t=<seconds>
  (synthetic logs and any future runner that logs a monotonic swap time).
* The shipped runner's once-per-wall-second [mv#] sec=<int> ... tick=<int>
  samples. tick is g_bs_tick_count (one increment per engine tick / swap);
  consecutive samples are interpolated uniformly to recover one timestamp per
  swap. The interpolation is 1-second-resolution, which is stated in the
  artifact that uses these metrics.

fps_p50 / fps_p05 are percentiles of per-frame fps = 1 / frame interval;
worst_frame_ms is the largest interval; frames_measured counts the swaps
remaining after warm-up, each measured against its immediate predecessor.
"""
import argparse
import json
import re
import sys

SAMPLE_RE = re.compile(r"\[mv#\]\s+sec=(\d+)\b.*\btick=(\d+)\b")
EXPLICIT_TICK_RE = re.compile(r"\btick=(\d+)\b")
EXPLICIT_TIME_RE = re.compile(r"\b(?:t|ts|time)=(\d+(?:\.\d+)?)\b")


def _from_samples(samples):
    """Turn (second, tick) snapshots into (tick, seconds) swap timestamps."""
    swaps = [(samples[0][1], float(samples[0][0]))]
    for (sec, tick), (prev_sec, prev_tick) in zip(samples[1:], samples):
        if tick < prev_tick:
            raise ValueError("non-monotonic tick in [mv#] samples: %d -> %d" % (prev_tick, tick))
        delta_ticks = tick - prev_tick
        delta_sec = sec - prev_sec
        if delta_ticks == 0:
            continue
        if delta_sec <= 0:
            raise ValueError("non-increasing sec in [mv#] samples: %d -> %d" % (prev_sec, sec))
        step = float(delta_sec) / float(delta_ticks)
        for offset in range(1, delta_ticks + 1):
            swaps.append((prev_tick + offset, prev_sec + offset * step))
    return swaps


def parse_swaps(path):
    """Return [(tick, seconds)] from a runner log at path, in log order."""
    samples = []
    explicit = []
    with open(path, "r", errors="replace", encoding="utf-8") as handle:
        for line in handle:
            sample = SAMPLE_RE.search(line)
            if sample:
                samples.append((int(sample.group(1)), int(sample.group(2))))
                continue
            tick = EXPLICIT_TICK_RE.search(line)
            seconds = EXPLICIT_TIME_RE.search(line)
            if tick and seconds:
                explicit.append((int(tick.group(1)), float(seconds.group(1))))
    if explicit:
        return explicit
    if not samples:
        raise ValueError("no timestamped swap samples found in %s" % path)
    return _from_samples(samples)


def _percentile(sorted_values, quantile):
    """Linear-interpolation percentile (numpy-free)."""
    if not sorted_values:
        raise ValueError("empty sample")
    position = (len(sorted_values) - 1) * quantile
    low = int(position)
    high = min(low + 1, len(sorted_values) - 1)
    fraction = position - low
    return sorted_values[low] * (1.0 - fraction) + sorted_values[high] * fraction


def metrics(swaps, skip_first=120):
    """Compute fps_p50, fps_p05, worst_frame_ms and frames_measured."""
    if skip_first < 0:
        raise ValueError("skip_first must be >= 0")
    if len(swaps) < 2:
        raise ValueError("need at least two swap timestamps")
    if any(swaps[i][1] <= swaps[i - 1][1] for i in range(1, len(swaps))):
        raise ValueError("swap timestamps are not strictly increasing")
    frame_ms = [(swaps[i][1] - swaps[i - 1][1]) * 1000.0
                for i in range(max(skip_first, 1), len(swaps))]
    if not frame_ms:
        raise ValueError("skip_first=%d removed all %d swaps" % (skip_first, len(swaps)))
    fps = sorted(1000.0 / duration for duration in frame_ms)
    return {
        "fps_p50": round(_percentile(fps, 0.50), 3),
        "fps_p05": round(_percentile(fps, 0.05), 3),
        "worst_frame_ms": round(max(frame_ms), 3),
        "frames_measured": len(frame_ms),
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("log", help="runner log containing timestamped swap samples")
    parser.add_argument("--skip-first", type=int, default=120,
                        help="discard this many warm-up swaps (default: 120)")
    parser.add_argument("--json", action="store_true", help="emit JSON instead of key=value lines")
    args = parser.parse_args(argv)
    try:
        result = metrics(parse_swaps(args.log), skip_first=args.skip_first)
    except (OSError, ValueError) as exc:
        print("fps_assert: %s" % exc, file=sys.stderr)
        return 2
    if args.json:
        print(json.dumps(result, sort_keys=True))
    else:
        for key in ("fps_p50", "fps_p05", "worst_frame_ms", "frames_measured"):
            print("%s=%s" % (key, result[key]))
    gate = result["fps_p50"] >= 30.0 and result["worst_frame_ms"] <= 250.0
    return 0 if gate else 1


if __name__ == "__main__":
    sys.exit(main())
