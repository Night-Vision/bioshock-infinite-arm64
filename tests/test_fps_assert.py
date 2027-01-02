#!/usr/bin/env python3
"""Unit tests for fps_assert (stdlib only).

Run with: python3 tests/test_fps_assert.py [-v]
"""
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from fps_assert import metrics, parse_swaps  # noqa: E402


class TestFpsAssert(unittest.TestCase):
    def test_synthetic_log_metrics(self):
        lines = []
        # Five warm-up swaps, one second apart; then ten swaps at 33.333 ms.
        for tick in range(5):
            lines.append("[gl-frame] tick=%d t=%.6f path=/tmp/warmup.ppm" % (tick, float(tick)))
        for index in range(10):
            tick = 5 + index
            seconds = 4.0 + (index + 1) / 30.0
            lines.append("[gl-frame] tick=%d t=%.6f path=/tmp/steady.ppm" % (tick, seconds))
        with tempfile.NamedTemporaryFile("w", suffix=".log", delete=False) as handle:
            handle.write("\n".join(lines) + "\n")
            path = handle.name
        try:
            swaps = parse_swaps(path)
            self.assertEqual(len(swaps), 15)
            result = metrics(swaps, skip_first=5)
            self.assertAlmostEqual(result["fps_p50"], 30.0, delta=0.5)
            self.assertEqual(result["frames_measured"], 10)
            self.assertAlmostEqual(result["worst_frame_ms"], 1000.0 / 30.0, delta=0.5)
        finally:
            Path(path).unlink(missing_ok=True)

    def test_sampled_tick_log_metrics(self):
        # [mv#] sec=... tick=... is the timestamped swap sample emitted once per
        # wall second by the shipped runner; 30 ticks/second means 30 fps.
        lines = [
            "[mv#] sec=100 menu_def=0x0 tick=0",
            "[mv#] sec=101 menu_def=0x0 tick=30",
            "[mv#] sec=102 menu_def=0x0 tick=60",
        ]
        with tempfile.NamedTemporaryFile("w", suffix=".log", delete=False) as handle:
            handle.write("\n".join(lines) + "\n")
            path = handle.name
        try:
            swaps = parse_swaps(path)
            self.assertEqual(len(swaps), 61)
            self.assertEqual([tick for tick, _ in swaps[-3:]], [58, 59, 60])
            result = metrics(swaps, skip_first=0)
            self.assertAlmostEqual(result["fps_p50"], 30.0, delta=0.01)
            self.assertEqual(result["frames_measured"], 60)
        finally:
            Path(path).unlink(missing_ok=True)


if __name__ == "__main__":
    unittest.main()
