#!/usr/bin/env python3
"""
lift_cleanroom.py — Clean-room local parallel lifter from the user's Steam BioShock3 binary.

Parses LC_FUNCTION_STARTS (ULEB128 deltas) directly from the 32-bit i386 Mach-O
executable (no Ghidra server, no pre-shipped shards, no redistributed game code),
lifts all non-stub __TEXT,__text functions in parallel across CPU cores via
recomp/lift_x86.py, and writes src/recomp/x86_shards/x86_shard_NNN.c +
x86_shards_reg.c + a SHA-256 stamp file for incremental skips.
"""
from __future__ import annotations

import argparse
import collections
import concurrent.futures
import hashlib
import os
import pathlib
import re
import struct
import sys
import time
import uuid

ROOT_DIR = pathlib.Path(__file__).resolve().parent.parent
RECOMP_DIR = ROOT_DIR / "recomp"
DEFAULT_SHARD_DIR = ROOT_DIR / "src" / "recomp" / "x86_shards"
DEFAULT_BIN = pathlib.Path.home() / (
    "Library/Application Support/Steam/steamapps/common/"
    "BioShock Infinite/BioShock3.app/Contents/MacOS/BioShock3"
)
TESTED_UUID = "EBA3D8B0-01FA-39A2-A342-080CE80CBB77"

LC_SEGMENT = 0x1
LC_SYMTAB = 0x2
LC_DYSYMTAB = 0xB
LC_UUID = 0x1B
LC_FUNCTION_STARTS = 0x26
MH_MAGIC = 0xFEEDFACE

S_NON_LAZY_SYMBOL_POINTERS = 0x6
S_LAZY_SYMBOL_POINTERS = 0x7
S_SYMBOL_STUBS = 0x8
INDIRECT_SYMBOL_LOCAL = 0x80000000
INDIRECT_SYMBOL_ABS = 0x40000000
N_TYPE = 0x0E
N_UNDF = 0x0
N_SECT = 0xE

