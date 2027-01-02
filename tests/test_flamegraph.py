#!/usr/bin/env python3
"""Unit tests for tools/flamegraph.py (Slices 1 & 2)."""
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))
import flamegraph as fg  # noqa: E402

SYNTHETIC_SAMPLE_BEFORE = """\
Sampling process 12345 for 10 seconds with 1 millisecond of run time between samples
Call graph:
    100 Thread_1001: MainThread
    + 100 start  (in dyld) + 10  [0x1000]
    +   100 main  (in x86_trap_runner) + 20  [0x1010]
    +     100 x86_call  (in x86_trap_runner) + 40  [0x1020]
    +       60 x86_sub_0067e7a6  (in x86_trap_runner) + 100  [0x1030]
    +       ! 40 x86_call_slow  (in x86_trap_runner) + 64  [0x1040]
    +       ! : 30 thunk_glDrawArrays  (in x86_trap_runner) + 12  [0x1050]
    +       ! : | 10 glDrawArrays  (in GLEngine) + 8  [0x2000]
    +       ! 20 thunk_pthread_cond_timedwait  (in x86_trap_runner) + 10  [0x1060]
    +       !   20 __psynch_cvwait  (in libsystem_kernel.dylib) + 8  [0x3000]
    +       40 x86_sub_00863210  (in x86_trap_runner) + 50  [0x1070]
    50 Thread_1002: PxWorker3
    + 50 start_wqthread  (in libsystem_pthread.dylib) + 8  [0x4000]
    +   40 __psynch_cvwait  (in libsystem_kernel.dylib) + 8  [0x3000]
    +   10 x86_sub_00863210  (in x86_trap_runner) + 12  [0x1070]

Total number in stack (recursive counted multiple, when >=5):
"""

SYNTHETIC_SAMPLE_AFTER = """\
Call graph:
    100 Thread_1001: MainThread
    + 100 start  (in dyld) + 10  [0x1000]
    +   100 main  (in x86_trap_runner) + 20  [0x1010]
    +     100 x86_call  (in x86_trap_runner) + 40  [0x1020]
    +       60 x86_sub_0067e7a6  (in x86_trap_runner) + 100  [0x1030]
    +       ! 10 x86_call_slow  (in x86_trap_runner) + 64  [0x1040]
    +       ! : 10 thunk_glDrawArrays  (in x86_trap_runner) + 12  [0x1050]
    +       ! :   10 glDrawArrays  (in GLEngine) + 8  [0x2000]
    +       ! 50 thunk_pthread_cond_timedwait  (in x86_trap_runner) + 10  [0x1060]
    +       !   50 __psynch_cvwait  (in libsystem_kernel.dylib) + 8  [0x3000]
    +       40 x86_sub_00863210  (in x86_trap_runner) + 50  [0x1070]

Total number in stack (recursive counted multiple, when >=5):
"""

MOCK_SYMBOLS = """\
0067e7a6 T FEngineLoop::Tick(float)
00863210 t FRunnableThreadWin::Run()
"""


