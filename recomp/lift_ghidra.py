#!/usr/bin/env python3
"""
lift_ghidra.py — Stage R6 GhidraMCP -> ARM64 C Static Recompilation Lifter

Features:
  - Fetches decompiled C from GhidraMCP (http://127.0.0.1:8089/get_functions)
  - Normalizes DAT_* globals, PTR_* GOT slots, __thiscall/__regparm3, and
    indirect/vtable calls ((**(code **)(...))(...) / (*pcVar)(...)) -> recomp_callN
  - Supports demand-driven BFS (--bfs <hex> --max-funcs <N>) and sharded output
    (--shard-dir <dir> --shard-size <S>) for ThinLTO static libraries.
"""
import argparse
import collections
import json
import pathlib
import re
import urllib.parse
import urllib.request

GHIDRA_URL = "http://127.0.0.1:8089"
ROOT_DIR = pathlib.Path(__file__).resolve().parent.parent
SYMBOLS_TXT = ROOT_DIR / "analysis" / "symbols_demangled.txt"
STUBS_TXT = ROOT_DIR / "analysis" / "import_stubs.txt"
CALL_CONV_RE = re.compile(r"\b(__cdecl|__thiscall|__stdcall|__regparm1|__regparm2|__regparm3|__fastcall)\b\s*")
FUN_REF_RE = re.compile(r"\bFUN_([0-9a-fA-F]{8})\b")
_CPP_SYMS: dict[str, int] | None = None
_IMP_SYMS: dict[str, int] | None = None


def _load_import_stubs() -> dict[str, int]:
    global _IMP_SYMS
    if _IMP_SYMS is not None:
        return _IMP_SYMS
    stubs: dict[str, int] = {}
    if STUBS_TXT.exists():
        for line in STUBS_TXT.read_text().splitlines():
            parts = line.split()
            if len(parts) == 2:
                stubs[parts[1]] = int(parts[0], 16)
    _IMP_SYMS = stubs
    return stubs


def _load_cpp_symbols() -> dict[str, int]:
    global _CPP_SYMS
    if _CPP_SYMS is not None:
        return _CPP_SYMS
    syms: dict[str, int] = {}
    if SYMBOLS_TXT.exists():
        for line in SYMBOLS_TXT.read_text(errors="ignore").splitlines():
            parts = line.split(None, 2)
            if len(parts) == 3 and parts[1] in ("T", "t", "W", "w"):
                sig = parts[2]
                paren = sig.find("(")
                name = sig[:paren] if paren > 0 else sig
                if "::" in name and name not in syms:
                    syms[name] = int(parts[0], 16)
    _CPP_SYMS = syms
    return syms


def fetch_decompiled(addr_hex: str) -> dict:
    q = urllib.parse.urlencode({"function": addr_hex, "fields": "signature,decompiled_code"})
    url = f"{GHIDRA_URL}/get_functions?{q}"
    with urllib.request.urlopen(url, timeout=15) as resp:
        return json.loads(resp.read().decode("utf-8"))


def _find_matching_paren(s: str, open_idx: int) -> int:
    depth = 0
    for i in range(open_idx, len(s)):
        if s[i] == "(":
            depth += 1
        elif s[i] == ")":
            depth -= 1
            if depth == 0:
                return i
    return -1


def _split_args(arg_str: str) -> list[str]:
    s = arg_str.strip()
    if not s:
        return []
    args, cur, depth = [], [], 0
    for ch in s:
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        elif ch == "," and depth == 0:
            args.append("".join(cur).strip())
            cur = []
            continue
        cur.append(ch)
    if cur:
        args.append("".join(cur).strip())
    return args


def _format_recomp_call(target_expr: str, arg_str: str) -> str:
    args = _split_args(arg_str)
    n = min(len(args), 6)
    cast_args = [f"(uintptr_t)({a})" for a in args[:n]]
    return f"recomp_call{n}(" + ", ".join([target_expr] + cast_args) + ")"


