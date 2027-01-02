#!/usr/bin/env python3
"""Automated x86 shard re-lifter and rebuild loop for BioShock Infinite ARM64.

Automates the manual cycle of:
  1. Running the guarded whole-binary switch/trap sweep (`--sweep`),
  2. Parsing crash logs (`--log <file>`) for `[x86] REENTRY FALLBACK eip=...`
     or `x86_unimplemented` traps, seeding the containing function with those
     target EIPs, and re-lifting in place with the label-drop safety guard,
  3. Running `./build/x86_trap_runner` in a closed loop (`--run`) that
     auto-lifts any newly hit reentry fallback or unimplemented trap and
     rebuilds incrementally via ThinLTO until no static lift traps remain.

All shard writes and CMake builds are serialized via `fcntl.flock` on
`build/.build.lock` per CONTRIBUTING.md.
"""
from __future__ import annotations

import argparse
import bisect
import contextlib
import fcntl
import os
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SHARD_DIR = ROOT / "src" / "recomp" / "x86_shards"
BUILD_DIR = ROOT / "build"
BUILD_LOCK = BUILD_DIR / ".build.lock"
RUNNER_BIN = BUILD_DIR / "x86_trap_runner"
def resolve_default_bin() -> pathlib.Path:
    """Locate BioShock3 Mach-O binary via BS_GAMEDATA or scripts/find_gamedata.sh."""
    gd = os.environ.get("BS_GAMEDATA")
    if gd:
        gd_path = pathlib.Path(gd).expanduser().resolve()
        for parent in (gd_path.parent, gd_path.parent.parent):
            cand = parent / "MacOS" / "BioShock3"
            if cand.exists():
                return cand
    finder = ROOT / "scripts" / "find_gamedata.sh"
    if finder.is_file():
        try:
            r = subprocess.run(
                ["bash", str(finder)],
                cwd=str(ROOT),
                text=True,
                capture_output=True,
                timeout=5,
            )
            if r.returncode == 0 and r.stdout.strip():
                cand = pathlib.Path(r.stdout.strip()).resolve().parent / "MacOS" / "BioShock3"
                if cand.exists():
                    return cand
        except (OSError, subprocess.SubprocessError):
            pass
    return pathlib.Path.home() / (
        "Library/Application Support/Steam/steamapps/common/"
        "BioShock Infinite/BioShock3.app/Contents/MacOS/BioShock3"
    )


DEFAULT_BIN = resolve_default_bin()

TEXT_LO, TEXT_HI = 0x00001000, 0x01A3B000
STUB_LO, STUB_HI = 0x013EC000, 0x01406000

FN_HDR_RE = re.compile(r"^void (x86_sub_([0-9a-fA-F]{8})[a-zA-Z0-9_]*)\(X86Cpu\* cpu\) \{$", re.M)
REENTRY_RE = re.compile(r"\[x86\] REENTRY FALLBACK eip=0x([0-9a-fA-F]+)")
UNIMPL_RE = re.compile(r"\[x86\] (?:UNIMPLEMENTED|unimplemented)[^\n]*?(?:pc=|\b)0x([0-9a-fA-F]+)")
MISSING_RE = re.compile(r"\[x86\] MISSING target 0x([0-9a-fA-F]+)")