STUB_LO, STUB_HI = 0x013EC000, 0x01406000


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_macho_functions(bin_path: pathlib.Path) -> dict:
    """Extract UUID, __TEXT/__text bounds, LC_FUNCTION_STARTS VMAs, and indirect stub tables."""
    data = bin_path.read_bytes()
    if len(data) < 28:
        raise ValueError(f"File too small to be a Mach-O binary: {bin_path}")
    magic, _cputype, _cpusub, _ft, ncmds, _sz, _flags = struct.unpack_from("<7I", data, 0)
    if magic != MH_MAGIC:
        raise ValueError(f"Expected 32-bit i386 Mach-O (0xFEEDFACE), got 0x{magic:08x}: {bin_path}")

    text_vmaddr = 0x00001000
    text_sec_lo = 0x00002CD0
    text_sec_hi = 0x013EC120
    fn_starts_off = 0
    fn_starts_sz = 0
    symoff = nsyms = stroff = strsize = 0
    indirectsymoff = nindirectsyms = 0
    stub_sections: list[tuple[int, int, int, int]] = []  # (addr, size, stride, reserved1)
    macho_uuid = ""

    pos = 28
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, pos)
        if cmd == LC_UUID and cmdsize >= 24:
            macho_uuid = str(uuid.UUID(bytes=data[pos + 8 : pos + 24])).upper()
        elif cmd == LC_SYMTAB and cmdsize >= 24:
            symoff, nsyms, stroff, strsize = struct.unpack_from("<4I", data, pos + 8)
        elif cmd == LC_DYSYMTAB and cmdsize >= 64:
            indirectsymoff, nindirectsyms = struct.unpack_from("<2I", data, pos + 56)
        elif cmd == LC_SEGMENT and cmdsize >= 56:
            segname, vmaddr, vmsize, fileoff, filesize, _maxp, _initp, nsects, _sflags = (
                struct.unpack_from("<16s8I", data, pos + 8)
            )
            seg_str = segname.split(b"\x00", 1)[0].decode("ascii", errors="ignore")
            if seg_str == "__TEXT":
                text_vmaddr = vmaddr
            sec_pos = pos + 56
            for _s in range(nsects):
                (
                    s_name, _s_seg, s_addr, s_size, _s_off, _s_align,
                    _s_reloff, _s_nreloc, s_flags, s_res1, s_res2,
                ) = struct.unpack_from("<16s16s9I", data, sec_pos)
                s_str = s_name.split(b"\x00", 1)[0].decode("ascii", errors="ignore")
                if seg_str == "__TEXT" and s_str == "__text":
                    text_sec_lo = s_addr
                    text_sec_hi = s_addr + s_size
                s_type = s_flags & 0xFF
                if s_type == S_SYMBOL_STUBS and s_res2 > 0:
                    stub_sections.append((s_addr, s_size, s_res2, s_res1))
                elif s_type in (S_NON_LAZY_SYMBOL_POINTERS, S_LAZY_SYMBOL_POINTERS):
                    stub_sections.append((s_addr, s_size, 4, s_res1))
                sec_pos += 68
        elif cmd == LC_FUNCTION_STARTS and cmdsize >= 16:
            fn_starts_off, fn_starts_sz = struct.unpack_from("<II", data, pos + 8)
        pos += cmdsize

    if fn_starts_off == 0 or fn_starts_sz == 0:
        raise ValueError(f"LC_FUNCTION_STARTS missing in {bin_path}")

    # Decode ULEB128 delta-encoded function starts relative to __TEXT vmaddr.
    starts: list[int] = []
    cur = text_vmaddr
    end = fn_starts_off + fn_starts_sz
    i = fn_starts_off
    while i < end:
        val = 0
        shift = 0
        while i < end:
            b = data[i]
            i += 1
            val |= (b & 0x7F) << shift
            if (b & 0x80) == 0:
                break
            shift += 7
        if val == 0:
            break
        cur += val
        if text_sec_lo <= cur < text_sec_hi:
            starts.append(cur)

    # Derive import and internal stub tables from LC_SYMTAB + LC_DYSYMTAB indirect symbols.
    macho_import_stubs: dict[int, str] = {}
    macho_internal_stubs: dict[int, int] = {}
    if symoff and nsyms and stroff and indirectsymoff and nindirectsyms:
        for s_addr, s_size, stride, res1 in stub_sections:
            count = s_size // stride
            for j in range(count):
                idx_pos = res1 + j
                if idx_pos >= nindirectsyms:
                    break
                sym_idx = struct.unpack_from("<I", data, indirectsymoff + idx_pos * 4)[0]
                if sym_idx & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS):
                    continue
                if sym_idx >= nsyms:
                    continue
                n_strx, n_type, _n_sect, _n_desc, n_value = struct.unpack_from(
                    "<IBBHI", data, symoff + sym_idx * 12
                )
                slot_vma = s_addr + j * stride
                ntype = n_type & N_TYPE
                if ntype == N_UNDF:
                    name_start = stroff + n_strx
                    name_end = data.find(b"\x00", name_start, stroff + strsize)
                    if name_end > name_start:
                        macho_import_stubs[slot_vma] = data[name_start:name_end].decode(
                            "ascii", errors="replace"
                        )
                elif ntype == N_SECT and text_sec_lo <= n_value < text_sec_hi:
                    macho_internal_stubs[slot_vma] = n_value

    starts = sorted(set(starts))
    return {
        "uuid": macho_uuid,
        "text_vmaddr": text_vmaddr,
        "text_lo": text_sec_lo,
        "text_hi": text_sec_hi,
        "starts": starts,
        "import_stubs": macho_import_stubs,
        "internal_stubs": macho_internal_stubs,
    }


def load_or_generate_stub_tables(
    macho_import_stubs: dict[int, str],
    macho_internal_stubs: dict[int, int],
    force: bool = False,
) -> tuple[set[int], dict[int, int], dict[int, list[int]]]:
    analysis_dir = ROOT_DIR / "analysis"
    imp_file = analysis_dir / "import_stubs.txt"
    int_file = analysis_dir / "internal_stubs.txt"

    if (force or not imp_file.exists()) and macho_import_stubs:
        analysis_dir.mkdir(parents=True, exist_ok=True)
        imp_lines = [
            f"0x{vma:08x} {name}\n"
            for vma, name in sorted(macho_import_stubs.items(), key=lambda kv: (kv[1], kv[0]))
        ]
        imp_file.write_text("".join(imp_lines))

    if (force or not int_file.exists()) and macho_internal_stubs:
        analysis_dir.mkdir(parents=True, exist_ok=True)
        int_lines = [
            f"0x{svma:08x} 0x{rvma:08x}\n"
            for svma, rvma in sorted(macho_internal_stubs.items())
        ]
        int_file.write_text("".join(int_lines))

    imp_stubs: set[int] = set()
    if imp_file.exists():
        for line in imp_file.read_text().splitlines():
            p = line.split()
            if p:
                imp_stubs.add(int(p[0], 16))

    stub_to_real: dict[int, int] = {}
    real_to_stubs: dict[int, list[int]] = collections.defaultdict(list)
    if int_file.exists():
        for line in int_file.read_text().splitlines():
            p = line.split()
            if len(p) == 2:
                s, r = int(p[0], 16), int(p[1], 16)
                stub_to_real[s] = r
                real_to_stubs[r].append(s)
    return imp_stubs, stub_to_real, real_to_stubs