def _rewrite_calls(code: str) -> str:
    """Normalize indirect/vtable calls and direct FUN_xxxxxxxx(args) -> recomp_callN."""
    patterns = [
        (re.compile(r"\(\*\*\(code \*\*\)\("), "vtable"),
        (re.compile(r"\(\*\(code \*\)MEMPTR\("), "code_memptr"),
        (re.compile(r"\(\*(pcVar\d+|code\d*|fn_\w+)\)\("), "fnptr"),
        (re.compile(r"\bFUN_([0-9a-fA-F]{8})\s*\("), "direct"),
    ]
    out = code
    for pat, kind in patterns:
        res, pos = [], 0
        while True:
            m = pat.search(out, pos)
            if not m:
                res.append(out[pos:])
                break
            res.append(out[pos:m.start()])
            if kind == "vtable":
                expr_end = _find_matching_paren(out, m.end() - 1)
                if expr_end < 0 or expr_end + 1 >= len(out) or out[expr_end + 1] != ")":
                    res.append(out[m.start():m.end()])
                    pos = m.end()
                    continue
                target_expr = f"MEM32((uint32_t)(uintptr_t)({out[m.end():expr_end]}))"
                call_open = expr_end + 2
                while call_open < len(out) and out[call_open].isspace():
                    call_open += 1
            elif kind == "code_memptr":
                expr_end = _find_matching_paren(out, m.end() - 1)
                if expr_end < 0 or expr_end + 1 >= len(out) or out[expr_end + 1] != ")":
                    res.append(out[m.start():m.end()])
                    pos = m.end()
                    continue
                target_expr = f"(uint32_t)(uintptr_t)({out[m.end():expr_end]})"
                call_open = expr_end + 2
                while call_open < len(out) and out[call_open].isspace():
                    call_open += 1
            elif kind == "fnptr":
                target_expr = f"(uint32_t)(uintptr_t)({m.group(1)})"
                call_open = m.end() - 1
            else:
                target_expr = f"0x{m.group(1).lower()}u"
                call_open = m.end() - 1

            if call_open >= len(out) or out[call_open] != "(":
                res.append(out[m.start():m.end()])
                pos = m.end()
                continue
            call_close = _find_matching_paren(out, call_open)
            if call_close < 0:
                res.append(out[m.start():m.end()])
                pos = m.end()
                continue

            res.append(_format_recomp_call(target_expr, out[call_open + 1:call_close]))
            pos = call_close + 1
        out = "".join(res)
    return out


