#!/usr/bin/env python3
"""Analyze BioShock Infinite ARM64 Metal/GL perf logs and optional folded flame graphs.

Usage:
  python3 tools/metal_perf_report.py --log /tmp/bs_metal_perf.log
  python3 tools/metal_perf_report.py --log /tmp/bs_metal_perf.log \
      --folded build/flamegraph_20261230_221905.folded \
      --json build/metal_baseline.json
  python3 tools/metal_perf_report.py --log /tmp/bs_metal_perf.log \
      --compare-json build/metal_baseline.json
"""

import argparse
import json
import math
import os
import re
import sys
from collections import defaultdict


RE_PERF = re.compile(
    r"^\[perf\]\s+fps=(?P<fps>[0-9.]+)\s+avg=(?P<avg>[0-9.]+)ms\s+"
    r"p95=(?P<p95>[0-9.]+)ms\s+p99=(?P<p99>[0-9.]+)ms\s+"
    r"hitches=(?P<hitches>\d+)\s+draws/f=(?P<draws>\d+)\s+"
    r"faults/s=(?P<faults>\d+)\s+unmaps/s=(?P<unmaps>\d+)\s+"
    r"upload=(?P<upload>[0-9.]+)MB/s"
)

RE_GPU_PROF = re.compile(
    r"^\[gpu-prof\]\s+fps=(?P<fps>[0-9.]+)\s+frame=(?P<frame>[0-9.]+)ms\s+"
    r"gpu=(?P<gpu>[0-9.]+)ms\s+\|\s+"
    r"draw=(?P<draw>[0-9.]+)\s+blit=(?P<blit>[0-9.]+)\s+"
    r"bufsub=(?P<bufsub>[0-9.]+)\s+unmap=(?P<unmap>[0-9.]+)\s+"
    r"swap=(?P<swap>[0-9.]+)\s+cond=(?P<cond>[0-9.]+)\s+"
    r"other=(?P<other>[0-9.]+)ms"
)

RE_GL_SWAP = re.compile(
    r"^\[gl-swap\]\s+count=(?P<count>\d+)\s+fps=(?P<fps>[0-9.]+)\s+"
    r"glErr=(?P<glerr>0x[0-9a-fA-F]+)\s+draws=(?P<draws>\d+)"
    r".*?faults=(?P<faults>\d+)"
)

RE_MSL_CACHE = re.compile(
    r"\[metal\]\s+msl-cache:\s+loaded=(?P<loaded>\d+)\s+hits=(?P<hits>\d+)\s+misses=(?P<misses>\d+)"
)

HOT_WATCH_SUBSTRINGS = (
    "iokit_user_client_trap",
    "x86_call",
    "mtl_glDrawElementsInstancedBaseVertex",
    "prepare_draw",
    "ensure_render_encoder",
    "ring_upload",
    "mtl_glLinkProgram",
    "bs_gfx_translate_program_glsl_to_msl",
    "bs_gfx_metal_resize_window",
    "mtl_glClientWaitSync",
    "bs_gfx_metal_swap_buffers",
    "gettimeofday",
    "mach_absolute_time",
    "FRenderingThread",
)


def percentile(values, p):
    if not values:
        return 0.0
    s = sorted(values)
    if len(s) == 1:
        return float(s[0])
    k = (len(s) - 1) * (p / 100.0)
    lo = math.floor(k)
    hi = math.ceil(k)
    if lo == hi:
        return float(s[int(k)])
    return float(s[lo] + (s[hi] - s[lo]) * (k - lo))