class TestFlameGraph(unittest.TestCase):
    def setUp(self) -> None:
        self.td = tempfile.TemporaryDirectory()
        self.tmp = Path(self.td.name)
        self.before_p = self.tmp / "before.txt"
        self.after_p = self.tmp / "after.txt"
        self.sym_p = self.tmp / "symbols_demangled.txt"
        self.before_p.write_text(SYNTHETIC_SAMPLE_BEFORE, encoding="utf-8")
        self.after_p.write_text(SYNTHETIC_SAMPLE_AFTER, encoding="utf-8")
        self.sym_p.write_text(MOCK_SYMBOLS, encoding="utf-8")

    def tearDown(self) -> None:
        self.td.cleanup()

    def test_self_count_conservation_active_vs_wall(self) -> None:
        # In BEFORE:
        # MainThread: x86_call_slow self=10, thunk_glDrawArrays self=20, glDrawArrays self=10,
        #             __psynch_cvwait self=20 (wait), x86_sub_00863210 self=40 => total=100, active=80
        # PxWorker3:  __psynch_cvwait self=40 (wait), x86_sub_00863210 self=10 => total=50, active=10
        # Combined: total=150, active=90
        stacks_act, kept_act, tot_act = fg.parse_sample_file(self.before_p, mode="active")
        self.assertEqual(tot_act, 150)
        self.assertEqual(kept_act, 90)
        self.assertEqual(sum(stacks_act.values()), 90)
        for st in stacks_act:
            self.assertNotIn(st[-1][0], fg.WAIT_FRAMES)

        stacks_wall, kept_wall, tot_wall = fg.parse_sample_file(self.before_p, mode="wall")
        self.assertEqual(tot_wall, 150)
        self.assertEqual(kept_wall, 150)
        self.assertEqual(sum(stacks_wall.values()), 150)

    def test_thread_filter_and_trampoline_collapse(self) -> None:
        stacks, kept, _ = fg.parse_sample_file(
            self.before_p, mode="active", thread_filter="pxworker3", collapse_trampolines=True
        )
        self.assertEqual(kept, 10)
        self.assertEqual(len(stacks), 1)

        stacks_c, kept_c, _ = fg.parse_sample_file(
            self.before_p, mode="active", thread_filter="MainThread", collapse_trampolines=True
        )
        self.assertEqual(kept_c, 80)
        for st in stacks_c:
            names = [fn for fn, _ in st]
            self.assertNotIn("x86_call", names)
            self.assertNotIn("x86_call_slow", names)

    def test_symbolization_and_subsystem_colors(self) -> None:
        st = fg.SymbolTable()
        self.assertEqual(st.load_symbols(self.sym_p), 2)
        short, full = st.resolve("x86_sub_0067e7a6")
        self.assertEqual(short, "FEngineLoop::Tick [0067e7a6]")
        self.assertIn("FEngineLoop::Tick(float)", full)
        self.assertEqual(fg.classify_subsystem("x86_sub_0067e7a6", "x86_trap_runner"), "guest")
        self.assertEqual(fg.classify_subsystem("x86_call_slow", "x86_trap_runner"), "recomp")
        self.assertEqual(fg.classify_subsystem("glDrawArrays", "GLEngine"), "gpu")
        self.assertEqual(fg.classify_subsystem("thunk_pthread_cond_timedwait", "x86_trap_runner"), "shim")
        self.assertEqual(fg.classify_subsystem("__psynch_cvwait", "libsystem_kernel.dylib"), "kernel")

    def test_cli_svg_xml_and_diff_mode(self) -> None:
        out_svg = self.tmp / "out.svg"
        rc = fg.main([
            str(self.before_p),
            "-o", str(out_svg),
            "--symbols", str(self.sym_p),
            "--imports", "",
        ])
        self.assertEqual(rc, 0)
        self.assertTrue(out_svg.is_file())
        self.assertTrue(out_svg.with_suffix(".folded").is_file())

        svg_text = out_svg.read_text(encoding="utf-8")
        root = ET.fromstring(svg_text)
        self.assertTrue(root.tag.endswith("svg"))
        self.assertIn("FEngineLoop::Tick [0067e7a6]", svg_text)
        self.assertIn("zoomTo", svg_text)
        self.assertIn("runSearch", svg_text)
        self.assertIn("Call Stack Depth (frames)", svg_text)
        self.assertIn("Inclusive CPU Time Share (%)", svg_text)
        self.assertIn(">0%<", svg_text)
        self.assertIn(">50%<", svg_text)
        self.assertIn(">100%<", svg_text)

        # Differential mode: after has x86_sub_00863210 = 40/50 (80%) vs before 40/90 (44.4%) -> hotter (red),
        # and x86_call_slow = 10/50 (20%) vs before 40/90 (44.4%) -> cooler (blue).
        diff_svg = self.tmp / "diff.svg"
        rc_diff = fg.main([
            "--diff", str(self.before_p), str(self.after_p),
            "-o", str(diff_svg),
            "--symbols", str(self.sym_p),
            "--imports", "",
        ])
        self.assertEqual(rc_diff, 0)
        diff_text = diff_svg.read_text(encoding="utf-8")
        ET.fromstring(diff_text)
        self.assertIn("Hotter (regression)", diff_text)
        self.assertIn("Cooler (speedup)", diff_text)
        self.assertIn("pp)", diff_text)

    def test_memory_folded_bytes_and_pc_symbolization(self) -> None:
        folded_p = self.tmp / "arena_alloc.folded"
        folded_p.write_text(
            "x86_pc_0067e7c0;x86_pc_00863230 2097152\n"
            "x86_pc_0067e7c0 1048576\n",
            encoding="utf-8",
        )
        mem_svg = self.tmp / "mem.svg"
        rc = fg.main([
            "--folded", "--unit", "bytes",
            str(folded_p),
            "-o", str(mem_svg),
            "--symbols", str(self.sym_p),
            "--imports", "",
        ])
        self.assertEqual(rc, 0)
        svg_text = mem_svg.read_text(encoding="utf-8")
        ET.fromstring(svg_text)
        self.assertIn("Allocated Bytes Share (%)", svg_text)
        self.assertIn("FEngineLoop::Tick [0067e7a6]", svg_text)
        self.assertIn("FRunnableThreadWin::Run [00863210]", svg_text)
        self.assertIn("2.00 MB", svg_text)

    def test_diff_normalizes_ephemeral_thread_tids(self) -> None:
        # Cross-run captures always have different macOS Thread_<TID> numbers.
        after_new_tid = self.tmp / "after_new_tid.txt"
        after_new_tid.write_text(
            SYNTHETIC_SAMPLE_AFTER.replace("Thread_1001:", "Thread_9999:"),
            encoding="utf-8",
        )
        symtab = fg.SymbolTable()
        symtab.load_symbols(self.sym_p)
        base_st, base_kept, _ = fg.parse_sample_file(self.before_p, mode="active")
        after_st, after_kept, _ = fg.parse_sample_file(after_new_tid, mode="active")
        rects, _ = fg.build_layout(
            after_st, after_kept, symtab, min_pct=0.1,
            baseline_stacks=base_st, baseline_total=base_kept,
        )
        by_label = {r.label: r for r in rects}
        self.assertIn("Thread: MainThread", by_label)
        # x86_call_slow dropped from 40/90 (44.44%) to 10/50 (20.00%) -> cooler (< 0)
        self.assertLess(by_label["x86_call_slow"].delta_pct, -20.0)
        # FRunnableThreadWin::Run rose from 40/90 (44.44%) to 40/50 (80.00%) -> hotter (> 0)
        self.assertGreater(by_label["FRunnableThreadWin::Run [00863210]"].delta_pct, 30.0)


if __name__ == "__main__":
    unittest.main()