def _rewrite_cpp_calls(code: str) -> str:
    syms = _load_cpp_symbols()
    if not syms:
        return code
    pat = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*(?:<[^;{}()]+>)?\s*::\s*(?:operator[^\s(]+|[~A-Za-z0-9_]+))\s*\(")
    res, pos = [], 0
    while True:
        m = pat.search(code, pos)
        if not m:
            res.append(code[pos:])
            break
        raw_name = re.sub(r"\s*::\s*", "::", m.group(1))
        short_name = raw_name
        while "<" in short_name and ">" in short_name:
            nxt = re.sub(r"<[^<>]*>", "", short_name)
            if nxt == short_name:
                break
            short_name = nxt
        vma = syms.get(raw_name) or syms.get(short_name)
        call_open = m.end() - 1
        call_close = _find_matching_paren(code, call_open)
        if call_close < 0:
            res.append(code[pos:m.end()])
            pos = m.end()
            continue
        res.append(code[pos:m.start()])
        if vma is None:
            res.append("0u /* unmapped cpp: " + short_name.replace("*/", "") + " */")
        else:
            res.append(_format_recomp_call(f"0x{vma:08x}u", code[call_open + 1:call_close]))
        pos = call_close + 1
    return "".join(res)


def _sanitize_c_ident(name: str) -> str:
    s = re.sub(r"[^A-Za-z0-9_]", "_", name)
    return f"recomp_{s}" if not s.startswith("recomp_") else s


def _rewrite_import_calls(code: str) -> str:
    stubs = _load_import_stubs()
    if not stubs:
        return code
    pat = re.compile(r"\b(_[A-Za-z0-9_$]+)\s*\(")
    res, pos = [], 0
    while True:
        m = pat.search(code, pos)
        if not m:
            res.append(code[pos:])
            break
        vma = stubs.get(m.group(1))
        if vma is None:
            res.append(code[pos:m.end()])
            pos = m.end()
            continue
        call_open = m.end() - 1
        call_close = _find_matching_paren(code, call_open)
        if call_close < 0:
            res.append(code[pos:m.end()])
            pos = m.end()
            continue
        res.append(code[pos:m.start()])
        res.append(_format_recomp_call(f"0x{vma:08x}u", code[call_open + 1:call_close]))
        pos = call_close + 1
    return "".join(res)


def rewrite_ghidra_c(code: str, fn_name: str) -> tuple[str, str]:
    out = CALL_CONV_RE.sub("", code)
    sig_m = re.search(r"(?m)^([A-Za-z_][A-Za-z0-9_* ]*\s+)([A-Za-z_][A-Za-z0-9_]*(?:::(?:operator[^\s(]+|[~A-Za-z0-9_]+))?)\s*\(([^)]*)\)", out)
    def_name = sig_m.group(2) if sig_m else fn_name
    c_name = _sanitize_c_ident(def_name)
    if sig_m:
        ret_t = sig_m.group(1).strip()
        if ret_t in ("undefined4", "int", "uint", "undefined"):
            ret_t = "uintptr_t"
        params = sig_m.group(3).strip()
        if params and params != "void":
            new_params = []
            for p in params.split(","):
                p = p.strip()
                m_p = re.match(r"^(undefined4|int|uint)\s+([A-Za-z_][A-Za-z0-9_]*)$", p)
                new_params.append(f"uintptr_t {m_p.group(2)}" if m_p else p)
            params = ", ".join(new_params)
        out = out[:sig_m.start()] + f"{ret_t} {c_name}({params})" + out[sig_m.end():]
    else:
        out = re.sub(rf"\b{re.escape(fn_name)}\s*\(", f"{c_name}(", out, count=1)
    out = re.sub(r"&_?DAT_([0-9a-fA-F]{8})\b", r"0x\1u", out)
    out = re.sub(r"\bUNK_([0-9a-fA-F]{8})\b", r"0x\1u", out)
    out = re.sub(r"\bu_[A-Za-z0-9_]+_([0-9a-fA-F]{8})\b", r"MEMPTR(0x\1u)", out)
    out = re.sub(r"&PTR_[A-Za-z0-9_]+_([0-9a-fA-F]{8})\b", r"0x\1u", out)
    out = re.sub(r"\bPTR_[A-Za-z0-9_]+_([0-9a-fA-F]{8})\b", r"MEMPTR(MEM32(0x\1u))", out)
    out = re.sub(r"\b_?DAT_([0-9a-fA-F]{8})\b", r"MEM32(0x\1u)", out)
    # Normalize constant 32-bit guest pointer derefs *(uint|int|undefined4 *)(0xXXXXXXXXu) -> MEM32(0xXXXXXXXXu)
    out = re.sub(r"\*\((?:undefined4|uint|int)\s*\*\)\((0x[0-9a-fA-F]{8}u)\)", r"MEM32(\1)", out)
    out = re.sub(r"\*\((?:byte|undefined1?|char)\s*\*\)\((0x[0-9a-fA-F]{8}u)\)", r"MEM8(\1)", out)
    out = out.replace("_mach_absolute_time(", "mach_absolute_time(")
    out = re.sub(r"\bNAN\(", "isnan(", out)
    out = _rewrite_cpp_calls(out)
    out = _rewrite_import_calls(out)
    out = _rewrite_calls(out)
    # 32-bit guest pointer slots & non-call function pointers (after _rewrite_calls)
    out = re.sub(r"\*MEM32\(([^)]+)\)", r"MEM32(MEM32(\1))", out)
    out = re.sub(r"\bCast<[^>]+>\(", "(", out)
    out = re.sub(r"\*\*\((?:undefined\d*|code|void|int|uint|[UFAT][A-Z]\w+(?:<[^<>]*>)?)\s*\*\*\)\s*(\([^)]+\)|MEMPTR\([^)]+\)|[A-Za-z0-9_]+)", r"MEM32(*(uint32_t *)\1)", out)
    out = re.sub(r"\*\((?:undefined\d*|code|void|int|uint|[UFAT][A-Z]\w+(?:<[^<>]*>)?)\s*\*\*\)", r"*(uint32_t *)", out)
    out = re.sub(r"=\s*FUN_([0-9a-fA-F]{8})\b(?!\s*\()", r"= 0x\1u", out)
    out = re.sub(r"\b(?:[UFAT][A-Z]\w+(?:<[^<>]*>)?)\s*\*", r"uint8_t *", out)
    return c_name, out


def collect_bfs(entry_hex: str, max_funcs: int) -> list[tuple[str, str, str]]:
    visited, q = set(), collections.deque([entry_hex.lower()])
    results = []
    while q and len(results) < max_funcs:
        addr = q.popleft()
        if addr in visited:
            continue
        visited.add(addr)
        data = fetch_decompiled(addr)
        name = data.get("name", f"FUN_{addr.replace('0x', '')}")
        code = data.get("decompiled_code", "")
        if not code:
            continue
        for callee in FUN_REF_RE.findall(code):
            c_addr = f"0x{callee.lower()}"
            if c_addr not in visited:
                q.append(c_addr)
        c_name, lifted = rewrite_ghidra_c(code, name)
        results.append((addr, c_name, lifted))
    return results


def emit_shards(funcs: list[tuple[str, str, str]], shard_dir: pathlib.Path, shard_size: int) -> None:
    shard_dir.mkdir(parents=True, exist_ok=True)
    header = '/* Auto-lifted shard from BioShock3 (i386) via GhidraMCP (Stage R6) */\n#include "recomp_runtime.h"\n#include <mach/mach_time.h>\n#include <math.h>\n\n'
    for idx in range(0, len(funcs), shard_size):
        chunk = funcs[idx:idx + shard_size]
        s_idx = idx // shard_size
        lines = [header]
        for addr, c_name, lifted in chunk:
            lines.append(f"// Source: {c_name} @ {addr}\n{lifted}\n")
        lines.append(f"void bs_register_shard_{s_idx:03d}(void) {{\n")
        for addr, c_name, _ in chunk:
            lines.append(f"    recomp_register({addr}u, (void*){c_name});\n")
        lines.append("}\n")
        (shard_dir / f"shard_{s_idx:03d}.c").write_text("".join(lines))

    reg_lines = ['/* Auto-generated shard registry (Stage R6) */\n']
    n_shards = (len(funcs) + shard_size - 1) // shard_size
    for s_idx in range(n_shards):
        reg_lines.append(f"void bs_register_shard_{s_idx:03d}(void);\n")
    reg_lines.append("void bs_recomp_register_shards(void) {\n")
    for s_idx in range(n_shards):
        reg_lines.append(f"    bs_register_shard_{s_idx:03d}();\n")
    reg_lines.append("}\n")
    (shard_dir / "shards_reg.c").write_text("".join(reg_lines))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("addrs", nargs="*", help="Hex addresses to lift")
    ap.add_argument("--bfs", help="Start BFS call-graph lifting from hex address")
    ap.add_argument("--missing-log", type=pathlib.Path, help="Lift [recomp] MISSING target addresses from log")
    ap.add_argument("--max-funcs", type=int, default=32)
    ap.add_argument("--shard-dir", type=pathlib.Path)
    ap.add_argument("--shard-size", type=int, default=128)
    args = ap.parse_args()

    if args.missing_log:
        raw_addrs = re.findall(r"\[recomp\] MISSING target (0x[0-9a-fA-F]+)", args.missing_log.read_text())
        seen = list(dict.fromkeys(a.lower() for a in raw_addrs))[:args.max_funcs]
        args.addrs = seen

    if args.bfs:
        funcs = collect_bfs(args.bfs, args.max_funcs)
    elif args.addrs:
        funcs = []
        for addr in args.addrs:
            data = fetch_decompiled(addr)
            name = data.get("name", f"FUN_{addr.replace('0x', '')}")
            c_name, lifted = rewrite_ghidra_c(data.get("decompiled_code", ""), name)
            funcs.append((addr, c_name, lifted))
    else:
        ap.error("Provide hex addresses or --bfs <addr>")

    if args.shard_dir:
        emit_shards(funcs, args.shard_dir, args.shard_size)
        print(f"Lifted {len(funcs)} functions into {args.shard_dir}")
        return

    print("/* Auto-lifted from BioShock3 (i386) via GhidraMCP (Stage R6) */")
    print('#include "recomp_runtime.h"')
    print('#include <mach/mach_time.h>\n')
    for addr, c_name, lifted in funcs:
        print(f"// Source: {c_name} @ {addr}\n{lifted}")
    print("void recomp_register_lifted(void) {")
    for addr, c_name, _ in funcs:
        print(f"    recomp_register({addr}u, (void*){c_name});")
    print("}")


if __name__ == "__main__":
    main()
