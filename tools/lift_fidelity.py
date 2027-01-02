#!/usr/bin/env python3
"""Lift-fidelity checker: verify call/jump immediates in lifted x86 shards.

The original is decoded with capstone using the same region closure as
recomp/lift_x86.py (the lifter itself); the lifted side is read from the
generated C shard.  Each flow site the lifter lowers to x86_call/x86_jmp is
compared by guest site address (recovered from the pushed return address),
with an ordered fallback for sites that do not push one.

Usage:
    python3 tools/lift_fidelity.py --fn 0x007fb4e4
    python3 tools/lift_fidelity.py --from 0x007fb4e4 --depth 3

--from BFSes over direct calls in the ORIGINAL disassembly, prints one report
line per function and a final BOOT-PATH verdict.  A callee with no x86_sub
body is resolved through the shard registry (x86_register / recomp_register):
a registered stub is ALIASED and lifted=yes; only an unregistered address is
NOLIFT.  An independent objdump spot-check compares the first two and last two
instruction bytes of up to ten audited functions against objdump's own decoding
of the same i386 slice.

Exit 0 only when mismatch == 0, truncated == 0 and NOLIFT == 0.
"""
import argparse
import collections
import pathlib
import re
import subprocess
import sys
import time
from capstone import Cs, CS_ARCH_X86, CS_MODE_32

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "recomp"))
import lift_x86 as L  # noqa: E402

SHARD_DIR = ROOT / "src" / "recomp" / "x86_shards"
EXTRA_SHARD_DIR = ROOT / "src" / "recomp" / "extra_shards"
RECOMP_DIR = ROOT / "src" / "recomp"
SIZE_MAP = ROOT / "build" / "ghidra_sizes_clean.tsv"
LIFT_LOG = ROOT / "build" / "relift_all.log"
SYMBOLS_DEMANGLED = ROOT / "analysis" / "symbols_demangled.txt"  # c++filt output
KNOWN_NAMES = {0x007fb4e4: "UGameEngine::Init"}  # docs/AGENTS.md key addresses
MAX_NODES = 300
TIMEOUT_SECONDS = 600
SPOTCHECK_LIMIT = 10

Site = collections.namedtuple("Site", "site_addr kind target")
LiftedSite = collections.namedtuple("LiftedSite", "site_addr target line")

_LITERAL_RE = re.compile(r"^0x([0-9a-fA-F]+)u?$")
_CALL_RE = re.compile(r"\bx86_(?:call|jmp)\(cpu,\s*([^;]+?)\s*\);")
_RETADDR_RE = re.compile(r"MEM32\(cpu->esp\)\s*=\s*(0x[0-9a-fA-F]+)u?\s*;")
_UNIMPLEMENTED_RE = re.compile(r"x86_unimplemented\(cpu,\s*0x[0-9a-fA-F]+u?\s*\)")
_COMMENT_PLACEHOLDER_RE = re.compile(r"/\*\s*0x[0-9a-fA-F]+:\s*[A-Za-z0-9._-]+\s*\*/")
_ONE_LINE_COMMENT_RE = re.compile(r"/\*.*?\*/")
_OBJDUMP_LINE_RE = re.compile(r"^\s*([0-9a-fA-F]+):\s+((?:[0-9a-fA-F]{2}\s+)*[0-9a-fA-F]{2})\s+(.*)$")

_X86_REGISTER_RE = re.compile(r"\bx86_register\(\s*0x([0-9a-fA-F]{8})u?\s*,\s*(x86_sub_[0-9a-fA-F]{8}[A-Za-z0-9_]*)\s*\)")
_RECOMP_REGISTER_RE = re.compile(r"\brecomp_register\(\s*0x([0-9a-fA-F]{8})u?\s*,\s*\(?\s*void\s*\*+\s*\)?\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)?\s*\)")

_DECODE_CACHE = {}
_REGISTRATION_CACHE = {}
_BODY_CACHE = {}


class FunctionNotFound(LookupError):
    """The requested address has neither a Ghidra size nor a lifted shard."""


def _format_target(value):
    parsed = value if isinstance(value, int) else int(value, 16)
    return "0x%08x" % (parsed & 0xFFFFFFFF)


def _load_sizes(path):
    sizes = {}
    for line in pathlib.Path(path).read_text().splitlines():
        parts = line.split()
        if len(parts) == 2:
            sizes[int(parts[0], 16)] = int(parts[1])
    return sizes