@contextlib.contextmanager
def build_lock(lock_path: pathlib.Path = BUILD_LOCK):
    """Hold an exclusive flock on build/.build.lock per CONTRIBUTING.md."""
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    with open(lock_path, "a+") as fh:
        fcntl.flock(fh.fileno(), fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(fh.fileno(), fcntl.LOCK_UN)


def parse_crash_log(text: str) -> dict[str, list[int]]:
    """Extract unique hex target EIPs from runner stdout/stderr."""
    reentry = list(dict.fromkeys(int(m, 16) for m in REENTRY_RE.findall(text)))
    unimpl = list(dict.fromkeys(int(m, 16) for m in UNIMPL_RE.findall(text)))
    missing = [
        a for a in dict.fromkeys(int(m, 16) for m in MISSING_RE.findall(text))
        if TEXT_LO <= a < TEXT_HI and not (STUB_LO <= a < STUB_HI)
    ]
    return {"reentry": reentry, "unimpl": unimpl, "missing": missing}


def iter_shard_files(shard_dir: pathlib.Path = SHARD_DIR) -> list[pathlib.Path]:
    """Return shard C files under shard_dir (plus extra_shards/extra_shards2 for default SHARD_DIR)."""
    files: list[pathlib.Path] = sorted(shard_dir.glob("x86_shard_*.c"))
    if shard_dir == SHARD_DIR:
        recomp = ROOT / "src" / "recomp"
        for extra in ("extra_shards", "extra_shards2"):
            ed = recomp / extra
            if ed.is_dir():
                files.extend(sorted(p for p in ed.glob("*.c") if not p.name.endswith("_reg.c")))
    return files


def index_shard_functions(shard_dir: pathlib.Path = SHARD_DIR) -> tuple[list[int], dict[int, list[pathlib.Path]]]:
    """Return sorted unique function start addresses and a map fn_addr -> list of shard paths."""
    starts_set: set[int] = set()
    fn_to_shards: dict[int, list[pathlib.Path]] = {}
    for sf in iter_shard_files(shard_dir):
        txt = sf.read_text()
        for m in FN_HDR_RE.finditer(txt):
            addr = int(m.group(2), 16)
            starts_set.add(addr)
            lst = fn_to_shards.setdefault(addr, [])
            if sf not in lst:
                lst.append(sf)
    return sorted(starts_set), fn_to_shards


def find_containing_function(eip: int, sorted_starts: list[int], max_span: int = 0x20000) -> tuple[int, int] | None:
    """Return (fn_addr, span) for the function whose span contains eip, or None."""
    if not sorted_starts:
        return None
    idx = bisect.bisect_right(sorted_starts, eip) - 1
    if idx < 0:
        return None
    fn_addr = sorted_starts[idx]
    next_addr = sorted_starts[idx + 1] if (idx + 1) < len(sorted_starts) else fn_addr + 0x400
    span = min(max(next_addr - fn_addr, 0x40), max_span)
    if fn_addr <= eip < fn_addr + span:
        return fn_addr, span
    return None


def is_standalone_unimpl(line: str) -> bool:
    """True for a standalone x86_unimplemented() trap line, False for inline div/idiv zero-guards."""
    return bool(STANDALONE_TRAP_RE.match(line))


def _jt_cases(text: str) -> set[str]:
    cases: set[str] = set()
    for sw in re.findall(r"switch \(_jt\) \{([^\n]*)\}", text):
        cases.update(re.findall(r"case (0x[0-9a-f]{8}u):", sw))
    return cases


def accept_relifted_body(old_text: str, new_code: str, required_seeds: set[int] | None = None) -> bool:
    """Label-drop safety guard: never accept a relift that drops any existing label, switch, or case."""
    old_sw = old_text.count("switch (_jt)")
    new_sw = new_code.count("switch (_jt)")
    old_lbls = set(re.findall(r"^L_[0-9a-f]{8}:;", old_text, re.M))
    new_lbls = set(re.findall(r"^L_[0-9a-f]{8}:;", new_code, re.M))
    old_unimpl = len(re.findall(r"^\s*x86_unimplemented\(", old_text, re.M))
    new_unimpl = len(re.findall(r"^\s*x86_unimplemented\(", new_code, re.M))
    if not _jt_cases(old_text).issubset(_jt_cases(new_code)):
        return False
    if ("x86_reentry_fallback" in old_text and "x86_reentry_fallback" not in new_code
            and new_sw >= old_sw and new_unimpl <= old_unimpl):
        if new_sw >= 1:
            return True
        if "cpu->eip = (uint32_t)(" in old_text and "x86_call(cpu, " in new_code:
            return True
    if not old_lbls.issubset(new_lbls) or new_sw < old_sw:
        return False
    if (new_sw > old_sw) or (len(new_lbls) > len(old_lbls)) or (new_unimpl < old_unimpl):
        return True
    if required_seeds:
        for s in required_seeds:
            lbl = f"L_{s:08x}:;"
            if lbl in new_code and lbl not in old_text:
                return True
    return False


def _load_lifter():
    sys.path.insert(0, str(ROOT / "recomp"))
    try:
        import lift_x86 as L  # noqa: PLC0415
    except ModuleNotFoundError as exc:
        raise RuntimeError(
            f"Missing Python dependency ({exc}). Run with a Python that has capstone installed "
            "(e.g. `python3 tools/auto_relift.py ...`)."
        ) from exc
    return L


def relift_seeded_targets(
    bin_path: pathlib.Path,
    targets: list[int],
    dry_run: bool = False,
    shard_dir: pathlib.Path = SHARD_DIR,
) -> int:
    """Re-lift containing functions for the given trapped EIPs with seed_addrs."""
    if not targets:
        return 0
    if not bin_path.exists():
        print(f"[auto-relift] ERROR: BioShock3 binary not found: {bin_path}", file=sys.stderr)
        return 0

    starts, fn_to_shard = index_shard_functions(shard_dir)
    by_fn: dict[int, tuple[int, set[int]]] = {}
    for eip in targets:
        hit = find_containing_function(eip, starts)
        if hit is None:
            print(f"[auto-relift] SKIP 0x{eip:08x}: no containing x86_sub_ function found", file=sys.stderr)
            continue
        fn_addr, span = hit
        if fn_addr not in by_fn:
            by_fn[fn_addr] = (span, set())
        by_fn[fn_addr][1].add(eip)

    if not by_fn:
        return 0

    L = _load_lifter()
    bin_obj = L.MachOBinary(bin_path)
    md = L.Cs(L.CS_ARCH_X86, L.CS_MODE_32)
    md.detail = True

    by_shard: dict[pathlib.Path, list[tuple[int, int, set[int]]]] = {}
    for fn_addr, (span, seeds) in sorted(by_fn.items()):
        for sf in fn_to_shard[fn_addr]:
            by_shard.setdefault(sf, []).append((fn_addr, span, seeds))

    changed_funcs = 0
    for sf, fn_specs in sorted(by_shard.items()):
        spec_map = {fn_addr: (span, seeds) for fn_addr, span, seeds in fn_specs}
        lines = sf.read_text().splitlines()
        out_lines: list[str] = []
        i = 0
        file_changed = False
        while i < len(lines):
            m = FN_HDR_RE.match(lines[i])
            if not m:
                out_lines.append(lines[i])
                i += 1
                continue
            orig_name = m.group(1)
            fn_addr = int(m.group(2), 16)
            j = i + 1
            while j < len(lines) and lines[j] != "}":
                j += 1
            fn_block = lines[i:j + 1]
            if fn_addr in spec_map:
                span, seeds = spec_map[fn_addr]
                fn_text = "\n".join(fn_block)
                code, _callees, _findings = L.lift_function(
                    md, bin_obj, fn_addr, span, seed_addrs=seeds
                )
                if orig_name != f"x86_sub_{fn_addr:08x}":
                    code = code.replace(
                        f"void x86_sub_{fn_addr:08x}(X86Cpu* cpu) {{",
                        f"void {orig_name}(X86Cpu* cpu) {{",
                        1,
                    )
                old_sw = fn_text.count("switch (_jt)")
                new_sw = code.count("switch (_jt)")
                old_lbls = len(re.findall(r"^L_[0-9a-f]{8}:;", fn_text, re.M))
                new_lbls = len(re.findall(r"^L_[0-9a-f]{8}:;", code, re.M))
                if accept_relifted_body(fn_text, code, seeds):
                    seed_s = ",".join(f"0x{s:08x}" for s in sorted(seeds))
                    print(
                        f"[auto-relift] RELIFTED {sf.name} {orig_name} "
                        f"(seeds={seed_s}, switches {old_sw}->{new_sw}, labels {old_lbls}->{new_lbls})"
                    )
                    out_lines.extend(code.rstrip("\n").splitlines())
                    changed_funcs += 1
                    file_changed = True
                else:
                    print(
                        f"[auto-relift] KEPT     {sf.name} 0x{fn_addr:08x} "
                        f"(switches {old_sw}->{new_sw}, labels {old_lbls}->{new_lbls})"
                    )
                    out_lines.extend(fn_block)
            else:
                out_lines.extend(fn_block)
            i = j + 1
        if file_changed and not dry_run:
            sf.write_text("\n".join(out_lines) + "\n")
    return changed_funcs


def run_whole_binary_sweep(bin_path: pathlib.Path, dry_run: bool = False) -> bool:
    """Run guarded --relift-reentry --all and --all trap sweeps via patch_wwise_traps.py."""
    patcher = ROOT / "tools" / "patch_wwise_traps.py"
    changed = False

    cmd_reentry = [sys.executable, str(patcher), "--relift-reentry", "--all", "--bin", str(bin_path)]
    if dry_run:
        cmd_reentry.append("--dry-run")
    print("[auto-relift] Running guarded switch/reentry sweep across all shards...")
    r1 = subprocess.run(cmd_reentry, cwd=str(ROOT), text=True, capture_output=True)
    if r1.stdout:
        print(r1.stdout, end="")
    if r1.stderr:
        print(r1.stderr, end="", file=sys.stderr)
    if r1.returncode != 0:
        raise RuntimeError(f"patch_wwise_traps.py --relift-reentry failed (rc={r1.returncode})")
    if re.search(r"\[(RELIFTED|DRY-RUN)\] [1-9]\d* function\(s\)", r1.stdout):
        changed = True

    cmd_traps = [sys.executable, str(patcher), "--all", "--bin", str(bin_path)]
    if dry_run:
        cmd_traps.append("--dry-run")
    print("[auto-relift] Running guarded standalone trap sweep across all shards...")
    r2 = subprocess.run(cmd_traps, cwd=str(ROOT), text=True, capture_output=True)
    if r2.stdout:
        print(r2.stdout, end="")
    if r2.stderr:
        print(r2.stderr, end="", file=sys.stderr)
    # patch_wwise_traps.py returns 2 when some mnemonics are still unimplemented (normal).
    if r2.returncode not in (0, 2):
        raise RuntimeError(f"patch_wwise_traps.py --all failed (rc={r2.returncode})")
    if re.search(r"\[(PATCHED|DRY-RUN)\] [1-9]\d* trap sites", r2.stdout):
        changed = True
    return changed


def rebuild_runner(jobs: int | None = None) -> None:
    """Incrementally rebuild x86_trap_runner with Homebrew PATH."""
    ncpu = jobs or (os.cpu_count() or 8)
    env = os.environ.copy()
    env["PATH"] = "/opt/homebrew/bin:/usr/local/bin:" + env.get("PATH", "")
    cmd = ["cmake", "--build", str(BUILD_DIR), "--target", "x86_trap_runner", f"-j{ncpu}"]
    print(f"[auto-relift] Building x86_trap_runner (-j{ncpu})...")
    r = subprocess.run(cmd, cwd=str(ROOT), env=env)
    if r.returncode != 0:
        raise RuntimeError(f"cmake build failed (rc={r.returncode})")


STANDALONE_TRAP_RE = re.compile(r"^\s*x86_unimplemented\(")


def compute_lift_coverage(shard_dir: pathlib.Path = SHARD_DIR) -> dict[str, int | float]:
    """Measure lifted vs remaining functions, standalone traps, and reentry fallbacks."""
    lifted_addrs: set[int] = set()
    standalone_funcs: set[int] = set()
    reentry_funcs: set[int] = set()
    standalone_sites = 0
    divzero_guards = 0
    reentry_sites = 0
    files = iter_shard_files(shard_dir)
    for sf in files:
        cur_fn: int | None = None
        for line in sf.read_text(errors="replace").splitlines():
            m = FN_HDR_RE.match(line)
            if m:
                cur_fn = int(m.group(2), 16)
                lifted_addrs.add(cur_fn)
                continue
            if cur_fn is None:
                continue
            if STANDALONE_TRAP_RE.match(line):
                standalone_sites += 1
                standalone_funcs.add(cur_fn)
            elif "x86_unimplemented(" in line:
                divzero_guards += 1
            if "x86_reentry_fallback(" in line:
                reentry_sites += 1
                reentry_funcs.add(cur_fn)
    total = len(lifted_addrs)
    remaining_funcs = len(standalone_funcs | reentry_funcs)
    clean_funcs = total - remaining_funcs
    clean_pct = (100.0 * clean_funcs / total) if total else 0.0
    rem_pct = (100.0 * remaining_funcs / total) if total else 0.0
    return {
        "shard_files": len(files),
        "total_funcs": total,
        "clean_funcs": clean_funcs,
        "remaining_funcs": remaining_funcs,
        "clean_pct": clean_pct,
        "remaining_pct": rem_pct,
        "standalone_sites": standalone_sites,
        "standalone_funcs": len(standalone_funcs),
        "divzero_guards": divzero_guards,
        "reentry_sites": reentry_sites,
        "reentry_funcs": len(reentry_funcs),
    }


def print_lift_coverage(shard_dir: pathlib.Path = SHARD_DIR) -> dict[str, int | float]:
    st = compute_lift_coverage(shard_dir)
    print(
        f"[auto-relift] Coverage: {st['clean_funcs']}/{st['total_funcs']} clean functions "
        f"({st['clean_pct']:.3f}% lifted, {st['remaining_pct']:.3f}% remaining) across {st['shard_files']} shards"
    )
    print(
        f"[auto-relift]   standalone traps: {st['standalone_sites']} site(s) in {st['standalone_funcs']} func(s) "
        f"| reentry fallbacks: {st['reentry_sites']} site(s) in {st['reentry_funcs']} func(s) "
        f"| div/idiv zero-guards: {st['divzero_guards']}"
    )
    return st


def run_closed_loop(
    bin_path: pathlib.Path,
    alarm: int,
    max_iters: int,
    dry_run: bool,
    no_build: bool,
    jobs: int | None,
) -> int:
    """Run x86_trap_runner, parse traps, auto-relift + rebuild, and repeat."""
    seen_targets: set[int] = set()
    for it in range(1, max_iters + 1):
        print(f"[auto-relift] === Iteration {it}/{max_iters}: launching x86_trap_runner (X86_ALARM={alarm}) ===")
        env = os.environ.copy()
        env["X86_ALARM"] = str(alarm)
        env["BS_CRASH_CTX"] = "1"
        env["BS_REENTRY_TRAP"] = "1"
        proc = subprocess.Popen(
            [str(RUNNER_BIN)],
            cwd=str(ROOT),
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
        )
        captured: list[str] = []
        assert proc.stdout is not None
        for line in proc.stdout:
            sys.stdout.write(line)
            captured.append(line)
        rc = proc.wait()
        parsed = parse_crash_log("".join(captured))
        raw_targets = list(dict.fromkeys(parsed["reentry"] + parsed["unimpl"] + parsed["missing"]))
        candidates = [a for a in raw_targets if a not in seen_targets]
        if not candidates:
            print(f"[auto-relift] Done after iteration {it} (runner rc={rc}; no new fixable lift targets).")
            print_lift_coverage()
            return 0
        seen_targets.update(candidates)
        print(
            "[auto-relift] Detected lift target(s): "
            + ", ".join(f"0x{a:08x}" for a in candidates)
        )
        with build_lock():
            n_changed = relift_seeded_targets(bin_path, candidates, dry_run=dry_run)
            if n_changed == 0:
                print("[auto-relift] No shard improved for detected targets; stopping loop.")
                print_lift_coverage()
                return 0
            if not dry_run and not no_build:
                rebuild_runner(jobs)
        if dry_run:
            return 0
    print(f"[auto-relift] Reached --max-iters={max_iters}; stopping.")
    print_lift_coverage()
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", type=pathlib.Path, default=DEFAULT_BIN,
                    help="Path to BioShock3 i386 Mach-O binary")
    ap.add_argument("--status", action="store_true",
                    help="Print exact lifted vs remaining coverage percentages and exit")
    ap.add_argument("--sweep", action="store_true",
                    help="Run guarded whole-binary switch/reentry and standalone trap sweeps")
    ap.add_argument("--log", type=str,
                    help="Crash log file (or '-' for stdin) to parse and seed-relift")
    ap.add_argument("--run", action="store_true",
                    help="Run x86_trap_runner in a closed auto-relift + rebuild loop")
    ap.add_argument("--alarm", type=int, default=45,
                    help="X86_ALARM seconds for --run mode (0 disables timeout; default 45)")
    ap.add_argument("--max-iters", type=int, default=8,
                    help="Max auto-relift iterations in --run mode (default 8)")
    ap.add_argument("--dry-run", action="store_true",
                    help="Report what would be relifted without modifying shards or building")
    ap.add_argument("--no-build", action="store_true",
                    help="Skip rebuilding x86_trap_runner after relifting")
    ap.add_argument("--force-build", action="store_true",
                    help="Rebuild x86_trap_runner even if no shards changed")
    ap.add_argument("-j", "--jobs", type=int, default=None,
                    help="Parallel build jobs for cmake --build")
    args = ap.parse_args(argv)

    if args.status and not args.sweep and not args.log and not args.run:
        print_lift_coverage()
        return 0

    # Default to --sweep if no mode flag was explicitly chosen.
    do_sweep = args.sweep or (not args.log and not args.run)

    any_changed = False
    if do_sweep:
        with build_lock():
            if run_whole_binary_sweep(args.bin, dry_run=args.dry_run):
                any_changed = True

    if args.log:
        log_text = sys.stdin.read() if args.log == "-" else pathlib.Path(args.log).read_text(errors="replace")
        parsed = parse_crash_log(log_text)
        targets = list(dict.fromkeys(parsed["reentry"] + parsed["unimpl"] + parsed["missing"]))
        print(
            f"[auto-relift] Parsed log: {len(parsed['reentry'])} reentry fallback(s), "
            f"{len(parsed['unimpl'])} unimplemented trap(s), {len(parsed['missing'])} missing text target(s)"
        )
        if targets:
            with build_lock():
                if relift_seeded_targets(args.bin, targets, dry_run=args.dry_run) > 0:
                    any_changed = True

    if (any_changed or args.force_build) and not args.dry_run and not args.no_build:
        with build_lock():
            rebuild_runner(args.jobs)

    if args.run:
        return run_closed_loop(
            bin_path=args.bin,
            alarm=args.alarm,
            max_iters=args.max_iters,
            dry_run=args.dry_run,
            no_build=args.no_build,
            jobs=args.jobs,
        )
    print_lift_coverage()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
