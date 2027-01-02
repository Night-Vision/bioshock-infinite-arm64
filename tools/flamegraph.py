#!/usr/bin/env python3
"""
tools/flamegraph.py — macOS `sample` -> Folded Stacks + Interactive SVG Flame Graph.

Stdlib-only Brendan Gregg-style flame graph generator tailored to x86_trap_runner:
  - Parses macOS `sample` Call graph trees with exact self-count conservation
  - Filters idle/wait leaves by default (--mode active | wall)
  - Symbolizes x86_sub_XXXXXXXX from analysis/symbols_demangled.txt & import_stubs.txt
  - Colors frames by subsystem (guest, recomp, gpu, shim, kernel)
  - Supports differential flame graphs (--diff before.txt after.txt)
  - Emits both .folded and self-contained interactive .svg (zoom, search, hover %)
"""
from __future__ import annotations

import argparse
import bisect
import hashlib
import os
import re
import sys
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Tuple
from xml.sax.saxutils import escape as xml_escape

# Shared wait-set with tools/perf_watch.sh (idle/blocked leaf frames)
WAIT_FRAMES = frozenset({
    "__psynch_cvwait", "__workq_kernreturn", "mach_msg2_trap",
    "semaphore_wait_signal_trap", "semaphore_wait_trap", "__semwait_signal",
    "__psynch_mutexwait", "kevent_id", "kevent", "kevent64", "__select",
    "__ulock_wait", "start_wqthread", "swtch_pri", "poll", "read", "pread",
    "mach_msg_overwrite_trap", "mach_msg_trap", "bsdthread_ctl",
})

TRAMPOLINE_FRAMES = frozenset({"x86_call", "x86_call_slow"})

RE_CG_LINE = re.compile(r"^([ +!:|]+)(\d+)\s+(.*)$")
RE_FRAME_MOD = re.compile(r"^(.+?)\s+\(in\s+([^\)]+)\)")
RE_X86_SUB = re.compile(r"^x86_sub_([0-9a-fA-F]{8})$")
RE_X86_PC = re.compile(r"^x86_pc_([0-9a-fA-F]{8})$")
RE_THREAD_TID = re.compile(r"^Thread_\d+")
RE_SYM_LINE = re.compile(r"^([0-9a-fA-F]{8})\s+[tT]\s+(.+)$")
RE_IMP_LINE = re.compile(r"^0x([0-9a-fA-F]{8})\s+(.+)$")


def strip_balanced(text: str, open_ch: str, close_ch: str) -> str:
    """Remove balanced bracketed groups (e.g. C++ templates <...> or params (...))."""
    out: List[str] = []
    depth = 0
    for ch in text:
        if ch == open_ch:
            depth += 1
        elif ch == close_ch:
            if depth > 0:
                depth -= 1
        elif depth == 0:
            out.append(ch)
    return "".join(out)


def shorten_cpp_symbol(full_name: str, vma_hex: str) -> str:
    """Shorten verbose C++ demangled signatures to Class::Method [vma] for SVG boxes."""
    s = strip_balanced(full_name, "<", ">")
    s = strip_balanced(s, "(", ")")
    s = re.sub(r"\s+", " ", s).strip()
    # Drop trailing const / qualifiers and return type prefix if present
    s = re.sub(r"\s+const$", "", s)
    parts = s.split(" ")
    if len(parts) > 1 and "::" in parts[-1]:
        s = parts[-1]
    elif len(parts) > 1 and parts[-1] and not parts[-1].startswith("operator"):
        s = parts[-1]
    if len(s) > 48:
        s = s[:45] + "..."
    return f"{s} [{vma_hex}]"


class SymbolTable:
    """Maps 8-hex-digit guest VMAs to (short_label, full_demangled_name)."""

    def __init__(self) -> None:
        self.full: Dict[str, str] = {}
        self.short: Dict[str, str] = {}
        self.sorted_addrs: List[int] = []
        self.addr_to_vma: Dict[int, str] = {}

    def _rebuild_index(self) -> None:
        self.addr_to_vma = {int(v, 16): v for v in self.full}
        self.sorted_addrs = sorted(self.addr_to_vma)

    def load_symbols(self, path: Optional[Path]) -> int:
        if not path or not path.is_file():
            return 0
        loaded = 0
        with path.open("r", encoding="utf-8", errors="replace") as f:
            for line in f:
                m = RE_SYM_LINE.match(line.rstrip("\r\n"))
                if m:
                    vma = m.group(1).lower()
                    name = m.group(2).strip()
                    self.full[vma] = name
                    self.short[vma] = shorten_cpp_symbol(name, vma)
                    loaded += 1
        if loaded:
            self._rebuild_index()
        return loaded

    def load_imports(self, path: Optional[Path]) -> int:
        if not path or not path.is_file():
            return 0
        loaded = 0
        with path.open("r", encoding="utf-8", errors="replace") as f:
            for line in f:
                m = RE_IMP_LINE.match(line.rstrip("\r\n"))
                if m:
                    vma = m.group(1).lower()
                    if vma not in self.full:
                        name = m.group(2).strip()
                        self.full[vma] = name
                        self.short[vma] = f"{name} [{vma}]"
                        loaded += 1
        if loaded:
            self._rebuild_index()
        return loaded

    def resolve(self, fn_name: str) -> Tuple[str, str]:
        """Return (display_label, full_tooltip_name)."""
        m = RE_X86_SUB.match(fn_name)
        if m:
            vma = m.group(1).lower()
            if vma in self.short:
                return self.short[vma], f"{self.full[vma]} (x86_sub_{vma})"
            return fn_name, fn_name
        mpc = RE_X86_PC.match(fn_name)
        if mpc and self.sorted_addrs:
            pc = int(mpc.group(1), 16)
            idx = bisect.bisect_right(self.sorted_addrs, pc) - 1
            if idx >= 0:
                base = self.sorted_addrs[idx]
                if 0 <= (pc - base) < 0x10000:
                    vma = self.addr_to_vma[base]
                    off = pc - base
                    return self.short[vma], f"{self.full[vma]}+0x{off:x} (x86_pc_{mpc.group(1).lower()})"
        return fn_name, fn_name


