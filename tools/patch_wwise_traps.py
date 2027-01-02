#!/usr/bin/env python3
"""Patch remaining standalone x86_unimplemented() traps and unresolved PIC switches in Wwise shards.

Default mode:
  Scans src/recomp/x86_shards/x86_shard_*.c for standalone lines of the form:
      x86_unimplemented(cpu, 0xXXXXXXXXu); return;
  within the Wwise address ranges (skipping inline div/idiv zero-guards), disassembles
  the single instruction from BioShock3 via Capstone, lifts it through recomp/lift_x86.py,
  and patches the shard file in place.

--relift-reentry mode:
  Finds Wwise functions that currently contain x86_reentry_fallback(cpu, _re); (unresolved
  hoisted/spilled PIC switch tables such as 0x00155da0), re-lifts each function using the
  updated recomp/lift_x86.py, and replaces its body in place when the switch table resolves.
"""
import argparse
import bisect
import collections
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "recomp"))
sys.path.insert(0, str(ROOT / "tools"))
import lift_x86 as L  # noqa: E402
from auto_relift import accept_relifted_body, is_standalone_unimpl, resolve_default_bin  # noqa: E402

WWISE_RANGES = (
    (0x00130000, 0x00240000),
    (0x00D00000, 0x00D20000),
    (0x00EB0000, 0x00EE0000),
)

TRAP_RE = re.compile(r"^(\s*)x86_unimplemented\(cpu, 0x([0-9a-fA-F]+)u\); return;\s*$")
FN_HDR_RE = re.compile(r"^void (x86_sub_([0-9a-fA-F]{8})[a-zA-Z0-9_]*)\(X86Cpu\* cpu\) \{$", re.M)


def collect_all_shard_files() -> list[pathlib.Path]:
    """Return all lifted shard C files across x86_shards, extra_shards, and extra_shards2."""
    recomp = ROOT / "src" / "recomp"
    files: list[pathlib.Path] = []
    files.extend(sorted((recomp / "x86_shards").glob("x86_shard_*.c")))
    for extra in ("extra_shards", "extra_shards2"):
        ed = recomp / extra
        if ed.is_dir():
            files.extend(sorted(p for p in ed.glob("*.c") if not p.name.endswith("_reg.c")))
    return files


class FakeBin:
    def __init__(self, vma: int, blob: bytes):
        self.vma = vma
        self.blob = blob

    def has_vma(self, a: int) -> bool:
        return self.vma <= a < self.vma + len(self.blob)

    def read_bytes(self, a: int, n: int) -> bytes:
        off = a - self.vma
        return self.blob[off:off + n]


def in_wwise_range(vma: int) -> bool:
    return any(lo <= vma < hi for lo, hi in WWISE_RANGES)


def lift_single_insn(md: L.Cs, bin_obj: L.MachOBinary, vma: int):
    raw = bin_obj.read_bytes(vma, 16)
    insns = list(md.disasm(raw, vma, count=1))
    if not insns:
        return None, None, "disasm failed"
    ins = insns[0]
    blob = bytes(ins.bytes) + b"\xc3"
    code, _callees, _findings = L.lift_function(md, FakeBin(vma, blob), vma, len(blob))
    lines = code.splitlines()
    if (
        len(lines) < 5
        or not lines[0].startswith("void x86_sub_")
        or not lines[1].strip().startswith("uint32_t tmp32 = 0;")
        or lines[-3:] != ["    cpu->esp += 4u;", "    return;", "}"]
    ):
        return ins, None, f"unexpected lift_function shape ({len(lines)} lines)"
    body = [ln.strip() for ln in lines[2:-3] if ln.strip()]
    # Allow inline div/idiv zero-guards (`{ ... if (_d == 0u) { x86_unimplemented(...); return; } ... }`),
    # rejecting only standalone unimplemented traps.
    if any(is_standalone_unimpl(ln) for ln in body):
        return ins, None, "still unimplemented"
    return ins, body, None