def _decode(address, binary=None, size_map=None):
    """Decode the same instruction region the lifter used for this function."""
    address = int(address)
    key = (address, str(binary) if binary else None)
    if key in _DECODE_CACHE:
        return _DECODE_CACHE[key]
    sizes = _load_sizes(size_map or SIZE_MAP)
    if address not in sizes:
        raise FunctionNotFound("no Ghidra size for 0x%08x" % address)
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    obj = L.MachOBinary(pathlib.Path(binary) if binary else L.DEFAULT_BIN)
    insns, pic_jt, _tables, _merged, _notes = L._build_region(
        md, obj, address, sizes[address])
    if not insns:
        raise FunctionNotFound("empty region for 0x%08x" % address)
    result = (md, insns, set(pic_jt))
    _DECODE_CACHE[key] = result
    return result


def orig_targets(address, binary=None, size_map=None):
    """Ordered sites the original lowers to x86_call / x86_jmp in the shard.

    Includes out-of-body conditional jumps (the lifter lowers those to calls)
    and indirect calls/jumps.  Intra-function gotos and the call-next-PC EIP
    idiom are excluded because the emitter does not emit x86_call for them.
    """
    _md, insns, jump_tables = _decode(address, binary, size_map)
    body_addrs = {ins.address for ins in insns}
    sites = []
    for ins in insns:
        kind = L._flow_kind(ins)
        if kind not in ("call", "jmp", "jcc") or not ins.operands:
            continue
        operand = ins.operands[0]
        if operand.type == L.X86_OP_IMM:
            target = operand.imm & 0xFFFFFFFF
            if kind == "call":
                if target == ins.address + ins.size:  # call next PC (EIP idiom)
                    continue
            elif target in body_addrs:  # intra-function goto, not an x86_call
                continue
            sites.append(Site(ins.address, kind, _format_target(target)))
        elif kind == "call" or (kind == "jmp" and ins.address not in jump_tables):
            sites.append(Site(ins.address, kind, "indirect"))
    return sites


def _find_shard_body(address, shard_dir=None):
    """Return (path, body_lines) for exactly void x86_sub_<address>(X86Cpu*)."""
    shard_dir = pathlib.Path(shard_dir or SHARD_DIR)
    address = int(address)
    cache_key = (address, str(shard_dir))
    if cache_key in _BODY_CACHE:
        return _BODY_CACHE[cache_key]
    needle = ("x86_sub_%08x" % address).encode("ascii")
    signature = re.compile(r"^\s*void\s+x86_sub_%08x\s*\(" % address)
    for path in sorted(shard_dir.glob("x86_shard_[0-9]*.c")):
        data = path.read_bytes()
        if needle not in data:
            continue
        lines = data.decode("utf-8", errors="replace").splitlines()
        start = next((i for i, line in enumerate(lines)
                      if signature.match(line)), None)
        if start is None:
            continue
        depth = 0
        for index in range(start, len(lines)):
            code = _ONE_LINE_COMMENT_RE.sub("", lines[index])
            depth += code.count("{") - code.count("}")
            if index > start and depth <= 0:
                result = (path, lines[start:index + 1])
                _BODY_CACHE[cache_key] = result
                return result
        raise FunctionNotFound("unterminated shard body for 0x%08x" % address)
    raise FunctionNotFound("0x%08x" % address)


def lifted_targets(address, shard_dir=None, binary=None, size_map=None):
    """Return (sites, truncation_markers) from the generated shard function.

    A site address is recovered from the MEM32(cpu->esp) = next-PC line the
    emitter writes immediately before the call; sites without one fall back to
    ordered pairing in compare().  Truncation markers are the shard's
    x86_unimplemented traps and modelled-instruction comments.
    """
    address = int(address)
    _md, insns, _jump_tables = _decode(address, binary, size_map)
    next_pc_to_site = {ins.address + ins.size: ins.address for ins in insns}
    path, body = _find_shard_body(address, shard_dir)
    sites = []
    pending_next_pc = None
    for line_number, line in enumerate(body, 1):
        return_address = _RETADDR_RE.search(line)
        if return_address:
            pending_next_pc = int(return_address.group(1), 16)
        call = _CALL_RE.search(line)
        if not call:
            continue
        argument = call.group(1).strip()
        literal = _LITERAL_RE.match(argument)
        target = (_format_target(literal.group(1)) if literal else "indirect")
        sites.append(LiftedSite(next_pc_to_site.get(pending_next_pc),
                                target, line_number))
        pending_next_pc = None
    markers = []
    for line_number, line in enumerate(body, 1):
        if _UNIMPLEMENTED_RE.search(line) or _COMMENT_PLACEHOLDER_RE.search(line):
            markers.append("%s:%d: %s" % (path.name, line_number, line.strip()))
    return sites, markers


