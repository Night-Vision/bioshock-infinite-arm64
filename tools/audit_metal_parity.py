#!/usr/bin/env python3
"""
audit_metal_parity.py — Automated static & runtime parity audit for the
BioShock Infinite ARM64 native Metal backend (BS_BACKEND=metal).

Checks:
  1. Static GL entry-point coverage: diffs every bs_gl_proc / cov_gl_proc call
     in src/recomp/ and every _gl* import in thunk_table_gen.c against
     kMetalProcs in src/gfx/gfx_metal.mm, and flags no-op/stub implementations.
  2. Runtime log audit (/tmp/bs_metal_diag.log): summarizes [objc-miss],
     [fs-miss], [metal] shader-diag / AUTO_TRAP / frame-dump lines, and
     [gl-swap] / [glmap] health metrics.
  3. Latest F9 / AUTO_TRAP frame dump audit (/tmp/bs_metal_frame_dump_*.log):
     lists PROBE_HITs, highlights saturated neon pixels, prints ps_cbf0
     cb0[21..38] (emissive/tint/lightmap scales), and flags all-zero textures.
"""
import argparse
import glob
import os
import re
import statistics
from collections import Counter
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parent.parent


def audit_gl_entry_points():
    mtl_path = REPO_ROOT / "src/gfx/gfx_metal.mm"
    mtl_src = mtl_path.read_text(errors="replace")

    proc_entries = re.findall(r'\{"(gl[A-Za-z0-9_]+)"\s*,\s*\(void\*\)([A-Za-z0-9_]+)\}', mtl_src)
    mtl_map = {name: fn for name, fn in proc_entries}
    mtl_set = set(mtl_map.keys())

    # Detect no-op / trivial stub functions in gfx_metal.mm
    noop_fns = set()
    for fn_name in set(mtl_map.values()):
        m = re.search(rf'static\s+[^{{;]*\b{re.escape(fn_name)}\s*\([^)]*\)\s*\{{([^}}]*)\}}', mtl_src)
        if m:
            body = re.sub(r'/\*.*?\*/', '', m.group(1), flags=re.S)
            body = re.sub(r'//.*', '', body)
            body = re.sub(r'\(void\)\s*[A-Za-z0-9_]+\s*;', '', body).strip()
            if body in ("", "return;", "return 0;", "return 0u;", "return 1;", "return 1u;"):
                noop_fns.add(fn_name)
    mtl_noops = sorted(name for name, fn in mtl_map.items() if fn in noop_fns)

    # Scan active bs_gl_proc / cov_gl_proc calls across src/recomp/
    dispatched = set()
    for rel in ("src/recomp/thunk_bridge.c", "src/recomp/thunk_coverage.c"):
        p = REPO_ROOT / rel
        if p.exists():
            txt = p.read_text(errors="replace")
            dispatched.update(re.findall(r'(?:bs_gl_proc|cov_gl_proc)\s*\(\s*"(gl[A-Za-z0-9_]+)"\s*\)', txt))

    # Scan all _gl* imports in thunk_table_gen.c
    imported = set()
    ttg = REPO_ROOT / "src/recomp/thunk_table_gen.c"
    if ttg.exists():
        txt = ttg.read_text(errors="replace")
        imported.update(re.findall(r'"_(gl[A-Za-z0-9_]+)"', txt))

    missing_dispatched = sorted(dispatched - mtl_set)
    missing_imported_core = sorted(
        s for s in (imported - mtl_set)
        if not s.endswith(("ARB", "EXT", "APPLE", "NV", "ATI", "OES", "SGI", "SGIS"))
    )
    missing_imported_ext = sorted(
        s for s in (imported - mtl_set)
        if s.endswith(("ARB", "EXT", "APPLE", "NV", "ATI", "OES", "SGI", "SGIS"))
    )

    print("=== 1. STATIC GL ENTRY-POINT PARITY ===")
    print(f"kMetalProcs entries: {len(mtl_set)}  |  active bs_gl_proc/cov_gl_proc: {len(dispatched)}  |  binary _gl* imports: {len(imported)}")
    print(f"\n[CRITICAL] Actively dispatched GL calls MISSING from kMetalProcs ({len(missing_dispatched)}):")
    for s in missing_dispatched:
        print(f"  - {s}")
    if not missing_dispatched:
        print("  (none)")

    print(f"\n[INFO] Core _gl* imports in thunk_table_gen.c not in kMetalProcs ({len(missing_imported_core)}):")
    for s in missing_imported_core[:40]:
        print(f"  - {s}")
    if len(missing_imported_core) > 40:
        print(f"  ... (+{len(missing_imported_core) - 40} more)")

    print(f"\n[INFO] EXT/ARB/APPLE _gl* imports not in kMetalProcs: {len(missing_imported_ext)} (many alias core calls via thunk_coverage.c)")
    print(f"\n[INFO] kMetalProcs no-op/trivial stubs ({len(mtl_noops)}):")
    print("  " + ", ".join(mtl_noops))