def scan_existing_extra_symbols() -> set[int]:
    """Exclude addresses already defined as x86_sub_XXXXXXXX in extra_shards* to avoid linker duplicates."""
    defined: set[int] = set()
    pat = re.compile(r"^void\s+x86_sub_([0-9a-fA-F]{8})\s*\(", re.M)
    for sub in ("extra_shards", "extra_shards2"):
        d = ROOT_DIR / "src" / "recomp" / sub
        if not d.is_dir():
            continue
        for cfile in d.glob("*.c"):
            for m in pat.finditer(cfile.read_text(errors="ignore")):
                defined.add(int(m.group(1), 16))
    return defined


# ── Worker process state ─────────────────────────────────────────────────────
_W_BIN = None
_W_MD = None
_W_REAL_TO_STUBS = None
_W_SHARD_DIR = None


def _init_worker(bin_path_str: str, size_map: dict[int, int],
                 real_to_stubs: dict[int, list[int]], shard_dir_str: str) -> None:
    global _W_BIN, _W_MD, _W_REAL_TO_STUBS, _W_SHARD_DIR
    sys.path.insert(0, str(RECOMP_DIR))
    import lift_x86 as L
    from capstone import Cs, CS_ARCH_X86, CS_MODE_32

    L._use_ghidra = False
    L._size_map = size_map
    _W_BIN = L.MachOBinary(pathlib.Path(bin_path_str))
    _W_MD = Cs(CS_ARCH_X86, CS_MODE_32)
    _W_MD.detail = True
    _W_REAL_TO_STUBS = real_to_stubs
    _W_SHARD_DIR = pathlib.Path(shard_dir_str)


def _lift_shard_worker(task: tuple[int, list[tuple[int, int]]]) -> tuple[int, int]:
    shard_idx, items = task
    sys.path.insert(0, str(RECOMP_DIR))
    import lift_x86 as L

    hdr = (
        "/* Auto-lifted x86 -> C (X86Cpu ESP stack) via Capstone (clean-room local build) */\n"
        '#include "recomp_runtime.h"\n'
        "#include <string.h>\n"
        "#include <math.h>\n\n"
    )
    lines = [hdr]
    for addr, size in items:
        code, _callees, _findings = L.lift_function(_W_MD, _W_BIN, addr, size, merge_policy="auto")
        lines.append(code)
    lines.append(f"void bs_register_x86_shard_{shard_idx:03d}(void) {{\n")
    for addr, _size in items:
        lines.append(f"    x86_register(0x{addr:08x}u, x86_sub_{addr:08x});\n")
        for svma in _W_REAL_TO_STUBS.get(addr, ()):
            lines.append(f"    x86_register(0x{svma:08x}u, x86_sub_{addr:08x});\n")
    lines.append("}\n")
    out_path = _W_SHARD_DIR / f"x86_shard_{shard_idx:03d}.c"
    out_path.write_text("".join(lines))
    return shard_idx, len(items)