def truncation_log_markers(address, log_path=None):
    """Count canonical lift-time TRUNCATED lines for this address."""
    log_path = pathlib.Path(log_path or LIFT_LOG)
    if not log_path.exists():
        return []
    pattern = re.compile(r"\[lift\]\s+TRUNCATED\s+0x%08x\b" % int(address))
    return [line for line in log_path.read_text(errors="replace").splitlines()
            if pattern.search(line)]


def compare(original, lifted, truncated=()):
    """Pair original and lifted flow sites; return (rows, counts).

    Rows are (orig_target, lifted_target, MATCH|MISMATCH).  sites counts every
    compared row, including a site present on only one side.
    """
    by_address = {site.site_addr: site for site in original
                  if site.site_addr is not None}
    matched = {}
    extras = []
    for lifted_site in lifted:
        key = lifted_site.site_addr
        if key is not None and key in by_address and key not in matched:
            matched[key] = lifted_site
        else:
            extras.append(lifted_site)
    rows = []
    for orig_site in original:
        lifted_site = matched.get(orig_site.site_addr)
        if lifted_site is None and extras:
            lifted_site = extras.pop(0)
        if lifted_site is None:
            rows.append((orig_site.target, "-", "MISMATCH"))
            continue
        verdict = ("MATCH" if orig_site.target.lower() == lifted_site.target.lower()
                   else "MISMATCH")
        rows.append((orig_site.target, lifted_site.target, verdict))
    for lifted_site in extras:
        rows.append(("-", lifted_site.target, "MISMATCH"))
    matches = sum(1 for _orig, _lifted, verdict in rows if verdict == "MATCH")
    counts = collections.OrderedDict(
        (("sites", len(rows)), ("match", matches),
         ("mismatch", len(rows) - matches), ("truncated", len(truncated))))
    return rows, counts


def load_symbol_names(path=None):
    """Map guest address -> demangled name (analysis/symbols_demangled.txt is c++filt output)."""
    names = {}
    for line in pathlib.Path(path or SYMBOLS_DEMANGLED).read_text(errors="replace").splitlines():
        parts = line.split(None, 2)
        if len(parts) == 3 and re.fullmatch(r"[0-9a-fA-F]+", parts[0]):
            names[int(parts[0], 16)] = parts[2].strip()
    return names


def registered_alias(address, args):
    """Return (alias_name, file, line) registered for a guest address, or None.

    Shard trees use x86_register(0xADDR, x86_sub_<other>); top-level recomp
    files use recomp_register(0xADDR, (void*)thunk_...).  Both spellings mean
    the guest VMA has an implementation, so neither is a missing lift.
    """
    cache_key = str(args.shard_dir or SHARD_DIR)
    if cache_key not in _REGISTRATION_CACHE:
        index = {}
        directories = [pathlib.Path(cache_key)]
        if EXTRA_SHARD_DIR.exists():
            directories.append(EXTRA_SHARD_DIR)
        for directory in directories:
            for path in sorted(directory.glob("*.c")):
                for line_number, line in enumerate(
                        path.read_text(errors="replace").splitlines(), 1):
                    match = _X86_REGISTER_RE.search(line)
                    if match:
                        index.setdefault(int(match.group(1), 16),
                                         (match.group(2), path.name, line_number))
        for path in sorted(RECOMP_DIR.glob("*.c")):
            for line_number, line in enumerate(
                    path.read_text(errors="replace").splitlines(), 1):
                match = _RECOMP_REGISTER_RE.search(line)
                if match:
                    index.setdefault(int(match.group(1), 16),
                                     (match.group(2), path.name, line_number))
        _REGISTRATION_CACHE[cache_key] = index
    return _REGISTRATION_CACHE[cache_key].get(int(address))