def audit_runtime_log(log_path: Path):
    print(f"\n=== 2. RUNTIME LOG AUDIT ({log_path}) ===")
    if not log_path.exists():
        print("  (log file not found)")
        return

    lines = log_path.read_text(errors="replace").splitlines()
    objc_miss = Counter()
    fs_miss = Counter()
    fps_vals = []
    last_swap = ""
    metal_lines = []
    auto_traps = []
    frame_dumps = []

    for ln in lines:
        m = re.search(r'\[objc-miss\]\s+sel=([^\s]+)', ln)
        if m:
            objc_miss[m.group(1)] += 1
        m = re.search(r"\[fs-miss\]\s+\S+\('([^']*)'\)", ln)
        if m:
            fs_miss[m.group(1)] += 1
        if "[gl-swap]" in ln:
            last_swap = ln
            fm = re.search(r'fps=([0-9.]+)', ln)
            if fm:
                fps_vals.append(float(fm.group(1)))
        if "[metal]" in ln:
            if "AUTO_TRAP" in ln:
                auto_traps.append(ln)
            elif "frame-dump" in ln:
                frame_dumps.append(ln)
            elif any(k in ln for k in ("shader-diag", "msl-cache", "BS_MTL_")):
                metal_lines.append(ln)

    if fps_vals:
        fps_sorted = sorted(fps_vals)
        p10 = fps_sorted[max(0, int(0.10 * len(fps_sorted)) - 1)]
        p50 = statistics.median(fps_sorted)
        print(f"FPS windows ({len(fps_vals)}): p50={p50:.1f}  p10={p10:.1f}  min={fps_sorted[0]:.1f}  max={fps_sorted[-1]:.1f}")
    if last_swap:
        print(f"Last swap: {last_swap}")
    for ml in metal_lines:
        print(f"  {ml}")
    if auto_traps:
        print(f"AUTO_TRAP triggers ({len(auto_traps)}):")
        for at in auto_traps:
            print(f"  {at}")
    if frame_dumps:
        print(f"Frame dumps ({len(frame_dumps)}):")
        for fd in frame_dumps[-10:]:
            print(f"  {fd}")

    print(f"\n[objc-miss] unique selectors ({len(objc_miss)}):")
    for sel, cnt in objc_miss.most_common(15):
        print(f"  {cnt:4d}x  {sel}")

    non_dlc_fs = {k: v for k, v in fs_miss.items() if not any(x in k for x in ("DLC", "Localization", "Cache", "ObjectFixups", "CookedPCConsole_FR"))}
    print(f"\n[fs-miss] total unique paths: {len(fs_miss)} (non-DLC/localization/cache: {len(non_dlc_fs)})")
    for p, cnt in sorted(non_dlc_fs.items(), key=lambda kv: -kv[1])[:15]:
        print(f"  {cnt:4d}x  {p or '<empty>'}")