def parse_perf_log(path, min_draws):
    all_windows = []
    gameplay_windows = []
    gpu_prof_rows = []
    max_swap_count = 0
    max_gl_faults = 0
    nonzero_gl_errs = 0
    pso_failures = 0
    unmapped_intfmt = 0
    shader_trans_failures = 0
    msl_compile_failures = 0
    msl_cache_stats = None

    with open(path, "r", errors="replace") as f:
        for lineno, raw in enumerate(f, 1):
            line = raw.strip()
            if not line:
                continue

            m = RE_PERF.match(line)
            if m:
                row = {
                    "line": lineno,
                    "fps": float(m.group("fps")),
                    "avg_ms": float(m.group("avg")),
                    "p95_ms": float(m.group("p95")),
                    "p99_ms": float(m.group("p99")),
                    "hitches": int(m.group("hitches")),
                    "draws_per_frame": int(m.group("draws")),
                    "faults_per_sec": int(m.group("faults")),
                    "unmaps_per_sec": int(m.group("unmaps")),
                    "upload_mb_s": float(m.group("upload")),
                }
                all_windows.append(row)
                if row["draws_per_frame"] >= min_draws:
                    gameplay_windows.append(row)
                continue

            m = RE_GPU_PROF.match(line)
            if m:
                gpu_prof_rows.append(
                    {
                        "fps": float(m.group("fps")),
                        "frame_ms": float(m.group("frame")),
                        "gpu_ms": float(m.group("gpu")),
                        "draw_ms": float(m.group("draw")),
                        "blit_ms": float(m.group("blit")),
                        "bufsub_ms": float(m.group("bufsub")),
                        "unmap_ms": float(m.group("unmap")),
                        "swap_ms": float(m.group("swap")),
                        "cond_ms": float(m.group("cond")),
                        "other_ms": float(m.group("other")),
                    }
                )
                continue

            m = RE_GL_SWAP.match(line)
            if m:
                c = int(m.group("count"))
                if c > max_swap_count:
                    max_swap_count = c
                fl = int(m.group("faults"))
                if fl > max_gl_faults:
                    max_gl_faults = fl
                if m.group("glerr").lower() != "0x0":
                    nonzero_gl_errs += 1
                continue

            m = RE_MSL_CACHE.search(line)
            if m:
                msl_cache_stats = {
                    "loaded": int(m.group("loaded")),
                    "hits": int(m.group("hits")),
                    "misses": int(m.group("misses")),
                }

            lower = line.lower()
            if "[metal] shader-diag:" in lower:
                m_pso = re.search(r"skip_no_pso=(\d+)", lower)
                if m_pso:
                    pso_failures += int(m_pso.group(1))
            elif "pso" in lower and ("fail" in lower or "error" in lower):
                pso_failures += 1
            if "unmapped" in lower and "gl_intfmt" in lower:
                unmapped_intfmt += 1
            if "shader-translate-fail" in lower:
                shader_trans_failures += 1
            if "msl-compile-fail" in lower:
                msl_compile_failures += 1

    windows = gameplay_windows if gameplay_windows else all_windows
    fps_vals = [w["fps"] for w in windows]
    p95_vals = [w["p95_ms"] for w in windows]
    p99_vals = [w["p99_ms"] for w in windows]
    draws_vals = [w["draws_per_frame"] for w in windows]
    hitch_windows = sum(1 for w in windows if w["hitches"] > 0)
    total_hitches = sum(w["hitches"] for w in windows)
    worst_spikes = sorted(windows, key=lambda w: (w["p99_ms"], w["hitches"]), reverse=True)[:5]

    cond_avg = (
        sum(r["cond_ms"] for r in gpu_prof_rows) / len(gpu_prof_rows)
        if gpu_prof_rows
        else 0.0
    )
    frame_avg = (
        sum(r["frame_ms"] for r in gpu_prof_rows) / len(gpu_prof_rows)
        if gpu_prof_rows
        else 0.0
    )

    return {
        "log_path": os.path.abspath(path),
        "total_perf_windows": len(all_windows),
        "gameplay_windows": len(gameplay_windows),
        "min_draws_threshold": min_draws,
        "frames_estimated": max_swap_count,
        "fps": {
            "p10": round(percentile(fps_vals, 10), 2),
            "p50": round(percentile(fps_vals, 50), 2),
            "avg": round(sum(fps_vals) / len(fps_vals), 2) if fps_vals else 0.0,
            "p90": round(percentile(fps_vals, 90), 2),
            "max": round(max(fps_vals), 2) if fps_vals else 0.0,
        },
        "frame_time_ms": {
            "p95_median": round(percentile(p95_vals, 50), 2),
            "p95_p90": round(percentile(p95_vals, 90), 2),
            "p95_max": round(max(p95_vals), 2) if p95_vals else 0.0,
            "p99_median": round(percentile(p99_vals, 50), 2),
            "p99_p90": round(percentile(p99_vals, 90), 2),
            "p99_max": round(max(p99_vals), 2) if p99_vals else 0.0,
        },
        "hitches": {
            "total": total_hitches,
            "windows_with_hitches": hitch_windows,
            "window_pct": round(100.0 * hitch_windows / len(windows), 2) if windows else 0.0,
            "worst_spikes": [
                {
                    "line": w["line"],
                    "p99_ms": w["p99_ms"],
                    "p95_ms": w["p95_ms"],
                    "hitches": w["hitches"],
                    "fps": w["fps"],
                    "draws_per_frame": w["draws_per_frame"],
                }
                for w in worst_spikes
            ],
        },
        "draws_per_frame": {
            "avg": round(sum(draws_vals) / len(draws_vals), 1) if draws_vals else 0.0,
            "max": max(draws_vals) if draws_vals else 0,
        },
        "gpu_prof": {
            "samples": len(gpu_prof_rows),
            "avg_frame_ms": round(frame_avg, 2),
            "avg_cond_ms": round(cond_avg, 2),
            "cond_pct": round(100.0 * cond_avg / frame_avg, 1) if frame_avg > 0 else 0.0,
        },
        "stability": {
            "pso_failures": pso_failures,
            "shader_trans_failures": shader_trans_failures,
            "msl_compile_failures": msl_compile_failures,
            "unmapped_gl_intfmt": unmapped_intfmt,
            "nonzero_gl_errors": nonzero_gl_errs,
            "write_watch_faults": max_gl_faults,
        },
        "msl_cache": msl_cache_stats,
    }