def audit_function(address, args):
    """Return (record, direct_call_targets) for one boot-graph node.

    A node with neither a lifted body nor a registry alias is lifted=no; its
    original call sites must not be counted as fidelity mismatches.  A
    registered stub is lifted=yes; an x86_sub alias is audited against the
    function it was lifted from.
    """
    alias = registered_alias(address, args)
    try:
        original = orig_targets(address, args.bin, args.size_map)
        callees = [int(site.target, 16) for site in original
                   if site.kind == "call" and site.target.startswith("0x")]
    except FunctionNotFound:
        original = None
        callees = []
    try:
        lifted, markers = lifted_targets(
            address, args.shard_dir, args.bin, args.size_map)
        lifted_present = True
    except FunctionNotFound:
        lifted, markers = [], []
        lifted_present = False
    markers += truncation_log_markers(address, args.lift_log)
    alias_name = alias[0] if alias else None
    aliased = False
    if not lifted_present and alias is not None:
        lifted_present = True
        aliased = True
        counts = {"sites": 0, "match": 0, "mismatch": 0,
                  "truncated": len(markers)}
        if alias_name.startswith("x86_sub_"):
            alias_match = re.match(r"x86_sub_([0-9a-fA-F]{8})", alias_name)
            if alias_match:
                alias_address = int(alias_match.group(1), 16)
                try:
                    alias_original = orig_targets(
                        alias_address, args.bin, args.size_map)
                    alias_lifted, alias_markers = lifted_targets(
                        alias_address, args.shard_dir, args.bin, args.size_map)
                    alias_markers += truncation_log_markers(
                        alias_address, args.lift_log)
                    _rows, counts = compare(
                        alias_original, alias_lifted, alias_markers)
                except FunctionNotFound:
                    pass
    elif original is not None and lifted_present:
        _rows, counts = compare(original, lifted, markers)
    else:
        counts = {"sites": 0, "match": 0, "mismatch": 0,
                  "truncated": len(markers)}
    return {
        "address": address,
        "sites": counts["sites"],
        "match": counts["match"],
        "mismatch": counts["mismatch"],
        "truncated": counts["truncated"],
        "lifted": lifted_present and (original is not None or aliased),
        "aliased": aliased,
        "alias": alias_name if aliased else None,
    }, callees


def walk_boot_graph(root, depth, args):
    """BFS the original disassembly's direct calls, bounded by nodes and time."""
    names = load_symbol_names()
    queue = collections.deque([(root, 0)])
    seen = {root}
    records = []
    capped = False
    deadline = time.monotonic() + args.timeout
    while queue:
        if len(records) >= args.max_nodes or time.monotonic() >= deadline:
            capped = True
            break
        address, node_depth = queue.popleft()
        record, callees = audit_function(address, args)
        record["name"] = KNOWN_NAMES.get(address, names.get(address, "-"))
        records.append(record)
        if node_depth >= depth:
            continue
        for target in callees:
            if target not in seen:
                seen.add(target)
                queue.append((target, node_depth + 1))
    return records, capped


def objdump_instruction_bytes(binary, address, size):
    """Decode one instruction at address with objdump, independently of capstone."""
    try:
        result = subprocess.run(
            ["objdump", "-d", "--arch=i386",
             "--start-address=" + hex(address),
             "--stop-address=" + hex(address + size), str(binary)],
            text=True, capture_output=True)
    except OSError:
        return None
    for line in result.stdout.splitlines():
        match = _OBJDUMP_LINE_RE.match(line)
        if match and int(match.group(1), 16) == address:
            return [byte.lower() for byte in match.group(2).split()]
    return None


def objdump_spotcheck(addresses, args):
    """Cross-check first/last two instruction bytes on up to ten functions."""
    agree = 0
    unparsed = []
    disagree = []
    for address in addresses[:SPOTCHECK_LIMIT]:
        try:
            _md, insns, _jump_tables = _decode(address, args.bin, args.size_map)
        except FunctionNotFound:
            unparsed.append("0x%08x: no capstone decode" % address)
            continue
        if len(insns) < 4:
            unparsed.append("0x%08x: fewer than four instructions" % address)
            continue
        all_agree = True
        for insn in insns[:2] + insns[-2:]:
            expected = [byte.lower() for byte in insn.bytes.hex(" ").split()]
            actual = objdump_instruction_bytes(
                args.bin or L.DEFAULT_BIN, insn.address, insn.size)
            if actual is None:
                unparsed.append("0x%08x@0x%08x: no objdump line"
                                % (address, insn.address))
                all_agree = False
                break
            if actual != expected:
                disagree.append("0x%08x@0x%08x: capstone=%s objdump=%s"
                                % (address, insn.address,
                                   " ".join(expected), " ".join(actual)))
                all_agree = False
                break
        if all_agree:
            agree += 1
    checked = len(addresses[:SPOTCHECK_LIMIT])
    return agree, checked, unparsed, disagree