@dataclass
class CGNode:
    indent: int
    count: int
    fn: str
    module: str
    children: List["CGNode"] = field(default_factory=list)


def parse_frame_rest(rest: str) -> Tuple[str, str]:
    """Extract (fn_name, module) from a macOS `sample` Call graph line body."""
    if rest.startswith("Thread_"):
        # e.g. "Thread_3205028: PxWorker3" or "Thread_12345   DispatchQueue_1: ..."
        return rest, "thread"
    m = RE_FRAME_MOD.match(rest)
    if m:
        return m.group(1).strip(), m.group(2).strip()
    # Fallback: strip trailing " + 123 [0x...]" if present
    fn = rest.split("  [")[0].split(" + ")[0].strip()
    return fn or rest, ""


def parse_sample_file(
    path: Path,
    mode: str = "active",
    thread_filter: Optional[str] = None,
    collapse_trampolines: bool = False,
) -> Tuple[Dict[Tuple[Tuple[str, str], ...], int], int, int]:
    """
    Parse one macOS `sample` file into folded stacks.
    Returns (stacks_dict, kept_samples, total_samples).
    Each stack key is a tuple of (fn_name, module) from thread root to leaf.
    """
    roots: List[CGNode] = []
    stack: List[CGNode] = []
    in_cg = False

    with path.open("r", encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = raw.rstrip("\r\n")
            if not in_cg:
                if line.startswith("Call graph:"):
                    in_cg = True
                continue
            if line.startswith("Total number in stack"):
                in_cg = False
                stack.clear()
                continue
            if not line.strip():
                continue
            m = RE_CG_LINE.match(line)
            if not m:
                continue
            indent = len(m.group(1))
            count = int(m.group(2))
            fn, mod = parse_frame_rest(m.group(3).strip())
            node = CGNode(indent=indent, count=count, fn=fn, module=mod)
            while stack and stack[-1].indent >= indent:
                stack.pop()
            if stack:
                stack[-1].children.append(node)
            else:
                roots.append(node)
            stack.append(node)

    folded: Dict[Tuple[Tuple[str, str], ...], int] = defaultdict(int)
    kept = 0
    total = 0
    tf_lower = thread_filter.lower() if thread_filter else None

    def walk(node: CGNode, path_frames: List[Tuple[str, str]]) -> None:
        nonlocal kept, total
        cur = path_frames + [(node.fn, node.module)]
        child_sum = sum(c.count for c in node.children)
        self_cnt = node.count - child_sum
        if self_cnt > 0:
            total += self_cnt
            is_wait = node.fn in WAIT_FRAMES
            if mode == "wall" or not is_wait:
                out_frames = cur
                if collapse_trampolines:
                    out_frames = [fr for fr in cur if fr[0] not in TRAMPOLINE_FRAMES]
                    if not out_frames:
                        out_frames = cur[-1:]
                folded[tuple(out_frames)] += self_cnt
                kept += self_cnt
        for child in node.children:
            walk(child, cur)

    for r in roots:
        if tf_lower and tf_lower not in r.fn.lower():
            continue
        walk(r, [])

    return folded, kept, total


def parse_folded_file(
    path: Path,
    mode: str = "active",
    thread_filter: Optional[str] = None,
    collapse_trampolines: bool = False,
) -> Tuple[Dict[Tuple[Tuple[str, str], ...], int], int, int]:
    """Parse standard Brendan Gregg `a;b;c count` folded file."""
    folded: Dict[Tuple[Tuple[str, str], ...], int] = defaultdict(int)
    kept = 0
    total = 0
    tf_lower = thread_filter.lower() if thread_filter else None
    with path.open("r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.rsplit(" ", 1)
            if len(parts) != 2 or not parts[1].isdigit():
                continue
            cnt = int(parts[1])
            frames = [(fr, "") for fr in parts[0].split(";") if fr]
            if not frames:
                continue
            if tf_lower and tf_lower not in frames[0][0].lower():
                continue
            total += cnt
            if mode == "active" and frames[-1][0] in WAIT_FRAMES:
                continue
            if collapse_trampolines:
                frames = [fr for fr in frames if fr[0] not in TRAMPOLINE_FRAMES] or frames[-1:]
            folded[tuple(frames)] += cnt
            kept += cnt
    return folded, kept, total


def classify_subsystem(fn: str, module: str) -> str:
    """Classify a frame into one of the 5 port layers for color attribution."""
    if RE_X86_SUB.match(fn) or RE_X86_PC.match(fn):
        return "guest"
    if (
        fn.startswith(("x86_call", "x86_thunk_", "bs_arena_", "recomp_", "bs_x86_", "bs_handle_"))
        or fn in TRAMPOLINE_FRAMES
    ):
        return "recomp"
    mod_l = module.lower()
    if (
        fn.startswith((
            "thunk_gl", "bs_gl_", "gl", "CGL",
            "mtl_gl", "bs_gfx_", "prepare_draw", "ensure_render_encoder",
            "get_or_build_pso", "ring_upload", "glslang", "spirv_cross",
        ))
        or any(k in mod_l for k in ("glengine", "agx", "iokit", "libgl", "opengl", "metal", "gpu", "glslang", "spirv"))
    ):
        return "gpu"
    if (
        fn.startswith(("thunk_", "gen_", "SDL_", "bs_audio_", "bs_bink_", "bs_steam_"))
        or any(k in mod_l for k in ("sdl2", "audiotoolbox", "coreaudio", "libav", "libsw", "corefoundation", "steam_api", "appkit", "coregraphics"))
    ):
        return "shim"
    if any(k in mod_l for k in ("libsystem_kernel", "libsystem_pthread", "libsystem_platform", "libsystem_c", "dyld")):
        return "kernel"
    return "other"


def subsystem_color(subsystem: str, name: str) -> str:
    """Return deterministic RGB fill string for a subsystem and symbol name."""
    h = int(hashlib.md5(name.encode("utf-8", errors="ignore")).hexdigest()[:6], 16)
    v1 = (h & 0xFF) / 255.0
    v2 = ((h >> 8) & 0xFF) / 255.0
    if subsystem == "guest":      # Orange / Red
        r = int(225 + 30 * v1)
        g = int(95 + 65 * v2)
        b = int(40 + 35 * v1)
    elif subsystem == "recomp":   # Gold / Yellow
        r = int(230 + 25 * v1)
        g = int(185 + 45 * v2)
        b = int(50 + 45 * v1)
    elif subsystem == "gpu":      # Blue
        r = int(75 + 45 * v1)
        g = int(150 + 55 * v2)
        b = int(215 + 35 * v1)
    elif subsystem == "shim":     # Green
        r = int(90 + 55 * v1)
        g = int(185 + 45 * v2)
        b = int(100 + 45 * v1)
    elif subsystem == "kernel":   # Purple
        r = int(155 + 40 * v1)
        g = int(125 + 45 * v2)
        b = int(215 + 30 * v1)
    else:                         # Neutral warm gray
        r = int(195 + 25 * v1)
        g = int(195 + 25 * v2)
        b = int(190 + 25 * v1)
    return f"rgb({r},{g},{b})"


def diff_color(delta_pct: float, scale_pct: float = 10.0) -> str:
    """Brendan Gregg differential palette: red = hotter (+), blue = cooler (-)."""
    if abs(delta_pct) < 0.05:
        return "rgb(242,242,242)"
    t = min(1.0, abs(delta_pct) / max(0.5, scale_pct))
    if delta_pct > 0:
        # White -> Red
        r = 250
        g = int(235 - 165 * t)
        b = int(235 - 175 * t)
    else:
        # White -> Blue
        r = int(235 - 175 * t)
        g = int(235 - 125 * t)
        b = 250
    return f"rgb({r},{g},{b})"


@dataclass
class FrameRect:
    level: int
    x_start: float
    x_width: float
    label: str
    tooltip: str
    color: str
    subsystem: str
    samples: int
    pct: float
    delta_pct: Optional[float] = None


def format_qty(val: int, unit: str) -> str:
    if unit == "bytes":
        if val >= 1024 ** 3:
            return f"{val / (1024 ** 3):.2f} GB"
        if val >= 1024 ** 2:
            return f"{val / (1024 ** 2):.2f} MB"
        if val >= 1024:
            return f"{val / 1024:.1f} KB"
        return f"{val} B"
    return f"{val:,} samples"


def build_layout(
    stacks: Dict[Tuple[Tuple[str, str], ...], int],
    total_samples: int,
    symtab: SymbolTable,
    min_pct: float = 0.1,
    baseline_stacks: Optional[Dict[Tuple[Tuple[str, str], ...], int]] = None,
    baseline_total: int = 0,
    unit: str = "samples",
) -> Tuple[List[FrameRect], int]:
    """
    Build merged bottom-up flame graph rectangles from folded stacks.
    In diff mode (baseline_stacks provided), compute per-stack-prefix delta_pct.
    """
    if total_samples <= 0:
        return [], 1

    is_diff = baseline_stacks is not None

    # Resolve frames once so identical symbolized frames merge cleanly
    def resolve_stack(raw_stack: Tuple[Tuple[str, str], ...]) -> Tuple[Tuple[str, str, str], ...]:
        out: List[Tuple[str, str, str]] = []
        for fn, mod in raw_stack:
            if is_diff and fn.startswith("Thread_"):
                fn = RE_THREAD_TID.sub("Thread", fn)
            short, full = symtab.resolve(fn)
            sub = classify_subsystem(fn, mod)
            out.append((short, full, sub))
        return tuple(out)

    resolved: Dict[Tuple[Tuple[str, str, str], ...], int] = defaultdict(int)
    for st, cnt in stacks.items():
        resolved[resolve_stack(st)] += cnt

    # Precompute inclusive baseline % per (level, prefix_labels) if diff mode
    base_prefix_pct: Dict[Tuple[str, ...], float] = defaultdict(float)
    if baseline_stacks is not None and baseline_total > 0:
        for st, cnt in baseline_stacks.items():
            rst = resolve_stack(st)
            prefix: Tuple[str, ...] = ()
            pct_add = 100.0 * cnt / baseline_total
            for short, _, _ in rst:
                prefix = prefix + (short,)
                base_prefix_pct[prefix] += pct_add

    # Sort stacks lexicographically by display labels for canonical flame merging
    sorted_items = sorted(resolved.items(), key=lambda kv: tuple(fr[0] for fr in kv[0]))

    # Active open frames per level: level -> (label, full, sub, x0, samples, prefix_tuple)
    open_frames: Dict[int, List] = {}
    rects: List[FrameRect] = []
    max_level = 0

    def flush_from(start_level: int, cur_x: float) -> None:
        for lv in sorted([k for k in open_frames if k >= start_level], reverse=True):
            label, full, sub, x0, smps, prefix = open_frames.pop(lv)
            pct = 100.0 * smps / total_samples
            if pct < min_pct:
                continue
            qty = format_qty(smps, unit)
            if is_diff:
                b_pct = base_prefix_pct.get(prefix, 0.0)
                delta = pct - b_pct
                col = diff_color(delta)
                tip = f"{full} ({qty}, {pct:.2f}% vs {b_pct:.2f}%, {delta:+.2f}pp)"
                rects.append(FrameRect(lv, x0, cur_x - x0, label, tip, col, sub, smps, pct, delta))
            else:
                col = subsystem_color(sub, label)
                tip = f"{full} ({qty}, {pct:.2f}%, {sub})"
                rects.append(FrameRect(lv, x0, cur_x - x0, label, tip, col, sub, smps, pct, None))

    cur_x = 0.0
    for rst, cnt in sorted_items:
        w = cnt / total_samples
        # Find first diverging level
        div = 1
        for i, (short, _, _) in enumerate(rst, start=1):
            if i in open_frames and open_frames[i][0] == short:
                div = i + 1
            else:
                break
        flush_from(div, cur_x)
        # Update continuing frames
        for i in range(1, div):
            open_frames[i][4] += cnt
        # Open new frames
        prefix: Tuple[str, ...] = tuple(rst[j][0] for j in range(div - 1))
        for i in range(div, len(rst) + 1):
            short, full, sub = rst[i - 1]
            prefix = prefix + (short,)
            open_frames[i] = [short, full, sub, cur_x, cnt, prefix]
            if i > max_level:
                max_level = i
        cur_x += w

    flush_from(1, cur_x)

    # Root "all" bar at level 0
    tot_qty = format_qty(total_samples, unit)
    base_qty = format_qty(baseline_total, unit)
    root_tip = (
        f"all ({tot_qty}, 100.00%; baseline={base_qty})"
        if is_diff
        else f"all ({tot_qty}, 100.00%)"
    )
    rects.append(FrameRect(0, 0.0, 1.0, "all", root_tip, "rgb(230,230,230)", "other", total_samples, 100.0, 0.0 if is_diff else None))
    return rects, max_level + 1


SVG_SCRIPT = r"""<![CDATA[
(function() {
  var svg = document.documentElement;
  var details = document.getElementById("details");
  var matchedEl = document.getElementById("matched");
  var resetBtn = document.getElementById("resetBtn");
  var searchBtn = document.getElementById("searchBtn");
  var plotX = parseFloat(svg.getAttribute("data-plot-x")) || 58;
  var plotW = parseFloat(svg.getAttribute("data-plot-w")) || 1326;
  var frames = Array.prototype.slice.call(document.querySelectorAll("g.f"));
  var xticks = Array.prototype.slice.call(document.querySelectorAll("text.xtick"));

  function updateXTicks(startFrac, spanFrac) {
    for (var i = 0; i < xticks.length; i++) {
      var frac = parseFloat(xticks[i].getAttribute("data-frac")) || 0;
      var pct = (startFrac + frac * spanFrac) * 100.0;
      xticks[i].textContent = (spanFrac < 0.2 ? pct.toFixed(1) : Math.round(pct)) + "%";
    }
  }

  function updateLabel(g, pxW) {
    var txt = g.querySelector("text");
    if (!txt) return;
    var full = g.getAttribute("data-label") || "";
    var maxChars = Math.floor((pxW - 6) / 6.2);
    if (maxChars < 3) {
      txt.textContent = "";
    } else if (full.length <= maxChars) {
      txt.textContent = full;
    } else {
      txt.textContent = full.slice(0, maxChars - 2) + "..";
    }
  }

  function zoomTo(target) {
    var zx = parseFloat(target.getAttribute("data-x"));
    var zw = parseFloat(target.getAttribute("data-w"));
    var zlvl = parseInt(target.getAttribute("data-lvl"), 10);
    if (!zw || zw <= 0) return;
    for (var i = 0; i < frames.length; i++) {
      var g = frames[i];
      var fx = parseFloat(g.getAttribute("data-x"));
      var fw = parseFloat(g.getAttribute("data-w"));
      var flvl = parseInt(g.getAttribute("data-lvl"), 10);
      var rect = g.querySelector("rect");
      var txt = g.querySelector("text");
      if (fx + fw <= zx + 1e-9 || fx >= zx + zw - 1e-9) {
        g.style.display = "none";
        continue;
      }
      g.style.display = "";
      var nx = Math.max(0, (fx - zx) / zw);
      var nx2 = Math.min(1, (fx + fw - zx) / zw);
      var pxX = plotX + nx * plotW;
      var pxW = Math.max(0.5, (nx2 - nx) * plotW);
      rect.setAttribute("x", pxX.toFixed(2));
      rect.setAttribute("width", pxW.toFixed(2));
      if (txt) txt.setAttribute("x", (pxX + 3).toFixed(2));
      updateLabel(g, pxW);
      g.style.opacity = (flvl < zlvl) ? "0.5" : "1.0";
    }
    updateXTicks(zx, zw);
    resetBtn.style.opacity = (zlvl > 0) ? "1.0" : "0.4";
  }

  function resetZoom() {
    for (var i = 0; i < frames.length; i++) {
      var g = frames[i];
      var fx = parseFloat(g.getAttribute("data-x"));
      var fw = parseFloat(g.getAttribute("data-w"));
      var rect = g.querySelector("rect");
      var txt = g.querySelector("text");
      g.style.display = "";
      g.style.opacity = "1.0";
      var pxX = plotX + fx * plotW;
      var pxW = Math.max(0.5, fw * plotW);
      rect.setAttribute("x", pxX.toFixed(2));
      rect.setAttribute("width", pxW.toFixed(2));
      if (txt) txt.setAttribute("x", (pxX + 3).toFixed(2));
      updateLabel(g, pxW);
    }
    updateXTicks(0.0, 1.0);
    resetBtn.style.opacity = "0.4";
  }

  function runSearch() {
    var term = window.prompt("Search regex (empty to clear):", "");
    if (term === null) return;
    if (!term) {
      for (var i = 0; i < frames.length; i++) {
        var r = frames[i].querySelector("rect");
        r.setAttribute("fill", frames[i].getAttribute("data-fill"));
      }
      matchedEl.textContent = "";
      return;
    }
    var re;
    try { re = new RegExp(term, "i"); } catch (e) { alert("Invalid regex: " + e); return; }
    var intervals = [];
    for (var j = 0; j < frames.length; j++) {
      var g = frames[j];
      var r = g.querySelector("rect");
      var tip = g.getAttribute("data-tip") || "";
      if (re.test(tip)) {
        r.setAttribute("fill", "rgb(230,0,230)");
        var fx = parseFloat(g.getAttribute("data-x"));
        var fw = parseFloat(g.getAttribute("data-w"));
        intervals.push([fx, fx + fw]);
      } else {
        r.setAttribute("fill", g.getAttribute("data-fill"));
      }
    }
    // Merge overlapping X intervals so matched % never double-counts nested matches
    intervals.sort(function(a, b) { return a[0] - b[0]; });
    var covered = 0, curS = -1, curE = -1;
    for (var k = 0; k < intervals.length; k++) {
      var s = intervals[k][0], e = intervals[k][1];
      if (s > curE) {
        if (curE > curS) covered += (curE - curS);
        curS = s; curE = e;
      } else if (e > curE) {
        curE = e;
      }
    }
    if (curE > curS) covered += (curE - curS);
    matchedEl.textContent = "Matched: " + (covered * 100.0).toFixed(2) + "%";
  }

  for (var i = 0; i < frames.length; i++) {
    (function(g) {
      g.addEventListener("click", function() { zoomTo(g); });
      g.addEventListener("mouseover", function() {
        details.textContent = g.getAttribute("data-tip") || "";
      });
      g.addEventListener("mouseout", function() {
        details.textContent = "Hover a frame for details; click to zoom.";
      });
    })(frames[i]);
  }
  resetBtn.addEventListener("click", resetZoom);
  searchBtn.addEventListener("click", runSearch);
  window.addEventListener("keydown", function(e) {
    if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === "f") {
      e.preventDefault();
      runSearch();
    } else if (e.key === "Escape") {
      resetZoom();
    }
  });
})();
]]>"""


def render_svg(
    rects: List[FrameRect],
    levels: int,
    title: str,
    subtitle: str,
    width: int = 1400,
    is_diff: bool = False,
    unit: str = "samples",
) -> str:
    """Render self-contained interactive SVG flame graph with X/Y axes and ticks."""
    frame_h = 16
    top_pad = 64
    bottom_pad = 64
    left_pad = 58
    right_pad = 16
    plot_x = left_pad
    plot_w = width - left_pad - right_pad
    height = top_pad + levels * frame_h + bottom_pad

    lines: List[str] = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        (
            f'<svg xmlns="http://www.w3.org/2000/svg" version="1.1" '
            f'width="{width}" height="{height}" viewBox="0 0 {width} {height}" '
            f'data-plot-x="{plot_x}" data-plot-w="{plot_w}">'
        ),
        "<defs><style type=\"text/css\">"
        "text { font-family: -apple-system, BlinkMacSystemFont, Menlo, monospace; font-size: 11px; fill: #1a1a1a; }"
        ".title { font-size: 16px; font-weight: 600; fill: #111; }"
        ".sub { font-size: 11px; fill: #555; }"
        ".axis-label { font-size: 11px; font-weight: 600; fill: #333; }"
        ".axis-tick { font-size: 10px; fill: #555; }"
        ".axis-line { stroke: #888; stroke-width: 1; }"
        ".btn { cursor: pointer; font-weight: 600; fill: #1a5fb4; }"
        "g.f { cursor: pointer; }"
        "g.f rect { stroke: rgba(255,255,255,0.45); stroke-width: 0.5; }"
        "g.f:hover rect { stroke: #000; stroke-width: 1; }"
        "</style></defs>",
        f'<rect x="0" y="0" width="{width}" height="{height}" fill="#fafafa"/>',
        f'<text class="title" x="{width // 2}" y="22" text-anchor="middle">{xml_escape(title)}</text>',
        f'<text class="sub" x="{width // 2}" y="38" text-anchor="middle">{xml_escape(subtitle)}</text>',
        f'<text id="resetBtn" class="btn" x="{plot_x}" y="22" opacity="0.4">Reset Zoom</text>',
        f'<text id="searchBtn" class="btn" x="{width - right_pad}" y="22" text-anchor="end">Search (Ctrl+F)</text>',
    ]

    # Legend bar
    if is_diff:
        legend = [
            ("rgb(90,130,250)", "Cooler (speedup)"),
            ("rgb(242,242,242)", "Unchanged"),
            ("rgb(250,95,85)", "Hotter (regression)"),
        ]
    else:
        legend = [
            ("rgb(240,125,55)", "Guest (x86_sub_*)"),
            ("rgb(245,210,70)", "Recomp / Dispatch"),
            ("rgb(95,175,235)", "GPU / GL / Metal"),
            ("rgb(115,205,120)", "OS / SDL2 / Audio"),
            ("rgb(175,145,230)", "Kernel / Pthread"),
        ]
    lx = plot_x
    for col, lbl in legend:
        lines.append(f'<rect x="{lx}" y="46" width="10" height="10" rx="2" fill="{col}" stroke="#999" stroke-width="0.5"/>')
        lines.append(f'<text class="sub" x="{lx + 14}" y="55">{xml_escape(lbl)}</text>')
        lx += 14 + len(lbl) * 6.8 + 14

    # Y-axis (Call Stack Depth in frames)
    base_y = height - bottom_pad
    axis_x = plot_x - 2
    lines.append(f'<line class="axis-line" x1="{axis_x}" y1="{top_pad}" x2="{axis_x}" y2="{base_y + 2}"/>')
    y_step = 1 if levels <= 12 else (5 if levels <= 60 else 10)
    y_ticks = list(range(0, levels, y_step))
    if levels > 1 and (levels - 1) - y_ticks[-1] >= max(1, y_step // 2):
        y_ticks.append(levels - 1)
    for lv in y_ticks:
        ty = base_y - (lv + 0.5) * frame_h
        lines.append(f'<line class="axis-line" x1="{axis_x - 4}" y1="{ty:.1f}" x2="{axis_x}" y2="{ty:.1f}"/>')
        lines.append(f'<text class="axis-tick" x="{axis_x - 7}" y="{ty + 3.5:.1f}" text-anchor="end">{lv}</text>')
    mid_y = top_pad + (base_y - top_pad) / 2.0
    lines.append(
        f'<text class="axis-label" transform="translate(15,{mid_y:.1f}) rotate(-90)" '
        'text-anchor="middle">Call Stack Depth (frames)</text>'
    )

    # Frame rectangles
    for r in rects:
        px_x = plot_x + r.x_start * plot_w
        px_w = max(0.5, r.x_width * plot_w)
        px_y = base_y - (r.level + 1) * frame_h
        max_chars = int((px_w - 6) / 6.2)
        if max_chars < 3:
            disp = ""
        elif len(r.label) <= max_chars:
            disp = r.label
        else:
            disp = r.label[: max_chars - 2] + ".."

        tip_esc = xml_escape(r.tooltip, {'"': "&quot;"})
        lbl_esc = xml_escape(r.label, {'"': "&quot;"})
        disp_esc = xml_escape(disp)
        lines.append(
            f'<g class="f" data-x="{r.x_start:.6f}" data-w="{r.x_width:.6f}" '
            f'data-lvl="{r.level}" data-fill="{r.color}" data-label="{lbl_esc}" data-tip="{tip_esc}">'
            f'<title>{tip_esc}</title>'
            f'<rect x="{px_x:.2f}" y="{px_y:.2f}" width="{px_w:.2f}" height="{frame_h - 1}" rx="1.5" fill="{r.color}"/>'
            f'<text x="{px_x + 3:.2f}" y="{px_y + frame_h - 4:.2f}">{disp_esc}</text>'
            f'</g>'
        )

    # X-axis (Inclusive CPU % ticks 0%..100%)
    axis_y = base_y + 2
    lines.append(f'<line class="axis-line" x1="{plot_x}" y1="{axis_y}" x2="{plot_x + plot_w}" y2="{axis_y}"/>')
    for pct_i in range(0, 101, 10):
        frac = pct_i / 100.0
        tx = plot_x + frac * plot_w
        anchor = "start" if pct_i == 0 else ("end" if pct_i == 100 else "middle")
        lines.append(f'<line class="axis-line" x1="{tx:.2f}" y1="{axis_y}" x2="{tx:.2f}" y2="{axis_y + 5}"/>')
        lines.append(
            f'<text class="axis-tick xtick" data-frac="{frac:.2f}" '
            f'x="{tx:.2f}" y="{axis_y + 16}" text-anchor="{anchor}">{pct_i}%</text>'
        )
    if unit == "bytes":
        x_label = (
            "Allocated Bytes Share (%) — Width = After Capture Share"
            if is_diff
            else "Allocated Bytes Share (%) — Width = Bytes"
        )
    else:
        x_label = (
            "Inclusive Time Share (%) — Width = After Capture Share"
            if is_diff
            else "Inclusive CPU Time Share (%) — Width = Sample Share"
        )
    lines.append(
        f'<text class="axis-label" x="{plot_x + plot_w / 2.0:.1f}" y="{axis_y + 32}" '
        f'text-anchor="middle">{xml_escape(x_label)}</text>'
    )

    # Bottom status bar
    lines.append(
        f'<text id="details" x="{plot_x}" y="{height - 10}">'
        'Hover a frame for details; click to zoom.</text>'
    )
    lines.append(
        f'<text id="matched" x="{width - right_pad}" y="{height - 10}" '
        'text-anchor="end" font-weight="600" fill="#a000a0"></text>'
    )
    lines.append(f"<script type=\"text/ecmascript\">{SVG_SCRIPT}</script>")
    lines.append("</svg>")
    return "\n".join(lines) + "\n"


def write_folded(
    path: Path,
    stacks: Dict[Tuple[Tuple[str, str], ...], int],
    symtab: SymbolTable,
) -> None:
    """Write standard Brendan Gregg folded stacks (a;b;c count)."""
    merged: Dict[str, int] = defaultdict(int)
    for st, cnt in stacks.items():
        key = ";".join(symtab.resolve(fn)[0] for fn, _ in st)
        merged[key] += cnt
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8") as f:
        for k, cnt in sorted(merged.items()):
            f.write(f"{k} {cnt}\n")


def load_inputs(
    paths: Iterable[Path],
    is_folded: bool,
    mode: str,
    thread_filter: Optional[str],
    collapse_trampolines: bool,
) -> Tuple[Dict[Tuple[Tuple[str, str], ...], int], int, int]:
    merged: Dict[Tuple[Tuple[str, str], ...], int] = defaultdict(int)
    total_kept = 0
    total_all = 0
    for p in paths:
        if is_folded:
            st, k, t = parse_folded_file(p, mode=mode, thread_filter=thread_filter, collapse_trampolines=collapse_trampolines)
        else:
            st, k, t = parse_sample_file(p, mode=mode, thread_filter=thread_filter, collapse_trampolines=collapse_trampolines)
        for key, cnt in st.items():
            merged[key] += cnt
        total_kept += k
        total_all += t
    return merged, total_kept, total_all


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        description="Generate interactive CPU/memory flame graphs from macOS `sample` captures."
    )
    ap.add_argument("inputs", nargs="*", help="One or more macOS `sample` .txt files (or .folded with --folded).")
    ap.add_argument("--diff", nargs=2, metavar=("BEFORE", "AFTER"), help="Differential flame graph comparing BEFORE vs AFTER captures.")
    ap.add_argument("-o", "--output", help="Output SVG path (default: build/flamegraph_<stem>.svg).")
    ap.add_argument("--folded-out", help="Optional .folded output path (default: <output stem>.folded).")
    ap.add_argument("--no-folded", action="store_true", help="Skip writing the companion .folded file.")
    ap.add_argument("--folded", action="store_true", help="Treat inputs as pre-folded Brendan Gregg stacks.")
    ap.add_argument("--mode", choices=("active", "wall"), default="active", help="active (default, drops WAIT leaves) or wall.")
    ap.add_argument("--unit", choices=("samples", "bytes"), default="samples", help="Metric unit for tooltips and X-axis label (default: samples).")
    ap.add_argument("--thread", default=None, help="Filter to threads whose root name contains this substring.")
    ap.add_argument("--collapse-trampolines", action="store_true", help="Collapse x86_call / x86_call_slow trampoline frames.")
    ap.add_argument("--min-pct", type=float, default=0.1, help="Prune SVG frames narrower than this %% (default: 0.1).")
    ap.add_argument("--symbols", default="analysis/symbols_demangled.txt", help="Path to symbols_demangled.txt.")
    ap.add_argument("--imports", default="analysis/import_stubs.txt", help="Path to import_stubs.txt.")
    ap.add_argument("--title", default=None, help="Custom SVG title.")
    ap.add_argument("--width", type=int, default=1400, help="SVG canvas width in px (default: 1400).")
    args = ap.parse_args(argv)

    if not args.diff and not args.inputs:
        ap.error("Provide one or more input files, or --diff BEFORE AFTER.")

    symtab = SymbolTable()
    symtab.load_symbols(Path(args.symbols) if args.symbols else None)
    symtab.load_imports(Path(args.imports) if args.imports else None)

    if args.diff:
        before_p, after_p = Path(args.diff[0]), Path(args.diff[1])
        base_stacks, base_kept, base_total = load_inputs(
            [before_p], args.folded, args.mode, args.thread, args.collapse_trampolines
        )
        stacks, kept, total = load_inputs(
            [after_p], args.folded, args.mode, args.thread, args.collapse_trampolines
        )
        out_svg = Path(args.output) if args.output else Path(f"build/flamegraph_diff_{before_p.stem}_vs_{after_p.stem}.svg")
        title = args.title or f"Differential Flame Graph: {before_p.name} -> {after_p.name}"
        subtitle = (
            f"mode={args.mode} | after={format_qty(kept, args.unit)} | before={format_qty(base_kept, args.unit)}"
            + (f" | thread~'{args.thread}'" if args.thread else "")
            + (" | trampolines collapsed" if args.collapse_trampolines else "")
        )
        rects, levels = build_layout(
            stacks, kept, symtab, min_pct=args.min_pct,
            baseline_stacks=base_stacks, baseline_total=base_kept,
            unit=args.unit,
        )
        is_diff = True
    else:
        in_paths = [Path(p) for p in args.inputs]
        stacks, kept, total = load_inputs(
            in_paths, args.folded, args.mode, args.thread, args.collapse_trampolines
        )
        out_svg = Path(args.output) if args.output else Path(f"build/flamegraph_{in_paths[0].stem}.svg")
        kind = "Memory" if args.unit == "bytes" else "CPU"
        title = args.title or f"{kind} Flame Graph ({in_paths[0].name}" + (f" +{len(in_paths)-1} more)" if len(in_paths) > 1 else ")")
        pct_active = (100.0 * kept / total) if total else 0.0
        subtitle = (
            f"mode={args.mode} | {format_qty(kept, args.unit)} / {format_qty(total, args.unit)} ({pct_active:.1f}%)"
            + (f" | thread~'{args.thread}'" if args.thread else "")
            + (" | trampolines collapsed" if args.collapse_trampolines else "")
        )
        rects, levels = build_layout(stacks, kept, symtab, min_pct=args.min_pct, unit=args.unit)
        is_diff = False

    if kept == 0:
        print(f"[flamegraph] warning: 0 {args.unit} matched (total={total}, mode={args.mode})", file=sys.stderr)

    out_svg.parent.mkdir(parents=True, exist_ok=True)
    svg_text = render_svg(rects, levels, title, subtitle, width=args.width, is_diff=is_diff, unit=args.unit)
    out_svg.write_text(svg_text, encoding="utf-8")

    if not args.no_folded:
        folded_out = Path(args.folded_out) if args.folded_out else out_svg.with_suffix(".folded")
        write_folded(folded_out, stacks, symtab)
        print(f"[flamegraph] wrote {out_svg} and {folded_out} ({kept} samples, {len(rects)} boxes)")
    else:
        print(f"[flamegraph] wrote {out_svg} ({kept} samples, {len(rects)} boxes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