def relift_reentry_functions(md: L.Cs, bin_obj: L.MachOBinary, shard_files: list[pathlib.Path],
                             all_ranges: bool, dry_run: bool) -> int:
    # Collect main x86_shards starts for function spans so interior ad-hoc entries in
    # extra_shards/extra_shards2 (e.g. 0x00146e86 inside 0x001467d0) never truncate a body.
    all_starts: list[int] = []
    main_starts: list[int] = []
    candidate_files: list[pathlib.Path] = []
    for sf in shard_files:
        txt = sf.read_text()
        is_main = sf.parent.name == "x86_shards"
        for m in FN_HDR_RE.finditer(txt):
            addr = int(m.group(2), 16)
            all_starts.append(addr)
            if is_main:
                main_starts.append(addr)
        if "x86_reentry_fallback(cpu, _re);" in txt:
            candidate_files.append(sf)
    span_starts = sorted(set(main_starts or all_starts))

    relifted = 0
    kept = 0
    files_modified = 0
    for sf in candidate_files:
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
            if (all_ranges or in_wwise_range(fn_addr)) and any(
                "x86_reentry_fallback(cpu, _re);" in ln for ln in fn_block
            ):
                idx = bisect.bisect_right(span_starts, fn_addr)
                span = (span_starts[idx] - fn_addr) if idx < len(span_starts) else 0x400
                size = min(max(span, 0x40), 0x20000)
                fn_text = "\n".join(fn_block)
                code, _callees, _findings = L.lift_function(md, bin_obj, fn_addr, size)
                if orig_name != f"x86_sub_{fn_addr:08x}":
                    code = code.replace(
                        f"void x86_sub_{fn_addr:08x}(X86Cpu* cpu) {{",
                        f"void {orig_name}(X86Cpu* cpu) {{",
                        1,
                    )
                new_sw = code.count("switch (_jt)")
                old_sw = fn_text.count("switch (_jt)")
                new_lbls = set(re.findall(r"^L_[0-9a-f]{8}:;", code, re.M))
                old_lbls = set(re.findall(r"^L_[0-9a-f]{8}:;", fn_text, re.M))
                if accept_relifted_body(fn_text, code):
                    print(f"[RELIFTED] {sf.name} {orig_name} (size=0x{size:x}, switches {old_sw}->{new_sw}, labels {len(old_lbls)}->{len(new_lbls)})")
                    out_lines.extend(code.rstrip("\n").splitlines())
                    relifted += 1
                    file_changed = True
                else:
                    print(f"[KEPT]     {sf.name} 0x{fn_addr:08x} (size=0x{size:x}, switches={old_sw}->{new_sw}, labels={len(old_lbls)}->{len(new_lbls)})")
                    out_lines.extend(fn_block)
                    kept += 1
            else:
                out_lines.extend(fn_block)
            i = j + 1

        if file_changed:
            files_modified += 1
            if not dry_run:
                sf.write_text("\n".join(out_lines) + "\n")

    mode = "DRY-RUN" if dry_run else "RELIFTED"
    print(f"[{mode}] {relifted} function(s) across {files_modified} shard file(s) ({kept} kept)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", type=pathlib.Path, default=resolve_default_bin(),
                    help="Path to BioShock3 i386 Mach-O binary")
    ap.add_argument("--dry-run", action="store_true",
                    help="Report what would be patched without modifying shard files")
    ap.add_argument("--all", action="store_true",
                    help="Apply across all address ranges, not only Wwise")
    ap.add_argument("--relift-reentry", action="store_true",
                    help="Re-lift Wwise functions that contain x86_reentry_fallback")
    args = ap.parse_args()

    if not args.bin.exists():
        print(f"ERROR: binary not found: {args.bin}", file=sys.stderr)
        return 1

    bin_obj = L.MachOBinary(args.bin)
    md = L.Cs(L.CS_ARCH_X86, L.CS_MODE_32)
    md.detail = True

    shard_files = collect_all_shard_files()

    if args.relift_reentry:
        return relift_reentry_functions(md, bin_obj, shard_files, args.all, args.dry_run)

    patched_total = 0
    files_modified = 0
    patched_by_mnem = collections.Counter()
    skipped = []

    for sf in shard_files:
        orig_lines = sf.read_text().splitlines()
        new_lines = []
        file_changed = False
        for line in orig_lines:
            m = TRAP_RE.match(line)
            if not m:
                new_lines.append(line)
                continue
            indent, hex_vma = m.group(1), m.group(2)
            vma = int(hex_vma, 16)
            if not args.all and not in_wwise_range(vma):
                new_lines.append(line)
                continue
            ins, body, err = lift_single_insn(md, bin_obj, vma)
            if err is not None:
                mnem = f"{ins.mnemonic} {ins.op_str}".strip() if ins else "?"
                skipped.append((sf.name, vma, mnem, err))
                new_lines.append(line)
                continue
            comment = f"{indent}/* 0x{vma:08x}: {ins.mnemonic} {ins.op_str} */".rstrip()
            new_lines.append(comment)
            if body:
                for b in body:
                    new_lines.append(f"{indent}{b}")
            else:
                new_lines.append(f"{indent}(void)0;")
            patched_total += 1
            patched_by_mnem[ins.mnemonic] += 1
            file_changed = True

        if file_changed:
            files_modified += 1
            if not args.dry_run:
                sf.write_text("\n".join(new_lines) + "\n")

    mode = "DRY-RUN" if args.dry_run else "PATCHED"
    print(f"[{mode}] {patched_total} trap sites across {files_modified} shard files")
    for mnem, cnt in patched_by_mnem.most_common():
        print(f"  {cnt:4d}  {mnem}")
    if skipped:
        by_m = collections.Counter()
        sample = {}
        for fname, vma, mnem, err in skipped:
            m_tok = mnem.split()[0] if mnem else "?"
            by_m[m_tok] += 1
            sample.setdefault(m_tok, f"{fname} 0x{vma:08x}: {mnem}")
        print(f"[SKIPPED] {len(skipped)} sites ({len(by_m)} distinct mnemonics):")
        for m_tok, cnt in by_m.most_common():
            print(f"  {cnt:4d}  {m_tok:14s}  e.g. {sample[m_tok]}")
    return 0 if not skipped else 2


if __name__ == "__main__":
    raise SystemExit(main())