def parse_folded_stacks(path):
    total_samples = 0
    self_counts = defaultdict(int)
    incl_counts = defaultdict(int)
    watch_incl = defaultdict(int)

    with open(path, "r", errors="replace") as f:
        for raw in f:
            line = raw.strip()
            if not line:
                continue
            parts = line.rsplit(" ", 1)
            if len(parts) != 2:
                continue
            stack_str, cnt_str = parts
            try:
                cnt = int(cnt_str)
            except ValueError:
                continue
            frames = stack_str.split(";")
            if not frames:
                continue
            total_samples += cnt
            self_counts[frames[-1]] += cnt
            seen = set()
            seen_watch = set()
            for fr in frames:
                if fr not in seen:
                    incl_counts[fr] += cnt
                    seen.add(fr)
                for key in HOT_WATCH_SUBSTRINGS:
                    if key not in seen_watch and key in fr:
                        watch_incl[key] += cnt
                        seen_watch.add(key)

    def fmt_top(counter, n=10):
        out = []
        for name, cnt in sorted(counter.items(), key=lambda kv: kv[1], reverse=True)[:n]:
            pct = round(100.0 * cnt / total_samples, 2) if total_samples else 0.0
            out.append({"symbol": name, "samples": cnt, "pct": pct})
        return out

    return {
        "folded_path": os.path.abspath(path),
        "total_samples": total_samples,
        "top_self": fmt_top(self_counts, 10),
        "watched_inclusive": [
            {
                "symbol": k,
                "samples": watch_incl[k],
                "pct": round(100.0 * watch_incl[k] / total_samples, 2) if total_samples else 0.0,
            }
            for k in sorted(watch_incl.keys(), key=lambda k: watch_incl[k], reverse=True)
        ],
    }