def run_boot_path(args):
    try:
        root = int(args.from_address, 16)
    except ValueError:
        print("ERROR invalid --from: %s" % args.from_address, file=sys.stderr)
        return 2
    if args.depth < 1 or args.max_nodes < 1 or args.timeout < 1:
        print("ERROR --depth, --max-nodes and --timeout must be positive",
              file=sys.stderr)
        return 2
    try:
        _decode(root, args.bin, args.size_map)
    except FunctionNotFound:
        print("ERROR function not found 0x%08x" % root, file=sys.stderr)
        return 2
    records, capped = walk_boot_graph(root, args.depth, args)
    for record in records:
        alias_suffix = (" alias=" + record["alias"]) if record["alias"] else ""
        print("fn=0x%08x name=%s sites=%d match=%d mismatch=%d truncated=%d lifted=%s%s"
              % (record["address"], record["name"], record["sites"],
                 record["match"], record["mismatch"], record["truncated"],
                 "yes" if record["lifted"] else "no", alias_suffix))
    agree, checked, unparsed, disagree = objdump_spotcheck(
        [record["address"] for record in records
         if record["lifted"] and not record["aliased"]], args)
    if unparsed or disagree or checked < SPOTCHECK_LIMIT:
        print("objdump_spotcheck_detail: checked=%d/%d agree=%d unparsed=%d disagree=%d"
              % (checked, SPOTCHECK_LIMIT, agree, len(unparsed), len(disagree)),
              file=sys.stderr)
        for detail in unparsed + disagree:
            print("  " + detail, file=sys.stderr)
    total_mismatch = sum(record["mismatch"] for record in records)
    total_truncated = sum(record["truncated"] for record in records)
    nolift = sum(1 for record in records if not record["lifted"])
    aliased = sum(1 for record in records if record["aliased"])
    print("BOOT-PATH MISMATCH=%d TRUNCATED=%d ALIASED=%d NOLIFT=%d NODES=%d CAPPED=%s "
          "objdump_spotcheck=%d/10 agree"
          % (total_mismatch, total_truncated, aliased, nolift, len(records),
             "yes" if capped else "no", agree))
    return 1 if total_mismatch or total_truncated or nolift else 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--fn", help="audit one guest function, e.g. 0x007fb4e4")
    mode.add_argument("--from", dest="from_address",
                      help="BFS boot call graph from this guest address")
    parser.add_argument("--depth", type=int, default=1,
                        help="maximum BFS depth for --from (default: 1)")
    parser.add_argument("--max-nodes", type=int, default=MAX_NODES,
                        help="cap audited functions (default: 300)")
    parser.add_argument("--timeout", type=int, default=TIMEOUT_SECONDS,
                        help="BFS wall-time budget in seconds (default: 600)")
    parser.add_argument("--bin", default=None, help="override the shipped Mach-O")
    parser.add_argument("--size-map", default=None,
                        help="override build/ghidra_sizes_clean.tsv")
    parser.add_argument("--shard-dir", default=None,
                        help="override src/recomp/x86_shards")
    parser.add_argument("--lift-log", default=None,
                        help="override build/relift_all.log")
    args = parser.parse_args(argv)
    if args.from_address is not None:
        return run_boot_path(args)
    try:
        address = int(args.fn, 16)
    except ValueError:
        print("ERROR invalid --fn: %s" % args.fn, file=sys.stderr)
        return 2
    try:
        original = orig_targets(address, args.bin, args.size_map)
        lifted, markers = lifted_targets(
            address, args.shard_dir, args.bin, args.size_map)
    except FunctionNotFound:
        print("ERROR function not found 0x%08x" % address, file=sys.stderr)
        return 2
    markers += truncation_log_markers(address, args.lift_log)
    rows, counts = compare(original, lifted, markers)
    for orig_target, lifted_target, verdict in rows:
        print("%s %s %s" % (orig_target, lifted_target, verdict))
    print("SUMMARY sites=%d match=%d mismatch=%d truncated=%d" %
          (counts["sites"], counts["match"], counts["mismatch"], counts["truncated"]))
    return 0 if counts["mismatch"] == 0 and counts["truncated"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