def audit_frame_dump(dump_path: Path):
    print(f"\n=== 3. FRAME DUMP PROBE AUDIT ({dump_path}) ===")
    if not dump_path or not dump_path.exists():
        print("  (no frame dump found)")
        return

    lines = dump_path.read_text(errors="replace").splitlines()
    cur_draw = ""
    in_hit = False
    cur_ubo = ""
    ubo_rows = {}
    tex_rows = []
    hits = []
    cur_hit = None

    def flush_hit():
        nonlocal cur_hit
        if cur_hit is not None:
            hits.append(cur_hit)
            cur_hit = None

    for ln in lines:
        if ln.startswith("#"):
            flush_hit()
            cur_draw = ln
            in_hit = False
        elif ln.startswith("  PROBE_HIT"):
            flush_hit()
            in_hit = True
            cur_ubo = ""
            m = re.search(r'new=\(([^,]+),([^,]+),([^)]+)\)', ln)
            rgb = tuple(float(m.group(i)) for i in (1, 2, 3)) if m else (0.0, 0.0, 0.0)
            pm = re.search(r'prog=(\d+)', cur_draw)
            prog = pm.group(1) if pm else "?"
            cur_hit = {"line": ln.strip(), "draw": cur_draw, "prog": prog, "rgb": rgb, "ps_cbf0": {}, "tex": []}
        elif in_hit and ln.startswith("  PROBE_UBO"):
            m = re.search(r'name=(\S+)', ln)
            cur_ubo = m.group(1) if m else ""
        elif in_hit and cur_ubo == "ps_cbf0" and ln.startswith("    ["):
            m = re.match(r'\s*\[(\d+)\]\s+(.*)', ln)
            if m:
                idx = int(m.group(1))
                cur_hit["ps_cbf0"][idx] = m.group(2).strip()
        elif in_hit and ln.startswith("  PROBE_TEX"):
            cur_hit["tex"].append(ln.strip())
    flush_hit()

    print(f"Total PROBE_HITs: {len(hits)}")
    for h in hits:
        r, g, b = h["rgb"]
        mx, mn = max(r, g, b), min(r, g, b)
        neon = (mx >= 0.35 and mn <= 0.005 and (mx / (mn + 1e-4)) > 80.0) or (mx >= 3.0 and (mx - mn) > 2.5)
        tag = " [NEON!]" if neon else ""
        print(f"\n  {h['line']}  prog={h['prog']}{tag}")
        if neon and h["ps_cbf0"]:
            for cb_idx in (21, 22, 23, 25, 26, 33, 34, 35, 37, 38):
                fl = cb_idx * 4
                if fl in h["ps_cbf0"]:
                    print(f"    ps_cbf0.cb0[{cb_idx:2d}] ([{fl:3d}]): {h['ps_cbf0'][fl]}")
        if neon and h["tex"]:
            for t in h["tex"]:
                zero_flag = " [ALL-ZERO!]" if ("b0=0000000000000000" in t or "bm=0000000000000000" in t) else ""
                print(f"    {t}{zero_flag}")


def main():
    ap = argparse.ArgumentParser(description="Audit Metal backend parity and runtime captures")
    ap.add_argument("--log", default="/tmp/bs_metal_diag.log", help="Path to runtime diag log")
    ap.add_argument("--dump", default="", help="Path to a specific F9/AUTO_TRAP frame dump")
    args = ap.parse_args()

    audit_gl_entry_points()
    audit_runtime_log(Path(args.log))

    dump_path = Path(args.dump) if args.dump else None
    if dump_path is None:
        dumps = sorted(glob.glob("/tmp/bs_metal_frame_dump_*.log"), key=os.path.getmtime, reverse=True)
        if dumps:
            dump_path = Path(dumps[0])
    audit_frame_dump(dump_path)


if __name__ == "__main__":
    main()