def evaluate_gates(report, fps_gate, p99_gate, max_hitch_pct):
    st = report["stability"]
    checks = [
        ("PSO build failures == 0", st["pso_failures"] == 0, f"{st['pso_failures']}"),
        ("Shader translate/compile failures == 0", st.get("shader_trans_failures", 0) == 0 and st.get("msl_compile_failures", 0) == 0, f"trans={st.get('shader_trans_failures', 0)} msl={st.get('msl_compile_failures', 0)}"),
        ("Unmapped gl_intfmt == 0", st["unmapped_gl_intfmt"] == 0, f"{st['unmapped_gl_intfmt']}"),
        ("Non-zero glErr == 0", st["nonzero_gl_errors"] == 0, f"{st['nonzero_gl_errors']}"),
        ("Write-watch faults == 0", st["write_watch_faults"] == 0, f"{st['write_watch_faults']}"),
        (
            f"Gameplay FPS p50 >= {fps_gate:.1f}",
            report["fps"]["p50"] >= fps_gate,
            f"{report['fps']['p50']:.1f}",
        ),
        (
            f"Gameplay p99 median <= {p99_gate:.1f}ms",
            report["frame_time_ms"]["p99_median"] <= p99_gate,
            f"{report['frame_time_ms']['p99_median']:.1f}ms",
        ),
        (
            f"Hitch windows <= {max_hitch_pct:.1f}%",
            report["hitches"]["window_pct"] <= max_hitch_pct,
            f"{report['hitches']['window_pct']:.1f}%",
        ),
    ]
    all_pass = all(ok for _, ok, _ in checks)
    return {
        "overall": "PASS" if all_pass else "FAIL",
        "checks": [{"name": n, "pass": ok, "value": v} for n, ok, v in checks],
    }


def print_report(report, prev=None):
    fps = report["fps"]
    ft = report["frame_time_ms"]
    ht = report["hitches"]
    gp = report["gpu_prof"]
    st = report["stability"]
    dr = report["draws_per_frame"]

    print(f"=== BioShock Infinite Metal Perf Report ===")
    print(f"Log: {report['log_path']}")
    print(
        f"Windows: {report['gameplay_windows']} gameplay (draws/f >= {report['min_draws_threshold']}) "
        f"/ {report['total_perf_windows']} total | frames~={report['frames_estimated']} | "
        f"draws/f avg={dr['avg']:.0f} max={dr['max']}"
    )
    print(
        f"FPS (gameplay): p10={fps['p10']:.1f}  p50={fps['p50']:.1f}  "
        f"avg={fps['avg']:.1f}  p90={fps['p90']:.1f}  max={fps['max']:.1f}"
    )
    print(
        f"Frame time p95: median={ft['p95_median']:.1f}ms  p90={ft['p95_p90']:.1f}ms  max={ft['p95_max']:.1f}ms"
    )
    print(
        f"Frame time p99: median={ft['p99_median']:.1f}ms  p90={ft['p99_p90']:.1f}ms  max={ft['p99_max']:.1f}ms"
    )
    print(
        f"Hitches: {ht['total']} total across {ht['windows_with_hitches']}/{report['gameplay_windows'] or report['total_perf_windows']} "
        f"windows ({ht['window_pct']:.1f}%)"
    )
    if gp["samples"] > 0:
        print(
            f"GPU-prof wait: cond={gp['avg_cond_ms']:.1f}ms / frame={gp['avg_frame_ms']:.1f}ms "
            f"({gp['cond_pct']:.1f}% across {gp['samples']} windows)"
        )
    print(
        f"Stability: pso_fail={st['pso_failures']}  shader_fail={st.get('shader_trans_failures', 0)}/{st.get('msl_compile_failures', 0)}  "
        f"unmapped_intfmt={st['unmapped_gl_intfmt']}  glErr!=0={st['nonzero_gl_errors']}  write_watch_faults={st['write_watch_faults']}"
    )
    if report.get("msl_cache"):
        mc = report["msl_cache"]
        print(
            f"MSL cache: loaded={mc['loaded']}  hits={mc['hits']}  misses={mc['misses']}"
        )

    if ht["worst_spikes"]:
        print("\nTop 5 worst spikes (gameplay):")
        for s in ht["worst_spikes"]:
            print(
                f"  L{s['line']:<5d} p99={s['p99_ms']:6.1f}ms  p95={s['p95_ms']:6.1f}ms  "
                f"hitches={s['hitches']:<3d}  fps={s['fps']:5.1f}  draws/f={s['draws_per_frame']}"
            )

    folded = report.get("folded")
    if folded:
        print(f"\nFolded stacks ({folded['total_samples']} active samples): {folded['folded_path']}")
        print("  Top self-time:")
        for item in folded["top_self"][:8]:
            print(f"    {item['pct']:6.2f}% ({item['samples']:6d})  {item['symbol']}")
        print("  Watched inclusive hotspots:")
        for item in folded["watched_inclusive"]:
            print(f"    {item['pct']:6.2f}% ({item['samples']:6d})  {item['symbol']}")

    if prev:
        print("\nDelta vs baseline:")
        def d_line(label, cur_v, prev_v, unit="", higher_better=True):
            delta = cur_v - prev_v
            sign = "+" if delta >= 0 else ""
            good = (delta >= 0) if higher_better else (delta <= 0)
            tag = "BETTER" if abs(delta) > 1e-6 and good else ("WORSE" if abs(delta) > 1e-6 else "SAME")
            print(f"  {label:<22s} {prev_v:7.2f}{unit} -> {cur_v:7.2f}{unit} ({sign}{delta:.2f}{unit}) [{tag}]")

        d_line("FPS p50", fps["p50"], prev["fps"]["p50"], "", True)
        d_line("FPS p10", fps["p10"], prev["fps"]["p10"], "", True)
        d_line("p99 median", ft["p99_median"], prev["frame_time_ms"]["p99_median"], "ms", False)
        d_line("p99 max", ft["p99_max"], prev["frame_time_ms"]["p99_max"], "ms", False)
        d_line("Hitch window %", ht["window_pct"], prev["hitches"]["window_pct"], "%", False)
        d_line("Total hitches", float(ht["total"]), float(prev["hitches"]["total"]), "", False)

    gates = report["gates"]
    print(f"\nGate verdict: {gates['overall']}")
    for c in gates["checks"]:
        mark = "PASS" if c["pass"] else "FAIL"
        print(f"  [{mark}] {c['name']}: {c['value']}")