def main() -> int:
    ap = argparse.ArgumentParser(description="Clean-room parallel local x86->C lifter for BioShock3")
    ap.add_argument("--bin", type=pathlib.Path, default=DEFAULT_BIN,
                    help="Path to the user's Steam BioShock3 i386 Mach-O executable")
    ap.add_argument("--shard-dir", type=pathlib.Path, default=DEFAULT_SHARD_DIR,
                    help="Output directory for x86_shard_NNN.c + x86_shards_reg.c")
    ap.add_argument("--shard-size", type=int, default=64,
                    help="Functions per shard file (default: 64)")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4,
                    help="Parallel worker processes (default: CPU count)")
    ap.add_argument("--force", action="store_true",
                    help="Re-lift even if the SHA-256 stamp matches")
    ap.add_argument("--dry-run", action="store_true",
                    help="Parse LC_FUNCTION_STARTS and print summary without lifting")
    args = ap.parse_args()

    if not args.bin.is_file():
        print(f"ERROR: BioShock3 binary not found: {args.bin}", file=sys.stderr)
        return 1

    t0 = time.monotonic()
    info = parse_macho_functions(args.bin)
    starts: list[int] = info["starts"]
    text_hi: int = info["text_hi"]
    macho_uuid: str = info["uuid"]

    if macho_uuid and macho_uuid != TESTED_UUID:
        print(
            f"[lift-cleanroom] warning: BioShock3 UUID {macho_uuid} differs from tested Steam build {TESTED_UUID}; proceeding anyway.",
            file=sys.stderr,
        )

    imp_stubs, stub_to_real, real_to_stubs = load_or_generate_stub_tables(
        info["import_stubs"], info["internal_stubs"], force=args.force
    )
    extra_defined = scan_existing_extra_symbols()

    # Build tight upper-bound span map from consecutive LC_FUNCTION_STARTS entries.
    # Never pad short functions (<16B, e.g. 10B tail-jump thunks like 0x003a4126)
    # past the next function start, or lift_x86 treats `jmp next_fn` as an internal
    # goto and falls off the end mid-prologue without restoring ebp/esp.
    size_map: dict[int, int] = {}
    for idx, addr in enumerate(starts):
        nxt = starts[idx + 1] if idx + 1 < len(starts) else text_hi
        span = max(nxt - addr, 1)
        size_map[addr] = min(span, 0x20000)

    funcs: list[tuple[int, int]] = []
    seen: set[int] = set()
    for raw_addr in starts:
        addr = stub_to_real.get(raw_addr, raw_addr)
        if addr in seen or addr in imp_stubs or addr in extra_defined or (STUB_LO <= addr <= STUB_HI):
            continue
        seen.add(addr)
        funcs.append((addr, size_map.get(addr, 0x200)))

    n_shards = (len(funcs) + args.shard_size - 1) // args.shard_size
    print(
        f"[lift-cleanroom] binary={args.bin} uuid={macho_uuid or 'unknown'} "
        f"functions={len(funcs)} shards={n_shards} "
        f"import_stubs={len(imp_stubs)} internal_stubs={len(stub_to_real)} "
        f"(excluded_extra={len(extra_defined)})"
    )
    if args.dry_run:
        return 0

    # Check Capstone availability before touching shard_dir.
    try:
        import capstone  # noqa: F401
    except ImportError:
        print(
            "ERROR: Python package 'capstone' is required for local lifting.\n"
            "  Run scripts/build_from_steam.sh (which manages a local venv) or install via pip install capstone.",
            file=sys.stderr,
        )
        return 1

    stamp_path = args.shard_dir / ".cleanroom_stamp"
    expected_stamp = (
        f"bin_sha256={sha256_file(args.bin)}\n"
        f"lifter_sha256={sha256_file(RECOMP_DIR / 'lift_x86.py')}\n"
        f"cleanroom_sha256={sha256_file(pathlib.Path(__file__))}\n"
        f"functions={len(funcs)}\n"
        f"shard_size={args.shard_size}\n"
    )
    if not args.force and stamp_path.is_file() and (args.shard_dir / "x86_shards_reg.c").is_file():
        if stamp_path.read_text() == expected_stamp:
            print(f"[lift-cleanroom] up to date ({len(funcs)} functions in {args.shard_dir}); skipping re-lift.")
            return 0

    args.shard_dir.mkdir(parents=True, exist_ok=True)
    # Remove any stale shard files from a previous lift with a different shard count.
    for old in args.shard_dir.glob("x86_shard_*.c"):
        old.unlink()

    tasks: list[tuple[int, list[tuple[int, int]]]] = []
    for s_idx, off in enumerate(range(0, len(funcs), args.shard_size)):
        tasks.append((s_idx, funcs[off : off + args.shard_size]))

    workers = max(1, min(args.jobs, len(tasks)))
    print(f"[lift-cleanroom] lifting {len(funcs)} functions into {len(tasks)} shards using {workers} worker(s)...")

    done_shards = 0
    with concurrent.futures.ProcessPoolExecutor(
        max_workers=workers,
        initializer=_init_worker,
        initargs=(str(args.bin), size_map, dict(real_to_stubs), str(args.shard_dir)),
    ) as ex:
        for _s_idx, _cnt in ex.map(_lift_shard_worker, tasks, chunksize=4):
            done_shards += 1
            if done_shards % 200 == 0 or done_shards == len(tasks):
                elapsed = time.monotonic() - t0
                print(f"[lift-cleanroom] progress: {done_shards}/{len(tasks)} shards ({elapsed:.1f}s)")

    reg = ["/* Auto-generated x86 shard registry (clean-room local build) */\n"]
    for s_idx in range(len(tasks)):
        reg.append(f"void bs_register_x86_shard_{s_idx:03d}(void);\n")
    reg.append("void bs_recomp_register_x86_shards(void) {\n")
    for s_idx in range(len(tasks)):
        reg.append(f"    bs_register_x86_shard_{s_idx:03d}();\n")
    reg.append("}\n")
    (args.shard_dir / "x86_shards_reg.c").write_text("".join(reg))
    stamp_path.write_text(expected_stamp)

    elapsed = time.monotonic() - t0
    print(f"[lift-cleanroom] done: {len(funcs)} functions across {len(tasks)} shards in {elapsed:.1f}s")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