def main():
    ap = argparse.ArgumentParser(description="Analyze BioShock Infinite Metal/GL perf logs.")
    ap.add_argument("--log", default="/tmp/bs_metal_perf.log", help="Path to runner perf log")
    ap.add_argument("--folded", default=None, help="Optional path to flamegraph .folded file")
    ap.add_argument("--min-draws", type=int, default=200, help="Minimum draws/f to classify as gameplay")
    ap.add_argument("--json", dest="json_out", default=None, help="Write structured JSON report to path")
    ap.add_argument("--compare-json", default=None, help="Compare against a baseline JSON report")
    ap.add_argument("--fps-gate", type=float, default=60.0, help="Target gameplay FPS p50 gate")
    ap.add_argument("--p99-gate", type=float, default=25.0, help="Target gameplay p99 median gate (ms)")
    ap.add_argument("--max-hitch-pct", type=float, default=5.0, help="Max %% of gameplay windows with hitches")
    ap.add_argument("--fail-on-gate", action="store_true", help="Exit non-zero if gate verdict is FAIL")
    args = ap.parse_args()

    if not os.path.exists(args.log):
        print(f"error: log file not found: {args.log}", file=sys.stderr)
        return 2

    report = parse_perf_log(args.log, args.min_draws)
    if args.folded:
        if not os.path.exists(args.folded):
            print(f"warning: folded file not found: {args.folded}", file=sys.stderr)
        else:
            report["folded"] = parse_folded_stacks(args.folded)

    report["gates"] = evaluate_gates(report, args.fps_gate, args.p99_gate, args.max_hitch_pct)

    prev = None
    if args.compare_json and os.path.exists(args.compare_json):
        with open(args.compare_json, "r") as f:
            prev = json.load(f)

    if args.json_out:
        out_dir = os.path.dirname(os.path.abspath(args.json_out))
        if out_dir:
            os.makedirs(out_dir, exist_ok=True)
        with open(args.json_out, "w") as f:
            json.dump(report, f, indent=2)

    print_report(report, prev=prev)
    if args.fail_on_gate and report["gates"]["overall"] != "PASS":
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
