#!/usr/bin/env python3
"""
lift_x86.py — True Static Recompilation: Capstone i386 -> C (X86Cpu* + ESP Stack)

Reads BioShock3 Mach-O __TEXT,__text directly, disassembles i386 functions with
Capstone (CS_OPT_DETAIL), and emits portable ARM64-compilable C operating on
X86Cpu* + x86_arena (MEM8/MEM16/MEM32).
"""
import argparse
import bisect
import collections
import http.client
import json
import pathlib
import re
import struct
import sys
import urllib.parse
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone.x86 import (
    X86_OP_REG, X86_OP_IMM, X86_OP_MEM,
    X86_REG_EAX, X86_REG_ECX, X86_REG_EDX, X86_REG_EBX,
    X86_REG_ESP, X86_REG_EBP, X86_REG_ESI, X86_REG_EDI,
    X86_REG_AX, X86_REG_CX, X86_REG_DX, X86_REG_BX,
    X86_REG_SP, X86_REG_BP, X86_REG_SI, X86_REG_DI,
    X86_REG_AL, X86_REG_CL, X86_REG_DL, X86_REG_BL,
    X86_REG_AH, X86_REG_CH, X86_REG_DH, X86_REG_BH,
    X86_REG_XMM0, X86_REG_XMM1, X86_REG_XMM2, X86_REG_XMM3,
    X86_REG_XMM4, X86_REG_XMM5, X86_REG_XMM6, X86_REG_XMM7,
    X86_REG_MM0, X86_REG_MM7, X86_REG_ST0,
)

ROOT_DIR = pathlib.Path(__file__).resolve().parent.parent
INTERNAL_STUBS_TXT = ROOT_DIR / "analysis" / "internal_stubs.txt"
IMPORT_STUBS_TXT = ROOT_DIR / "analysis" / "import_stubs.txt"
DEFAULT_BIN = pathlib.Path.home() / (
    "Library/Application Support/Steam/steamapps/common/"
    "BioShock Infinite/BioShock3.app/Contents/MacOS/BioShock3"
)

REG32 = {
    X86_REG_EAX: "cpu->eax", X86_REG_ECX: "cpu->ecx",
    X86_REG_EDX: "cpu->edx", X86_REG_EBX: "cpu->ebx",
    X86_REG_ESP: "cpu->esp", X86_REG_EBP: "cpu->ebp",
    X86_REG_ESI: "cpu->esi", X86_REG_EDI: "cpu->edi",
}
REG16 = {
    X86_REG_AX: "eax", X86_REG_CX: "ecx", X86_REG_DX: "edx", X86_REG_BX: "ebx",
    X86_REG_SP: "esp", X86_REG_BP: "ebp", X86_REG_SI: "esi", X86_REG_DI: "edi",
}
REG8_LO = {X86_REG_AL: "eax", X86_REG_CL: "ecx", X86_REG_DL: "edx", X86_REG_BL: "ebx"}
REG8_HI = {X86_REG_AH: "eax", X86_REG_CH: "ecx", X86_REG_DH: "edx", X86_REG_BH: "ebx"}
XMM_REG = {
    X86_REG_XMM0 + i: i for i in range(8)
}
ST_REG = {
    X86_REG_ST0 + i: i for i in range(8)
}
MM_REG = {
    X86_REG_MM0 + i: i for i in range(8)
}

JCC_COND = {
    "je": "cpu->zf", "jz": "cpu->zf",
    "jne": "!cpu->zf", "jnz": "!cpu->zf",
    "jb": "cpu->cf", "jc": "cpu->cf", "jnae": "cpu->cf",
    "jae": "!cpu->cf", "jnc": "!cpu->cf", "jnb": "!cpu->cf",
    "jbe": "(cpu->cf || cpu->zf)", "jna": "(cpu->cf || cpu->zf)",
    "ja": "(!cpu->cf && !cpu->zf)", "jnbe": "(!cpu->cf && !cpu->zf)",
    "js": "cpu->sf", "jns": "!cpu->sf",
    "jo": "cpu->of", "jno": "!cpu->of",
    "jl": "(cpu->sf != cpu->of)", "jnge": "(cpu->sf != cpu->of)",
    "jge": "(cpu->sf == cpu->of)", "jnl": "(cpu->sf == cpu->of)",
    "jle": "(cpu->zf || (cpu->sf != cpu->of))", "jng": "(cpu->zf || (cpu->sf != cpu->of))",
    "jg": "(!cpu->zf && (cpu->sf == cpu->of))", "jnle": "(!cpu->zf && (cpu->sf == cpu->of))",
    "jp": "cpu->pf", "jpe": "cpu->pf",
    "jnp": "!cpu->pf", "jpo": "!cpu->pf",
}


class MachOBinary:
    def __init__(self, path: pathlib.Path):
        self.data = path.read_bytes()
        self.segs = []
        magic, _cputype, _cpusub, _ft, ncmds, _sz, _flags = struct.unpack_from("<7I", self.data, 0)
        assert magic == 0xFEEDFACE, f"Expected MH_MAGIC, got 0x{magic:x}"
        pos = 28
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from("<II", self.data, pos)
            if cmd == 1:  # LC_SEGMENT
                _, _, _name, vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<II16s4I", self.data, pos)
                if filesize > 0:
                    self.segs.append((vmaddr, vmaddr + filesize, fileoff))
            pos += cmdsize

    def has_vma(self, vma: int) -> bool:
        return any(lo <= vma < hi for lo, hi, _ in self.segs)

    def read_bytes(self, vma: int, size: int) -> bytes:
        for lo, hi, foff in self.segs:
            if lo <= vma < hi:
                off = foff + (vma - lo)
                return self.data[off:off + size]
        raise KeyError(f"VMA 0x{vma:08x} not in Mach-O segments")


_ghidra_conn: http.client.HTTPConnection | None = None
_use_ghidra: bool = True


_size_hints: list[int] = []
_size_map: dict[int, int] = {}  # authoritative addr -> body size (Ghidra), overrides hints


def fetch_fn_size(addr: int) -> int:
    """Function size, in order of preference: Ghidra, --size-hint-file, 512-byte default.

    The hint file is the sorted list of known function starts: the distance to the next start is a
    tight upper bound on a packed function's extent and avoids the under-lifting that the flat
    512-byte default causes when Ghidra is unavailable.
    """
    global _ghidra_conn
    if addr in _size_map:
        return _size_map[addr]
    if not _use_ghidra:
        if _size_hints:
            # The seed list can contain interior/spurious starts (extracted from the old tree),
            # producing 1-2 byte "functions" that truncate a real body to its prologue.  Skip
            # candidates closer than 0x10 and require a floor so every body has room to decode;
            # recursive disassembly stops at ret/jmp, so over-extending is safe.
            i = bisect.bisect_right(_size_hints, addr)
            while i < len(_size_hints) and _size_hints[i] - addr < 0x10:
                i += 1
            span = (_size_hints[i] - addr) if i < len(_size_hints) else 0
            return min(max(span, 0x100), 0x8000)
        return 512
    q = urllib.parse.urlencode({"function": f"0x{addr:08x}", "fields": "body_start,body_end"})
    for _ in range(2):
        try:
            if _ghidra_conn is None:
                _ghidra_conn = http.client.HTTPConnection("127.0.0.1", 8089, timeout=5)
            _ghidra_conn.request("GET", f"/get_functions?{q}")
            r = _ghidra_conn.getresponse()
            body = r.read()
            if r.status == 200:
                d = json.loads(body)
                sz = int(d.get("size", 0))
                if "body_end" in d:
                    sz = max(sz, int(d["body_end"], 16) - addr + 1)
                if sz > 0:
                    return sz
            return 512
        except Exception:
            if _ghidra_conn is not None:
                try:
                    _ghidra_conn.close()
                except Exception:
                    pass
                _ghidra_conn = None
    return 512


def mem_ea(op) -> str:
    parts = []
    if op.mem.base in REG32:
        parts.append(REG32[op.mem.base])
    if op.mem.index in REG32:
        parts.append(f"({REG32[op.mem.index]} * {op.mem.scale}u)")
    disp = op.mem.disp & 0xFFFFFFFF
    if disp or not parts:
        parts.append(f"0x{disp:08x}u")
    return "(uint32_t)(" + " + ".join(parts) + ")"


def read_op(op, size_override: int = 0) -> str:
    sz = size_override or op.size
    if op.type == X86_OP_IMM:
        mask = (1 << (sz * 8)) - 1
        return f"0x{op.imm & mask:x}u"
    if op.type == X86_OP_REG:
        r = op.reg
        if r in REG32:
            return REG32[r]
        if r in REG16:
            return f"(uint16_t)(cpu->{REG16[r]} & 0xFFFFu)"
        if r in REG8_LO:
            return f"(uint8_t)(cpu->{REG8_LO[r]} & 0xFFu)"
        if r in REG8_HI:
            return f"(uint8_t)((cpu->{REG8_HI[r]} >> 8) & 0xFFu)"
        return "0u"
    if op.type == X86_OP_MEM:
        ea = mem_ea(op)
        if sz == 1:
            return f"MEM8({ea})"
        if sz == 2:
            return f"MEM16({ea})"
        return f"MEM32({ea})"
    return "0u"


def write_op(op, val_expr: str) -> str:
    if op.type == X86_OP_REG:
        r = op.reg
        if r in REG32:
            return f"{REG32[r]} = (uint32_t)({val_expr});"
        if r in REG16:
            f = REG16[r]
            return f"cpu->{f} = (cpu->{f} & 0xFFFF0000u) | ((uint32_t)({val_expr}) & 0xFFFFu);"
        if r in REG8_LO:
            f = REG8_LO[r]
            return f"cpu->{f} = (cpu->{f} & 0xFFFFFF00u) | ((uint32_t)({val_expr}) & 0xFFu);"
        if r in REG8_HI:
            f = REG8_HI[r]
            return f"cpu->{f} = (cpu->{f} & 0xFFFF00FFu) | (((uint32_t)({val_expr}) & 0xFFu) << 8);"
        return "/* unmapped reg */"
    if op.type == X86_OP_MEM:
        ea = mem_ea(op)
        if op.size == 1:
            return f"MEM8({ea}) = (uint8_t)({val_expr});"
        if op.size == 2:
            return f"MEM16({ea}) = (uint16_t)({val_expr});"
        return f"MEM32({ea}) = (uint32_t)({val_expr});"
    return "/* unmapped write */"


def set_flags_sz(res: str, bits: int) -> list[str]:
    mask = (1 << bits) - 1
    sign = 1 << (bits - 1)
    return [
        f"cpu->zf = (({res}) & 0x{mask:x}u) == 0;",
        f"cpu->sf = ((({res}) & 0x{sign:x}u) != 0);",
        # PF: even parity of the low result byte (ucomiss/ucomisd set it separately).
        f"cpu->pf = (uint32_t)(__builtin_parity((uint32_t)(({res}) & 0xffu)) == 0);",
    ]


def _uses_mmx(ops) -> bool:
    """True if any operand is an MMX register (MMX forms of movd/movq/punpckldq/...).

    The runtime models XMM only; an MMX form would be silently aliased into an XMM slot, so emit a
    hard trap instead (the reachable set contains no MMX - the audit is the check for that).
    """
    return any(o.type == X86_OP_REG and X86_REG_MM0 <= o.reg <= X86_REG_MM7 for o in ops)


def _src128_q(op, arr: str) -> str:
    """Statement filling uint64_t arr[2] (128-bit lanes) from an xmm reg or m128."""
    if op.type == X86_OP_REG and op.reg in XMM_REG:
        return f"memcpy({arr}, cpu->xmm[{XMM_REG[op.reg]}], 16);"
    ea = mem_ea(op)
    return f"{{ uint32_t _ea = {ea}; {arr}[0] = MEM64(_ea); {arr}[1] = MEM64(_ea + 8u); }}"


def _src128_f(op, arr: str) -> str:
    """Statement filling float arr[4] from an xmm reg or m128."""
    if op.type == X86_OP_REG and op.reg in XMM_REG:
        return f"memcpy({arr}, cpu->xmm[{XMM_REG[op.reg]}], 16);"
    ea = mem_ea(op)
    return (f"{{ uint32_t _ea = {ea}; uint64_t _q0 = MEM64(_ea), _q1 = MEM64(_ea + 8u); "
            f"memcpy(&{arr}[0], &_q0, 8); memcpy(&{arr}[2], &_q1, 8); }}")


def _src128_i(op, arr: str) -> str:
    """Statement filling uint32_t arr[4] from an xmm reg or m128."""
    return _src128_f(op, arr)


def _xmm_or_mem(op, bits: int) -> str:
    """C rvalue expression reading 32/64 bits from an XMM register or memory operand."""
    if op.type == X86_OP_REG:
        return f"cpu->xmm[{XMM_REG[op.reg]}][0]"
    return f"MEM{bits}({mem_ea(op)})"


def _pic_bases(insns) -> dict:
    """Map reg -> PIC base address for the i386 idiom 'call $+5; pop reg'.

    The call pushes the address of the *next* instruction, so after the pop the register
    holds that address.  Switch tables in this binary are addressed relative to it.
    """
    bases = {}
    for i, ins in enumerate(insns[:-1]):
        if ins.mnemonic != "call" or not ins.operands or ins.operands[0].type != X86_OP_IMM:
            continue
        if (ins.operands[0].imm & 0xFFFFFFFF) != ((ins.address + ins.size) & 0xFFFFFFFF):
            continue
        nxt = insns[i + 1]
        if nxt.mnemonic == "pop" and nxt.operands and nxt.operands[0].type == X86_OP_REG:
            bases[nxt.operands[0].reg] = ins.address + ins.size
    return bases


def _resolve_pic_jumptables(bin_obj, insns, fn_lo, fn_hi, pic_bases):
    """Resolve PIC switch tables: mov r,[pic+idx*4+disp]; add r,pic; jmp r.

    Capstone's memory operand is X86OpMem{segment, base, index, scale, disp} (verified via
    Context7 /capstone-engine/capstone): when 'base' is a PIC register, 'disp' is an offset
    *into the PIC base*, not a VMA - which is why treating mem.disp as the table address
    never resolved these tables.  Targets are accepted when they fall inside the function
    body [fn_lo, fn_hi), so tables resolve before their case bodies are decoded.
    Returns ({jmp_addr: [targets]}, [table ranges]).
    """
    jt: dict[int, list[int]] = {}
    tables: list[tuple[int, int]] = []
    # Track hoisted/spilled PIC bases and PIC table base pointers
    # (e.g. mov [ebp-0x20], edx; ...; mov ecx, [ebp-0x20] or mov esi, edi).
    eff_pic_bases: dict[int, int] = dict(pic_bases)
    pic_slots: dict[int, int] = {}               # ebp_disp -> pic_base_vma
    reg_const: dict[int, tuple[int, int]] = {}   # reg -> (pic_reg, vma)
    slot_const: dict[int, tuple[int, int]] = {}  # ebp_disp -> (pic_reg, vma)
    for ins in insns:
        iops = ins.operands
        if ins.mnemonic == "lea" and len(iops) == 2 and iops[0].type == X86_OP_REG and iops[1].type == X86_OP_MEM:
            m1 = iops[1].mem
            if m1.base in eff_pic_bases and m1.index == 0:
                reg_const[iops[0].reg] = (m1.base, (eff_pic_bases[m1.base] + m1.disp) & 0xFFFFFFFF)
        elif ins.mnemonic == "mov" and len(iops) == 2:
            if iops[0].type == X86_OP_MEM and iops[1].type == X86_OP_REG:
                m0 = iops[0].mem
                if m0.base == X86_REG_EBP and m0.index == 0:
                    if iops[1].reg in eff_pic_bases:
                        pic_slots[m0.disp] = eff_pic_bases[iops[1].reg]
                    if iops[1].reg in reg_const:
                        slot_const[m0.disp] = reg_const[iops[1].reg]
            elif iops[0].type == X86_OP_REG and iops[1].type == X86_OP_REG:
                if iops[1].reg in eff_pic_bases:
                    eff_pic_bases[iops[0].reg] = eff_pic_bases[iops[1].reg]
            elif iops[0].type == X86_OP_REG and iops[1].type == X86_OP_MEM:
                m1 = iops[1].mem
                if m1.base == X86_REG_EBP and m1.index == 0 and m1.disp in pic_slots:
                    eff_pic_bases[iops[0].reg] = pic_slots[m1.disp]
    for k in range(2, len(insns)):
        jmp = insns[k]
        if jmp.mnemonic != "jmp" or not jmp.operands or jmp.operands[0].type != X86_OP_REG:
            continue
        reg = jmp.operands[0].reg
        # Allow up to 4 non-clobbering intervening instructions (e.g. movss xmm1, [ebp-0x18])
        # between the table load, PIC add/lea, and jmp reg.
        add_idx = None
        pic_reg = None
        for a_i in range(k - 1, max(-1, k - 6), -1):
            cand = insns[a_i]
            if cand.mnemonic in JCC_COND or cand.mnemonic in ("jmp", "ret", "call"):
                break
            cops = cand.operands
            if len(cops) == 2 and cops[0].type == X86_OP_REG and cops[0].reg == reg:
                if cand.mnemonic == "add" and cops[1].type == X86_OP_REG and cops[1].reg in eff_pic_bases:
                    add_idx = a_i
                    pic_reg = cops[1].reg
                elif cand.mnemonic == "lea" and cops[1].type == X86_OP_MEM:
                    m2 = cops[1].mem
                    if m2.base == reg and m2.index in eff_pic_bases and m2.scale == 1:
                        add_idx = a_i
                        pic_reg = m2.index
                break
        if add_idx is None or pic_reg is None:
            continue
        load_idx = None
        mem = None
        for l_i in range(add_idx - 1, max(-1, add_idx - 6), -1):
            cand = insns[l_i]
            if cand.mnemonic in JCC_COND or cand.mnemonic in ("jmp", "ret", "call"):
                break
            cops = cand.operands
            if len(cops) == 2 and cops[0].type == X86_OP_REG and cops[0].reg == reg:
                if cand.mnemonic == "mov" and cops[1].type == X86_OP_MEM and cops[1].mem.scale == 4:
                    load_idx = l_i
                    mem = cops[1]
                break
        if load_idx is None or mem is None:
            continue
        pic_base = eff_pic_bases[pic_reg]
        table_vma = None
        if mem.mem.base == pic_reg:
            table_vma = (pic_base + mem.mem.disp) & 0xFFFFFFFF
        elif mem.mem.base != 0:
            base_reg = mem.mem.base
            for j in range(load_idx - 1, max(-1, load_idx - 7), -1):
                prev = insns[j]
                pops = prev.operands
                if len(pops) == 2 and pops[0].type == X86_OP_REG and pops[0].reg == base_reg:
                    if prev.mnemonic == "mov" and pops[1].type == X86_OP_MEM:
                        pm = pops[1].mem
                        if pm.base == X86_REG_EBP and pm.index == 0 and pm.disp in slot_const:
                            if slot_const[pm.disp][0] == pic_reg:
                                table_vma = (slot_const[pm.disp][1] + mem.mem.disp) & 0xFFFFFFFF
                    elif prev.mnemonic == "lea" and pops[1].type == X86_OP_MEM:
                        pm = pops[1].mem
                        if pm.base == pic_reg and pm.index == 0:
                            table_vma = (pic_base + pm.disp + mem.mem.disp) & 0xFFFFFFFF
                    break
            if table_vma is None and base_reg in reg_const and reg_const[base_reg][0] == pic_reg:
                table_vma = (reg_const[base_reg][1] + mem.mem.disp) & 0xFFFFFFFF
        if table_vma is None:
            continue
        targets: list[int] = []
        n_entries = 0
        for i in range(4096):
            ent_vma = (table_vma + i * 4) & 0xFFFFFFFF
            if not bin_obj.has_vma(ent_vma):
                break
            raw = int.from_bytes(bin_obj.read_bytes(ent_vma, 4), "little")
            signed = raw - 0x100000000 if raw & 0x80000000 else raw
            relative = (pic_base + signed) & 0xFFFFFFFF
            tgt = None
            if fn_lo <= relative < fn_hi:
                tgt = relative
            elif fn_lo <= raw < fn_hi:
                tgt = raw
            if tgt is None:
                break
            n_entries += 1
            if tgt not in targets:
                targets.append(tgt)
        if targets:
            jt[jmp.address] = targets
            tables.append((table_vma, table_vma + 4 * n_entries))
    return jt, tables


TEXT_LO, TEXT_HI = 0x00001000, 0x01A3B000
STUB_LO, STUB_HI = 0x013EC000, 0x01406000  # import/thunk trampolines: never lift as guest code
DEFAULT_REGION_BYTES = 256 * 1024
DEFAULT_REGION_INSNS = 20000


def _in_ranges(addr: int, ranges) -> bool:
    for lo, hi in ranges:
        if lo <= addr < hi:
            return True
    return False



def _jump_table_bound(insns, jmp_index, index_reg):
    """Upper bound on a switch table's entry count from the guarding compare.

    Patterns:
      - 'mov reg,[arg]; dec reg; cmp reg, IMM; ja default; jmp [reg*4+table]'
      - 'cmp [ebp+disp], IMM; ja default; ...; mov reg, [ebp+disp]; jmp [reg*4+table]'
    The compare bounds the index to IMM+1, which is the only reliable table length (reading further
    lands in unrelated __DATA that can coincidentally look like text addresses).
    """
    slot_disp = None
    for back in range(1, 13):
        k = jmp_index - back
        if k < 0:
            break
        ins = insns[k]
        if ins.mnemonic == "mov" and len(ins.operands) == 2:
            dst, src = ins.operands[0], ins.operands[1]
            if (dst.type == X86_OP_REG and dst.reg == index_reg
                    and src.type == X86_OP_MEM and src.mem.base == X86_REG_EBP and src.mem.index == 0):
                slot_disp = src.mem.disp
        if ins.mnemonic in ("cmp",) and len(ins.operands) == 2:
            dst, imm = ins.operands[0], ins.operands[1]
            if imm.type == X86_OP_IMM:
                matched = (dst.type == X86_OP_REG and dst.reg == index_reg)
                if (not matched and slot_disp is not None and dst.type == X86_OP_MEM
                        and dst.mem.base == X86_REG_EBP and dst.mem.index == 0
                        and dst.mem.disp == slot_disp):
                    matched = True
                if matched:
                    bound = (imm.imm & 0xFFFFFFFF) + 1
                    if 1 <= bound <= 256:
                        return bound
        if ins.mnemonic in ("dec", "inc") and ins.operands and ins.operands[0].type == X86_OP_REG:
            index_reg = ins.operands[0].reg  # dec reg; cmp reg, imm
    return None


def _resolve_abs_jumptables(bin_obj, insns, lo, hi, fn_lo, fn_hi):
    """Resolve switch tables: 'jmp dword ptr [idx*W + <absolute table>]'.

    A table entry is accepted only when it is a case body inside the function's own Ghidra span or
    an actual function entry; anything else ends the table.  Without that rule a 5-entry table read
    past its end (the following __DATA words 0x8515/0x8516/0x8517 are valid *text-range* integers),
    which seeded mid-function addresses, merged garbage and emitted a body that wrapped ESP.
    """
    jt, tables = {}, []
    for k, ins in enumerate(insns):
        if ins.mnemonic != "jmp" or not ins.operands or ins.operands[0].type != X86_OP_MEM:
            continue
        mem = ins.operands[0].mem
        if mem.scale not in (1, 2, 4, 8) or mem.base not in (0, X86_REG_ESP):
            continue  # register/PIC-relative forms are handled by _resolve_pic_jumptables
        tbl = mem.disp & 0xFFFFFFFF
        if not (TEXT_LO <= tbl < TEXT_HI) or not bin_obj.has_vma(tbl):
            continue
        width = mem.scale
        limit = _jump_table_bound(insns, k, mem.index) or 256
        targets = []
        n_entries = 0
        for i in range(min(limit, 256)):
            ea = tbl + i * width
            if not bin_obj.has_vma(ea):
                break
            raw = int.from_bytes(bin_obj.read_bytes(ea, width), "little")
            ent = raw if width == 4 else (raw & 0xFFFFFFFF)
            if not (TEXT_LO <= ent < TEXT_HI) or not bin_obj.has_vma(ent):
                break
            if not (fn_lo <= ent < fn_hi) and ent not in _size_map:
                break  # not a case body of this function and not a known function entry
            n_entries += 1
            if ent not in targets:
                targets.append(ent)
        if n_entries >= 2 and targets:
            jt[ins.address] = targets
            tables.append((tbl, tbl + width * n_entries))
    return jt, tables


def _cfg_disasm(md, bin_obj, ranges, skip_ranges=(), extra_seeds=()):
    """Recursive-descent disassembly over one or more address ranges.

    Linear Capstone disassembly stops at the first undecodable byte - in this binary that is
    normally the inline jump-table data - which silently truncates the function and drops
    every case body after it.  Follow fallthrough and branch targets instead (standard
    recursive descent), so table data is never decoded and control flow is complete.

    'ranges' is a sorted list of [lo, hi) intervals: the Ghidra body span plus any out-of-body
    fragments merged in by the region closure (cold blocks, shared epilogues).
    """
    def is_skipped(addr):
        for lo, h in skip_ranges:
            if lo <= addr < h:
                return True
        return False

    insn_at = {}
    work = [ranges[0][0]]
    work.extend(t for t in extra_seeds if _in_ranges(t, ranges))
    while work:
        a = work.pop()
        while _in_ranges(a, ranges) and a not in insn_at and not is_skipped(a) and bin_obj.has_vma(a):
            # Decode exactly one instruction: decoding the whole remaining range on every step is
            # O(n^2) in function size and made large bodies (up to ~59 KB here) take minutes.
            # x86 instructions are at most 15 bytes, so a 16-byte window is enough.
            got = list(md.disasm(bin_obj.read_bytes(a, 16), a, 1))
            if not got:
                break
            ins = got[0]
            insn_at[a] = ins
            nxt = a + ins.size
            m = ins.mnemonic
            if m in JCC_COND or m == "jmp":
                if ins.operands and ins.operands[0].type == X86_OP_IMM:
                    tgt = ins.operands[0].imm & 0xFFFFFFFF
                    if _in_ranges(tgt, ranges):
                        work.append(tgt)
                if m == "jmp":
                    break
                a = nxt
                continue
            if m == "ret":
                break
            a = nxt
    return sorted(insn_at.values(), key=lambda i: i.address)



_NORETURN_CACHE: set[int] | None = None
_NORETURN_RE = re.compile(r"(exit|abort|terminate|longjmp|stack_chk_fail|assert|"
                          r"pthread_exit|cxa_throw|Unwind_Resume|exception_throw)", re.I)


def _noreturn_stubs() -> set[int]:
    """Import stubs whose target never returns (exit/abort/terminate/...); a body ending in a
    call to one of these is complete, not truncated."""
    global _NORETURN_CACHE
    if _NORETURN_CACHE is None:
        out = set()
        if IMPORT_STUBS_TXT.exists():
            for line in IMPORT_STUBS_TXT.read_text().splitlines():
                parts = line.split()
                if len(parts) >= 2 and _NORETURN_RE.search(parts[1]):
                    out.add(int(parts[0], 16))
        _NORETURN_CACHE = out
    return _NORETURN_CACHE


def _flow_kind(ins) -> str:
    """Terminator/flow class of an instruction (mirrors the emitter's handling)."""
    m = ins.mnemonic
    if m == "ret":
        return "ret"
    if m == "jmp":
        return "jmp"
    if m in JCC_COND:
        return "jcc"
    if m in ("jecxz", "jrcxz", "loop", "loope", "loopz", "loopne", "loopnz"):
        return "jcc"
    if m == "call":
        return "call"
    if m in ("iret", "iretd", "retf", "retfq"):
        return "iret"
    return "next"


def _is_reg(op, reg) -> bool:
    return op.type == X86_OP_REG and op.reg == reg


def _apply_esp_ebp(ins, esp, ebp):
    """Abstract transfer of (esp, ebp) deltas relative to function entry. None = unknown."""
    m = ins.mnemonic
    ops = ins.operands
    if m == "call" and ops and ops[0].type == X86_OP_IMM:
        if (ops[0].imm & 0xFFFFFFFF) == ((ins.address + ins.size) & 0xFFFFFFFF):
            return (None if esp is None else esp - 4), ebp
    if m == "push":
        return (None if esp is None else esp - 4), ebp
    if m == "pop":
        return (None if esp is None else esp + 4), ebp
    if m in ("pusha", "pushad"):
        return (None if esp is None else esp - 32), ebp
    if m in ("popa", "popad"):
        return (None if esp is None else esp + 32), ebp
    if m == "leave":
        return (None if ebp is None else ebp + 4), None
    if m == "enter" and len(ops) == 2:
        frame = ops[0].imm & 0xFFFF
        return (None if esp is None else esp - 4 - frame), (None if esp is None else esp - 4)
    if m == "mov" and len(ops) == 2:
        if _is_reg(ops[0], X86_REG_ESP):
            return (ebp if _is_reg(ops[1], X86_REG_EBP) else None), ebp
        if _is_reg(ops[1], X86_REG_ESP) and _is_reg(ops[0], X86_REG_EBP):
            return esp, esp
        return esp, ebp
    if m in ("add", "sub") and len(ops) == 2 and _is_reg(ops[0], X86_REG_ESP) and ops[1].type == X86_OP_IMM:
        imm = ops[1].imm & 0xFFFFFFFF
        if esp is None:
            return None, ebp
        return esp + (imm if m == "add" else -imm), ebp
    if ops and _is_reg(ops[0], X86_REG_ESP):
        return None, ebp  # and/or/xor/lea/shift/inc/imul ... on esp: value unknown
    return esp, ebp


def _abstract_deltas(fn_addr, insns, insn_addrs, jt_map):
    """Worklist abstract interpretation of (esp, ebp) over the lifted body.

    Proves the ABI invariant the runtime checks heuristically: every path reaches a 'ret' with
    esp exactly at the pushed return address (delta 0), and every out-of-body transfer happens
    with the frame already unwound.  Returns ({pc: (esp, ebp)}, findings).
    """
    by_addr = {i.address: i for i in insns}
    state = {fn_addr: (0, 0)}
    work = collections.deque([fn_addr])
    findings = []
    conflicted = set()

    def push(pc, s):
        if pc not in insn_addrs:
            return
        cur = state.get(pc)
        if cur is None:
            state[pc] = s
            work.append(pc)
        elif cur != s and pc not in conflicted:
            conflicted.add(pc)
            state[pc] = (None, None)
            work.append(pc)

    while work:
        pc = work.popleft()
        ins = by_addr.get(pc)
        if ins is None:
            continue
        esp, ebp = state[pc]
        kind = _flow_kind(ins)
        nxt = pc + ins.size
        # jecxz/loop* are emitted as real conditional jumps now (Step 4), so they follow the
        # generic jcc successor logic below instead of being flagged.
        if kind == "ret":
            imm = (ins.operands[0].imm & 0xFFFF) if (ins.operands and ins.operands[0].type == X86_OP_IMM) else 0
            if esp is None:
                findings.append(("FRAME-UNKNOWN", pc, "esp unknown at ret"))
            else:
                # The callee pops the return address plus 'imm' argument bytes (ret imm16).
                # A caller that pushed those arguments expects exit delta 4+imm; anything below 4
                # means the frame is still (partly) pushed and shifts the caller.
                exit_delta = esp + 4 + imm
                if exit_delta < 4:
                    findings.append(("FRAME-SHORT", pc, "exit esp delta %+d (imm=%d)" % (exit_delta, imm)))
                elif esp > 0:
                    findings.append(("FRAME-OVER-POP", pc, "esp delta %+d before ret" % esp))
            continue
        if kind == "iret":
            findings.append(("UNHANDLED-CONTROL", pc, ins.mnemonic))
            continue
        nes, neb = _apply_esp_ebp(ins, esp, ebp)
        if kind == "jmp":
            ops = ins.operands
            if ops and ops[0].type == X86_OP_IMM:
                tgt = ops[0].imm & 0xFFFFFFFF
                if tgt in insn_addrs:
                    push(tgt, (nes, neb))
                elif esp is None or esp != 0:
                    findings.append(("LIVE-FRAME-TAIL", pc, "jmp 0x%08x with esp delta %s" % (tgt, esp)))
            elif pc in jt_map:
                for t in jt_map[pc]:
                    push(t, (nes, neb))
            elif esp is None or esp != 0:
                findings.append(("LIVE-FRAME-INDIRECT", pc, "%s %s" % (ins.mnemonic, ins.op_str)))
            # else: virtual dispatch / computed jump with the frame unwound; the emitter lowers it
            # to x86_call(value), which is the correct tail-transfer for this ABI.
            continue
        if kind == "jcc":
            ops = ins.operands
            if ops and ops[0].type == X86_OP_IMM:
                tgt = ops[0].imm & 0xFFFFFFFF
                if tgt in insn_addrs:
                    push(tgt, (nes, neb))
                elif esp is None or esp != 0:
                    findings.append(("LIVE-FRAME-JCC", pc, "jcc 0x%08x with esp delta %s" % (tgt, esp)))
            push(nxt, (nes, neb))
            continue
        if nxt not in insn_addrs:
            target = None
            if ins.mnemonic == "call" and ins.operands and ins.operands[0].type == X86_OP_IMM:
                target = ins.operands[0].imm & 0xFFFFFFFF
            if ins.mnemonic == "call" and target in _noreturn_stubs():
                continue  # complete body ending in a noreturn import (exit/abort/__stack_chk_fail)
            findings.append(("FALLTHROUGH", pc, "no successor after %s" % ins.mnemonic))
            continue
        push(nxt, (nes, neb))
    unreachable = [a for a in insn_addrs if a not in state]
    if unreachable:
        findings.append(("UNREACHABLE", min(unreachable), "%d blocks" % len(unreachable)))
    return state, findings


def _apply_abs_jumptables(md, bin_obj, ranges, insns, pic_jt, pic_tables, fn_addr, fn_hi, seed_extra=()):
    """Resolve absolute jump tables within [fn_addr, fn_hi) to a fixed point and re-decode with all case seeds."""
    all_seeds: set[int] = set(seed_extra)
    for targets in pic_jt.values():
        all_seeds.update(targets)
    all_tables = list(pic_tables)
    abs_jt = {}
    for _pass in range(8):
        hi = max(h for _, h in ranges)
        abs_jt, abs_tables = _resolve_abs_jumptables(bin_obj, insns, fn_addr, hi, fn_addr, fn_hi)
        if not abs_jt:
            break
        new_seeds = {t for v in abs_jt.values() for t in v} - all_seeds
        new_tables = [tb for tb in abs_tables if tb not in all_tables]
        if not new_seeds and not new_tables and _pass > 0:
            break
        all_seeds.update(new_seeds)
        all_tables.extend(new_tables)
        for s in sorted(new_seeds):
            if not _in_ranges(s, ranges):
                ext = _size_map.get(s) or 0x40
                ranges.append((s, min(s + max(ext, 0x40), TEXT_HI)))
        ranges.sort()
        insns = _cfg_disasm(md, bin_obj, ranges, all_tables, sorted(all_seeds))
    insn_addrs = {i.address for i in insns}
    for jmp_addr, targets in abs_jt.items():
        valid = [t for t in targets if t in insn_addrs]
        if valid:
            pic_jt[jmp_addr] = valid
    return insns, pic_jt


def _apply_pic_jumptables(md, bin_obj, ranges, insns, fn_addr, hi, seed_extra=()):
    """Resolve PIC jump tables (including nested switches inside case bodies) to a fixed point."""
    all_seeds: set[int] = set(seed_extra)
    all_tables: list[tuple[int, int]] = []
    pic_jt: dict[int, list[int]] = {}
    for _pass in range(8):
        pic_bases = _pic_bases(insns)
        found_jt, found_tables = _resolve_pic_jumptables(bin_obj, insns, fn_addr, hi, pic_bases)
        if not found_jt:
            break
        pic_jt.update(found_jt)
        new_seeds = {t for v in found_jt.values() for t in v} - all_seeds
        new_tables = [tb for tb in found_tables if tb not in all_tables]
        if not new_seeds and not new_tables:
            break
        all_seeds.update(new_seeds)
        all_tables.extend(new_tables)
        insns = _cfg_disasm(md, bin_obj, ranges, all_tables, sorted(all_seeds))
    return insns, pic_jt, all_tables


def _span_only(md, bin_obj, fn_addr, size):
    """Decode exactly the Ghidra span (plus PIC and absolute switch-table case bodies). Fail-safe fallback."""
    hi = fn_addr + max(size, 1)
    ranges = [(fn_addr, hi)]
    insns = _cfg_disasm(md, bin_obj, ranges)
    insns, pic_jt, pic_tables = _apply_pic_jumptables(md, bin_obj, ranges, insns, fn_addr, hi)
    insns, pic_jt = _apply_abs_jumptables(md, bin_obj, ranges, insns, pic_jt, pic_tables, fn_addr, hi)
    return insns, pic_jt, pic_tables


def _frame_kinds(fn_addr, insns, pic_jt) -> set:
    addrs = {i.address for i in insns}
    _st, fd = _abstract_deltas(fn_addr, insns, addrs, pic_jt)
    return {k for k, _pc, _d in fd}


def _build_region(md, bin_obj, fn_addr, size, policy="auto",
                  max_bytes=DEFAULT_REGION_BYTES, max_insns=DEFAULT_REGION_INSNS,
                  seed_addrs=None):
    """Decode the body, then merge out-of-body jump targets that are reached with a live frame.

    A 'jmp' to another function emitted as x86_call(target); return; is only correct when the
    frame is already unwound (esp delta 0 at the transfer): the callee's ret then pops the
    caller-pushed return address.  With the frame still live (delta != 0) the callee pops a
    local instead, the caller's esp is left short and its canary is smashed - so those targets
    must be lifted into the same function and reached with a goto.
    """
    ranges = [(fn_addr, fn_addr + max(size, 1))]
    merged, notes = [], []
    insns, pic_jt, pic_tables = [], {}, []
    seed_extra: set[int] = set(seed_addrs or ())
    # Span-only verdict: a merge is only accepted if it does not *introduce* frame findings.
    # This is the discriminator between a real cold fragment (balanced) and a mis-resolved
    # interior offset that decodes to garbage (unbalanced) - the 0x000e0d80 failure mode.
    base_insns, base_pj, _bt = _span_only(md, bin_obj, fn_addr, size)
    base_kinds = _frame_kinds(fn_addr, base_insns, base_pj) if base_insns else set()
    for _round in range(6):
        insns = _cfg_disasm(md, bin_obj, ranges, (), sorted(seed_extra))
        if not insns:
            return insns, {}, [], merged, notes
        hi = max(h for _, h in ranges)
        insns, pic_jt, pic_tables = _apply_pic_jumptables(
            md, bin_obj, ranges, insns, fn_addr, hi, seed_extra)
        insns, pic_jt = _apply_abs_jumptables(
            md, bin_obj, ranges, insns, pic_jt, pic_tables, fn_addr, fn_addr + size, seed_extra)
        if policy == "off" or not insns:
            break
        insn_addrs = {i.address for i in insns}
        state, _ = _abstract_deltas(fn_addr, insns, insn_addrs, pic_jt)
        targets = []
        for ins in insns:
            if _flow_kind(ins) not in ("jmp", "jcc"):
                continue
            if not ins.operands or ins.operands[0].type != X86_OP_IMM:
                continue
            tgt = ins.operands[0].imm & 0xFFFFFFFF
            if _in_ranges(tgt, ranges):
                continue
            esp = state.get(ins.address, (None, None))[0]
            if esp is not None and esp == 0:
                continue  # unwound: the existing tail-call lowering is correct
            if not (TEXT_LO <= tgt < TEXT_HI) or STUB_LO <= tgt < STUB_HI or not bin_obj.has_vma(tgt):
                continue  # external thunk: x86_call dispatch is the right lowering
            targets.append(tgt)
        # A direct jump whose target is inside the region but was never decoded (decoder stopped at
        # an undecodable byte / data gap) must be seeded, otherwise the emitter treats an intra-
        # function jump as a call and the frame is left live.
        undecoded = set()
        for ins in insns:
            if _flow_kind(ins) not in ("jmp", "jcc"):
                continue
            if not ins.operands or ins.operands[0].type != X86_OP_IMM:
                continue
            tgt = ins.operands[0].imm & 0xFFFFFFFF
            if _in_ranges(tgt, ranges) and tgt not in insn_addrs:
                undecoded.add(tgt)
        new_seeds = undecoded - seed_extra
        if new_seeds:
            seed_extra.update(new_seeds)
        if not targets and not new_seeds:
            break
        for t in sorted(set(targets)):
            ext = _size_map.get(t) or 0x400
            ranges.append((t, min(t + max(ext, 0x40), TEXT_HI)))
            merged.append(t)
        ranges.sort()
        total = sum(h - lo for lo, h in ranges)
        if total > max_bytes or len(insns) > max_insns:
            # Fail safe: abandon every merge and lift the Ghidra span exactly.  Emitting the
            # polluted region (as v4 did) produced a mis-decoded body that wrapped ESP.
            notes.append(("REGION-CAP", fn_addr, "%d bytes" % total))
            insns, pic_jt, pic_tables = _span_only(md, bin_obj, fn_addr, size)
            merged = []
            break

    # Reject merges that make the frame analysis worse than the plain span.
    if merged and insns:
        bad = {"FRAME-SHORT", "FRAME-OVER-POP", "FALLTHROUGH"}
        introduced = (_frame_kinds(fn_addr, insns, pic_jt) & bad) - base_kinds
        if introduced:
            notes.append(("MERGE-REJECTED", fn_addr, ",".join(sorted(introduced))))
            insns, pic_jt, pic_tables = _span_only(md, bin_obj, fn_addr, size)
            merged = []
    return insns, pic_jt, pic_tables, merged, notes


def callees_of(insns, jt_map=None) -> set[int]:
    """Direct call targets plus out-of-body jump targets (tail calls) of a decoded body.

    Jump-table targets are intra-function and deliberately excluded; they are handled by the
    region closure instead of the call graph.
    """
    out: set[int] = set()
    addrs = {i.address for i in insns}
    for ins in insns:
        ops = ins.operands
        if ins.mnemonic == "call" and ops and ops[0].type == X86_OP_IMM:
            tgt = ops[0].imm & 0xFFFFFFFF
            if tgt != ins.address + ins.size:
                out.add(tgt)
        elif ins.mnemonic == "jmp" and ops and ops[0].type == X86_OP_IMM:
            tgt = ops[0].imm & 0xFFFFFFFF
            if tgt not in addrs:
                out.add(tgt)
    return out


def lift_function(md: Cs, bin_obj: MachOBinary, fn_addr: int, size: int,
                  merge_policy: str = "auto", seed_addrs=None) -> tuple[str, set[int], list]:
    # Decode the Ghidra body, then close the region over out-of-body jump targets reached with a
    # live frame (shared epilogues / cold fragments); those must execute inside this function.
    _seeds = {a for a in (seed_addrs or ()) if fn_addr <= a < fn_addr + size}
    insns, pic_jt, _pic_tables, merged_targets, findings = _build_region(
        md, bin_obj, fn_addr, size, merge_policy, seed_addrs=_seeds)
    if not insns:
        return f"void x86_sub_{fn_addr:08x}(X86Cpu* cpu) {{ (void)cpu; }}\n", set(), findings
    if merged_targets:
        print(f"[lift] MERGED 0x{fn_addr:08x}: {len(merged_targets)} out-of-body target(s) "
              + " ".join(f"0x{t:08x}" for t in merged_targets[:6]) + (" ..." if len(merged_targets) > 6 else ""),
              file=sys.stderr)

    insn_addrs = {ins.address for ins in insns}
    labels: set[int] = set()
    callees: set[int] = set()
    jt_map: dict[int, list[int]] = {}

    _LOOP_MNEMONICS = ("jecxz", "jrcxz", "loop", "loope", "loopne", "loopz", "loopnz")
    for ins in insns:
        if ins.mnemonic in JCC_COND or ins.mnemonic == "jmp" or ins.mnemonic in _LOOP_MNEMONICS:
            if ins.operands and ins.operands[0].type == X86_OP_IMM:
                tgt = ins.operands[0].imm & 0xFFFFFFFF
                if tgt in insn_addrs:
                    labels.add(tgt)
            elif ins.mnemonic == "jmp" and ins.operands and ins.operands[0].type == X86_OP_MEM:
                tbl = ins.operands[0].mem.disp & 0xFFFFFFFF
                if tbl and bin_obj.has_vma(tbl):
                    tgts = []
                    for i in range(256):
                        if not bin_obj.has_vma(tbl + i * 4):
                            break
                        ent = int.from_bytes(bin_obj.read_bytes(tbl + i * 4, 4), "little")
                        if ent not in insn_addrs:
                            break
                        labels.add(ent)
                        if ent not in tgts:
                            tgts.append(ent)
                    if tgts:
                        jt_map[ins.address] = tgts
        elif ins.mnemonic == "call" and ins.operands and ins.operands[0].type == X86_OP_IMM:
            tgt = ins.operands[0].imm & 0xFFFFFFFF
            if tgt in insn_addrs:
                if tgt != ins.address + ins.size:
                    labels.add(tgt)
            else:
                callees.add(tgt)

    # PIC switch tables resolved above: case bodies become labels, and the jmp reg
    # dispatches through a C switch instead of a mid-function x86_call().
    for jmp_addr, targets in pic_jt.items():
        valid = [t for t in targets if t in insn_addrs]
        if valid:
            jt_map[jmp_addr] = valid
            labels.update(valid)

    # Recursive disassembly leaves data gaps between basic blocks: label every block start and
    # never fall through a gap (the emitter turns those into explicit gotos).
    for i in range(1, len(insns)):
        if insns[i - 1].address + insns[i - 1].size != insns[i].address:
            labels.add(insns[i].address)

    # Static ABI verification: every path must reach a ret with esp exactly at the pushed return
    # address, and every out-of-body transfer must happen with the frame unwound.
    state, verify_findings = _abstract_deltas(fn_addr, insns, insn_addrs, jt_map)
    findings = findings + verify_findings

    # Dynamic intra-function switch: 'jmp reg/mem' with the frame still live and no static table.
    # The emitted site stores the target in cpu->eip and returns; the dispatch prologue re-enters at
    # that label and x86_call loops while eip != 0 (flat native stack, shared frame unwound once).
    dispatch_sites = set()
    for ins in insns:
        if _flow_kind(ins) != "jmp":
            continue
        if ins.operands and ins.operands[0].type == X86_OP_IMM:
            continue
        if ins.address in jt_map:
            continue
        esp_d = state.get(ins.address, (None, None))[0]
        if esp_d is None or esp_d != 0:
            dispatch_sites.add(ins.address)
    if dispatch_sites:
        labels.update(insn_addrs)  # every instruction must be a legal re-entry point
        findings = [f for f in findings
                    if not (f[0] == "LIVE-FRAME-INDIRECT" and f[1] in dispatch_sites)]
    for kind, pc, detail in findings:
        print(f"[lift] {kind} 0x{fn_addr:08x}@0x{pc:08x}: {detail}", file=sys.stderr)

    out = [f"void x86_sub_{fn_addr:08x}(X86Cpu* cpu) {{", "    uint32_t tmp32 = 0; uint64_t tmp64 = 0; (void)tmp32; (void)tmp64;"]
    if dispatch_sites:
        out.append("    extern void x86_reentry_fallback(X86Cpu* cpu, uint32_t eip);")
        out.append("    if (cpu->eip != 0u) {")
        out.append("        uint32_t _re = cpu->eip; cpu->eip = 0u;")
        out.append("        switch (_re) {")
        for a in sorted(insn_addrs):
            out.append(f"            case 0x{a:08x}u: goto L_{a:08x};")
        out.append("            default: x86_reentry_fallback(cpu, _re); return;")
        out.append("        }")
        out.append("    }")

    prev_ins = None
    for ins in insns:
        if prev_ins is not None and prev_ins.address + prev_ins.size != ins.address:
            if prev_ins.mnemonic not in ("jmp", "ret"):
                out.append(f"    goto L_{ins.address:08x};")
        prev_ins = ins
        if ins.address in labels:
            out.append(f"L_{ins.address:08x}:;")
        m = ins.mnemonic
        ops = ins.operands
        s = []

        if m in ("cld", "emms"):
            # DF is never set by this binary (0 std sites), so rep* may assume forward direction;
            # EMMS only resets MMX state, which the runtime does not model (MMX forms trap anyway).
            pass
        elif m == "std":
            s.append(f"x86_unimplemented(cpu, 0x{ins.address:08x}u); return;")
        elif m == "ldmxcsr" and len(ops) == 1 and ops[0].type == X86_OP_MEM:
            s.append(f"bs_set_mxcsr(MEM32({mem_ea(ops[0])}));")
        elif m == "stmxcsr" and len(ops) == 1 and ops[0].type == X86_OP_MEM:
            s.append(f"MEM32({mem_ea(ops[0])}) = bs_get_mxcsr();")
        elif _uses_mmx(ops) and m not in ("movq", "movd", "pxor", "cvtpi2ps", "pslld", "psrld", "psrad", "pcmpgtw", "punpcklwd", "punpckhwd", "pinsrw"):
            s.append(f"x86_unimplemented(cpu, 0x{ins.address:08x}u); return;")
        elif m in ("nop", "endbr32", "data16"):
            pass
        elif m == "mov" and len(ops) == 2:
            s.append(write_op(ops[0], read_op(ops[1], ops[0].size)))
        elif m == "movzx" and len(ops) == 2:
            s.append(write_op(ops[0], read_op(ops[1])))
        elif m == "movsx" and len(ops) == 2:
            src = read_op(ops[1])
            cast = "(int32_t)(int8_t)" if ops[1].size == 1 else "(int32_t)(int16_t)"
            s.append(write_op(ops[0], f"(uint32_t)({cast}({src}))"))
        elif m == "lea" and len(ops) == 2:
            s.append(write_op(ops[0], mem_ea(ops[1])))
        elif m == "push" and len(ops) == 1:
            if ops[0].type == X86_OP_REG and ops[0].reg == X86_REG_ESP:
                # push esp pushes the PRE-decrement value
                s += ["{ uint32_t _v = cpu->esp; cpu->esp -= 4u; MEM32(cpu->esp) = _v; }"]
            else:
                val = read_op(ops[0])
                s += ["cpu->esp -= 4u;", f"MEM32(cpu->esp) = (uint32_t)({val});"]
        elif m == "pop" and len(ops) == 1:
            s += [write_op(ops[0], "MEM32(cpu->esp)"), "cpu->esp += 4u;"]
        elif m == "leave":
            s += ["cpu->esp = cpu->ebp;", "cpu->ebp = MEM32(cpu->esp);", "cpu->esp += 4u;"]
        elif m == "cdq":
            s.append("cpu->edx = ((int32_t)cpu->eax < 0) ? 0xFFFFFFFFu : 0u;")
        elif m in ("add", "sub", "adc", "sbb") and len(ops) == 2:
            a, b = read_op(ops[0]), read_op(ops[1], ops[0].size)
            bits = ops[0].size * 8
            mask = (1 << bits) - 1
            if m in ("add", "adc"):
                c = " + cpu->cf" if m == "adc" else ""
                s.append(f"tmp64 = (uint64_t)(uint32_t)({a}) + (uint64_t)(uint32_t)({b}){c};")
                s.append(f"cpu->cf = (tmp64 >> {bits}) & 1u;")
                s.append(f"cpu->of = (((~((uint32_t)({a}) ^ (uint32_t)({b}))) & ((uint32_t)({a}) ^ (uint32_t)tmp64)) >> {bits - 1}) & 1u;")
            else:
                c = " + cpu->cf" if m == "sbb" else ""
                s.append(f"tmp64 = (uint64_t)(uint32_t)({a}) - ((uint64_t)(uint32_t)({b}){c});")
                s.append(f"cpu->cf = ((uint64_t)(uint32_t)({a}) < ((uint64_t)(uint32_t)({b}){c})) ? 1u : 0u;")
                s.append(f"cpu->of = ((((uint32_t)({a}) ^ (uint32_t)({b})) & ((uint32_t)({a}) ^ (uint32_t)tmp64)) >> {bits - 1}) & 1u;")
            s.append(write_op(ops[0], f"(uint32_t)(tmp64 & 0x{mask:x}u)"))
            s += set_flags_sz("tmp64", bits)
        elif m in ("inc", "dec") and len(ops) == 1:
            a = read_op(ops[0])
            bits = ops[0].size * 8
            op_s = "+ 1u" if m == "inc" else "- 1u"
            s.append(f"tmp32 = (uint32_t)({a}) {op_s};")
            s.append(write_op(ops[0], "tmp32"))
            s += set_flags_sz("tmp32", bits)
        elif m in ("and", "or", "xor") and len(ops) == 2:
            a, b = read_op(ops[0]), read_op(ops[1], ops[0].size)
            c_op = {"and": "&", "or": "|", "xor": "^"}[m]
            bits = ops[0].size * 8
            s.append(f"tmp32 = (uint32_t)({a}) {c_op} (uint32_t)({b});")
            s.append(write_op(ops[0], "tmp32"))
            s += set_flags_sz("tmp32", bits)
            s += ["cpu->cf = 0;", "cpu->of = 0;"]
        elif m == "neg" and len(ops) == 1:
            a = read_op(ops[0])
            bits = ops[0].size * 8
            s.append(f"cpu->cf = ((uint32_t)({a}) != 0); tmp32 = (uint32_t)(-(int32_t)({a}));")
            s.append(write_op(ops[0], "tmp32"))
            s += set_flags_sz("tmp32", bits)
        elif m == "not" and len(ops) == 1:
            s.append(write_op(ops[0], f"~({read_op(ops[0])})"))
        elif m in ("shl", "sal", "shr", "sar") and len(ops) == 2:
            a, b = read_op(ops[0]), read_op(ops[1])
            bits = ops[0].size * 8
            if m in ("shl", "sal"):
                s.append(f"tmp32 = (uint32_t)({a}) << (({b}) & 31u);")
            elif m == "shr":
                s.append(f"tmp32 = (uint32_t)({a}) >> (({b}) & 31u);")
            else:
                scast = "(int32_t)(int8_t)" if bits == 8 else ("(int32_t)(int16_t)" if bits == 16 else "(int32_t)")
                s.append(f"tmp32 = (uint32_t)({scast}({a}) >> (({b}) & 31u));")
            s.append(write_op(ops[0], "tmp32"))
            s += set_flags_sz("tmp32", bits)
        elif m == "cmp" and len(ops) == 2:
            a, b = read_op(ops[0]), read_op(ops[1], ops[0].size)
            bits = ops[0].size * 8
            s.append(f"tmp64 = (uint64_t)(uint32_t)({a}) - (uint64_t)(uint32_t)({b});")
            s.append(f"cpu->cf = ((uint32_t)({a}) < (uint32_t)({b})) ? 1u : 0u;")
            s.append(f"cpu->of = ((((uint32_t)({a}) ^ (uint32_t)({b})) & ((uint32_t)({a}) ^ (uint32_t)tmp64)) >> {bits - 1}) & 1u;")
            s += set_flags_sz("tmp64", bits)
        elif m == "test" and len(ops) == 2:
            a, b = read_op(ops[0]), read_op(ops[1], ops[0].size)
            bits = ops[0].size * 8
            s.append(f"tmp32 = (uint32_t)({a}) & (uint32_t)({b});")
            s += set_flags_sz("tmp32", bits)
            s += ["cpu->cf = 0;", "cpu->of = 0;"]
        elif m == "bt" and len(ops) == 2:
            a, b = read_op(ops[0]), read_op(ops[1], ops[0].size)
            s.append(f"cpu->cf = ((uint32_t)({a}) >> (({b}) & 31u)) & 1u;")
        elif m == "bsr" and len(ops) == 2:
            b = read_op(ops[1])
            s += [f"tmp32 = (uint32_t)({b});", "cpu->zf = (tmp32 == 0);", f"if (!cpu->zf) {{ {write_op(ops[0], '(uint32_t)(31 - __builtin_clz(tmp32))')} }}"]
        elif m == "bsf" and len(ops) == 2:
            b = read_op(ops[1])
            s += [f"tmp32 = (uint32_t)({b});", "cpu->zf = (tmp32 == 0);", f"if (!cpu->zf) {{ {write_op(ops[0], '(uint32_t)__builtin_ctz(tmp32)')} }}"]
        elif m == "cwde":
            s.append("cpu->eax = (uint32_t)(int32_t)(int16_t)(cpu->eax & 0xFFFFu);")
        elif m == "mul" and len(ops) == 1 and ops[0].size == 1:
            a = read_op(ops[0])
            s += [
                f"tmp32 = (uint32_t)(cpu->eax & 0xFFu) * (uint32_t)((uint8_t)({a}));",
                "cpu->eax = (cpu->eax & 0xFFFF0000u) | (tmp32 & 0xFFFFu);",
                "cpu->cf = ((tmp32 >> 8) != 0u) ? 1u : 0u;",
                "cpu->of = cpu->cf;",
            ]
        elif m == "mul" and len(ops) == 1 and ops[0].size == 4:
            a = read_op(ops[0])
            s += [
                f"tmp64 = (uint64_t)(uint32_t)cpu->eax * (uint64_t)(uint32_t)({a});",
                "cpu->eax = (uint32_t)tmp64;",
                "cpu->edx = (uint32_t)(tmp64 >> 32);",
                "cpu->cf = (cpu->edx != 0) ? 1u : 0u;",
                "cpu->of = cpu->cf;",
            ]
        elif m == "imul" and len(ops) == 1 and ops[0].size == 4:
            a = read_op(ops[0])
            s += [
                f"{{ int64_t _p = (int64_t)(int32_t)cpu->eax * (int64_t)(int32_t)({a});",
                "  cpu->eax = (uint32_t)_p; cpu->edx = (uint32_t)((uint64_t)_p >> 32);",
                "  cpu->cf = (_p != (int64_t)(int32_t)cpu->eax) ? 1u : 0u; cpu->of = cpu->cf; }",
            ]
        elif m == "div" and len(ops) == 1 and ops[0].size == 4:
            a = read_op(ops[0])
            s.append(f"{{ uint64_t _n = ((uint64_t)cpu->edx << 32) | cpu->eax; uint32_t _d = (uint32_t)({a}); if (_d == 0u) {{ x86_unimplemented(cpu, 0x{ins.address:08x}u); return; }} cpu->eax = (uint32_t)(_n / _d); cpu->edx = (uint32_t)(_n % _d); }}")
        elif m == "div" and len(ops) == 1 and ops[0].size == 2:
            a = read_op(ops[0], 2)
            s.append(f"{{ uint32_t _n = ((cpu->edx & 0xFFFFu) << 16) | (cpu->eax & 0xFFFFu); uint32_t _d = (uint32_t)(uint16_t)({a}); if (_d == 0u) {{ x86_unimplemented(cpu, 0x{ins.address:08x}u); return; }} cpu->eax = (cpu->eax & 0xFFFF0000u) | ((_n / _d) & 0xFFFFu); cpu->edx = (cpu->edx & 0xFFFF0000u) | ((_n % _d) & 0xFFFFu); }}")
        elif m == "div" and len(ops) == 1 and ops[0].size == 1:
            a = read_op(ops[0], 1)
            s.append(f"{{ uint32_t _n = cpu->eax & 0xFFFFu; uint32_t _d = (uint32_t)(uint8_t)({a}); if (_d == 0u) {{ x86_unimplemented(cpu, 0x{ins.address:08x}u); return; }} cpu->eax = (cpu->eax & 0xFFFF0000u) | ((_n / _d) & 0xFFu) | (((_n % _d) & 0xFFu) << 8); }}")
        elif m == "idiv" and len(ops) == 1 and ops[0].size == 4:
            a = read_op(ops[0])
            s.append(f"{{ int64_t _n = (int64_t)(((uint64_t)cpu->edx << 32) | cpu->eax); int32_t _d = (int32_t)({a}); if (_d == 0) {{ x86_unimplemented(cpu, 0x{ins.address:08x}u); return; }} cpu->eax = (uint32_t)(int32_t)(_n / _d); cpu->edx = (uint32_t)(int32_t)(_n % _d); }}")
        elif m == "idiv" and len(ops) == 1 and ops[0].size == 2:
            a = read_op(ops[0], 2)
            s.append(f"{{ int32_t _n = (int32_t)(((cpu->edx & 0xFFFFu) << 16) | (cpu->eax & 0xFFFFu)); int32_t _d = (int32_t)(int16_t)({a}); if (_d == 0 || (_n == (-2147483647 - 1) && _d == -1)) {{ x86_unimplemented(cpu, 0x{ins.address:08x}u); return; }} cpu->eax = (cpu->eax & 0xFFFF0000u) | ((uint32_t)(_n / _d) & 0xFFFFu); cpu->edx = (cpu->edx & 0xFFFF0000u) | ((uint32_t)(_n % _d) & 0xFFFFu); }}")
        elif m == "idiv" and len(ops) == 1 and ops[0].size == 1:
            a = read_op(ops[0], 1)
            s.append(f"{{ int32_t _n = (int32_t)(int16_t)(cpu->eax & 0xFFFFu); int32_t _d = (int32_t)(int8_t)({a}); if (_d == 0) {{ x86_unimplemented(cpu, 0x{ins.address:08x}u); return; }} cpu->eax = (cpu->eax & 0xFFFF0000u) | ((uint32_t)(_n / _d) & 0xFFu) | (((uint32_t)(_n % _d) & 0xFFu) << 8); }}")
        elif m == "imul" and len(ops) == 2:
            a, b = read_op(ops[0]), read_op(ops[1])
            s.append(write_op(ops[0], f"(uint32_t)((int32_t)({a}) * (int32_t)({b}))"))
        elif m == "imul" and len(ops) == 3:
            b, c = read_op(ops[1]), read_op(ops[2])
            s.append(write_op(ops[0], f"(uint32_t)((int32_t)({b}) * (int32_t)({c}))"))
        elif m == "jmp" and len(ops) == 1:
            if ops[0].type == X86_OP_IMM:
                tgt = ops[0].imm & 0xFFFFFFFF
                if tgt in insn_addrs:
                    s.append(f"goto L_{tgt:08x};")
                else:
                    callees.add(tgt)
                    s += [f"x86_call(cpu, 0x{tgt:08x}u);", "return;"]
            elif ins.address in jt_map:
                cases = " ".join(f"case 0x{t:08x}u: goto L_{t:08x};" for t in jt_map[ins.address])
                dflt = ("cpu->eip = _jt; return;" if ins.address in dispatch_sites
                        else "x86_call(cpu, _jt); return;")
                s.append(f"{{ uint32_t _jt = {read_op(ops[0])}; switch (_jt) {{ {cases} default: {dflt} }} }}")
            elif ins.address in dispatch_sites:
                s += [f"cpu->eip = (uint32_t)({read_op(ops[0])});", "return;"]
            else:
                s += [f"x86_call(cpu, {read_op(ops[0])});", "return;"]
        elif m in ("jecxz", "jrcxz") and len(ops) == 1 and ops[0].type == X86_OP_IMM:
            tgt = ops[0].imm & 0xFFFFFFFF
            if tgt in insn_addrs:
                s.append(f"if (cpu->ecx == 0u) goto L_{tgt:08x};")
            else:
                callees.add(tgt)
                s.append(f"if (cpu->ecx == 0u) {{ x86_call(cpu, 0x{tgt:08x}u); return; }}")
        elif m in ("loop", "loope", "loopne", "loopz", "loopnz") and len(ops) == 1 and ops[0].type == X86_OP_IMM:
            tgt = ops[0].imm & 0xFFFFFFFF
            extra = {"loop": "", "loope": " && cpu->zf", "loopz": " && cpu->zf",
                     "loopne": " && !cpu->zf", "loopnz": " && !cpu->zf"}[m]
            if tgt in insn_addrs:
                s.append(f"{{ cpu->ecx -= 1u; if (cpu->ecx != 0u{extra}) goto L_{tgt:08x}; }}")
            else:
                callees.add(tgt)
                s.append(f"{{ cpu->ecx -= 1u; if (cpu->ecx != 0u{extra}) {{ x86_call(cpu, 0x{tgt:08x}u); return; }} }}")
        elif m in JCC_COND and len(ops) == 1 and ops[0].type == X86_OP_IMM:
            tgt = ops[0].imm & 0xFFFFFFFF
            if tgt in insn_addrs:
                s.append(f"if ({JCC_COND[m]}) goto L_{tgt:08x};")
            else:
                callees.add(tgt)
                s.append(f"if ({JCC_COND[m]}) {{ x86_call(cpu, 0x{tgt:08x}u); return; }}")
        elif m.startswith("set") and f"j{m[3:]}" in JCC_COND and len(ops) == 1:
            s.append(write_op(ops[0], f"({JCC_COND['j' + m[3:]]}) ? 1u : 0u"))
        elif m.startswith("cmov") and f"j{m[4:]}" in JCC_COND and len(ops) == 2:
            s.append(f"if ({JCC_COND['j' + m[4:]]}) {{ {write_op(ops[0], read_op(ops[1]))} }}")
        elif m == "call" and len(ops) == 1:
            if ops[0].type == X86_OP_IMM:
                tgt_val = ops[0].imm & 0xFFFFFFFF
                s += ["cpu->esp -= 4u;", f"MEM32(cpu->esp) = 0x{ins.address + ins.size:08x}u;"]
                if tgt_val == ins.address + ins.size:
                    pass
                else:
                    callees.add(tgt_val)
                    s.append(f"x86_call(cpu, 0x{tgt_val:08x}u);")
            else:
                s += [
                    "cpu->esp -= 4u;",
                    f"MEM32(cpu->esp) = 0x{ins.address + ins.size:08x}u;",
                    f"x86_call(cpu, {read_op(ops[0])});",
                ]
        elif m == "ret":
            imm = (ops[0].imm & 0xFFFF) if (ops and ops[0].type == X86_OP_IMM) else 0
            s += [f"cpu->esp += {4 + imm}u;", "return;"]
        elif m in ("iret", "iretd", "retf", "retfq", "int", "int1", "int3", "ud2", "hlt"):
            s.append(f"x86_unimplemented(cpu, 0x{ins.address:08x}u); return;")
        elif m == "rep stosd":
            s += ["while (cpu->ecx--) { MEM32(cpu->edi) = cpu->eax; cpu->edi += 4u; } cpu->ecx = 0;"]
        elif m == "rep stosb":
            s += ["while (cpu->ecx--) { MEM8(cpu->edi) = (uint8_t)cpu->eax; cpu->edi += 1u; } cpu->ecx = 0;"]
        elif m == "rep movsd":
            s += ["while (cpu->ecx--) { MEM32(cpu->edi) = MEM32(cpu->esi); cpu->edi += 4u; cpu->esi += 4u; } cpu->ecx = 0;"]
        elif m == "rep movsb":
            s += ["while (cpu->ecx--) { MEM8(cpu->edi) = MEM8(cpu->esi); cpu->edi += 1u; cpu->esi += 1u; } cpu->ecx = 0;"]
        elif m == "movq" and len(ops) == 2:
            if ops[0].type == X86_OP_REG and ops[1].type == X86_OP_MEM and ops[0].reg in XMM_REG:
                s.append(f"cpu->xmm[{XMM_REG[ops[0].reg]}][0] = MEM64({mem_ea(ops[1])}); cpu->xmm[{XMM_REG[ops[0].reg]}][1] = 0u;")
            elif ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_REG and ops[1].reg in XMM_REG:
                s.append(f"MEM64({mem_ea(ops[0])}) = cpu->xmm[{XMM_REG[ops[1].reg]}][0];")
            elif ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG and ops[0].reg in XMM_REG and ops[1].reg in XMM_REG:
                s.append(f"cpu->xmm[{XMM_REG[ops[0].reg]}][0] = cpu->xmm[{XMM_REG[ops[1].reg]}][0]; cpu->xmm[{XMM_REG[ops[0].reg]}][1] = 0u;")
            elif ops[0].type == X86_OP_REG and ops[1].type == X86_OP_MEM and ops[0].reg in MM_REG:
                s.append(f"cpu->mm[{MM_REG[ops[0].reg]}] = MEM64({mem_ea(ops[1])});")
            elif ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_REG and ops[1].reg in MM_REG:
                s.append(f"MEM64({mem_ea(ops[0])}) = cpu->mm[{MM_REG[ops[1].reg]}];")
            elif ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG and ops[0].reg in MM_REG and ops[1].reg in MM_REG:
                s.append(f"cpu->mm[{MM_REG[ops[0].reg]}] = cpu->mm[{MM_REG[ops[1].reg]}];")
            elif ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG and ops[0].reg in XMM_REG and ops[1].reg in MM_REG:
                s.append(f"cpu->xmm[{XMM_REG[ops[0].reg]}][0] = cpu->mm[{MM_REG[ops[1].reg]}]; cpu->xmm[{XMM_REG[ops[0].reg]}][1] = 0u;")
            elif ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG and ops[0].reg in MM_REG and ops[1].reg in XMM_REG:
                s.append(f"cpu->mm[{MM_REG[ops[0].reg]}] = cpu->xmm[{XMM_REG[ops[1].reg]}][0];")
        elif m in ("movlps", "movlpd", "movhps", "movhpd") and len(ops) == 2:
            lane = 1 if m in ("movhps", "movhpd") else 0
            if ops[0].type == X86_OP_REG and ops[1].type == X86_OP_MEM and ops[0].reg in XMM_REG:
                s.append(f"cpu->xmm[{XMM_REG[ops[0].reg]}][{lane}] = MEM64({mem_ea(ops[1])});")
            elif ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_REG and ops[1].reg in XMM_REG:
                s.append(f"MEM64({mem_ea(ops[0])}) = cpu->xmm[{XMM_REG[ops[1].reg]}][{lane}];")
        elif m in ("movsd", "movss") and len(ops) == 2:
            if m == "movsd":
                if ops[0].type == X86_OP_REG and ops[1].type == X86_OP_MEM and ops[0].reg in XMM_REG:
                    s.append(f"cpu->xmm[{XMM_REG[ops[0].reg]}][0] = MEM64({mem_ea(ops[1])}); cpu->xmm[{XMM_REG[ops[0].reg]}][1] = 0u;")
                elif ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_REG and ops[1].reg in XMM_REG:
                    s.append(f"MEM64({mem_ea(ops[0])}) = cpu->xmm[{XMM_REG[ops[1].reg]}][0];")
                elif ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG and ops[0].reg in XMM_REG and ops[1].reg in XMM_REG:
                    s.append(f"cpu->xmm[{XMM_REG[ops[0].reg]}][0] = cpu->xmm[{XMM_REG[ops[1].reg]}][0];")
            else:
                if ops[0].type == X86_OP_REG and ops[1].type == X86_OP_MEM and ops[0].reg in XMM_REG:
                    s.append(f"cpu->xmm[{XMM_REG[ops[0].reg]}][0] = (uint64_t)MEM32({mem_ea(ops[1])}); cpu->xmm[{XMM_REG[ops[0].reg]}][1] = 0u;")
                elif ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_REG and ops[1].reg in XMM_REG:
                    s.append(f"MEM32({mem_ea(ops[0])}) = (uint32_t)cpu->xmm[{XMM_REG[ops[1].reg]}][0];")
                elif ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG and ops[0].reg in XMM_REG and ops[1].reg in XMM_REG:
                    d = XMM_REG[ops[0].reg]
                    sr = XMM_REG[ops[1].reg]
                    s.append(f"cpu->xmm[{d}][0] = (cpu->xmm[{d}][0] & 0xFFFFFFFF00000000ULL) | (uint64_t)(uint32_t)cpu->xmm[{sr}][0];")
        elif m in ("movaps", "movups", "movapd", "movupd", "movdqa", "movdqu") and len(ops) == 2:
            if ops[0].type == X86_OP_REG and ops[1].type == X86_OP_MEM and ops[0].reg in XMM_REG:
                s.append(f"{{ uint32_t _ea = {mem_ea(ops[1])}; cpu->xmm[{XMM_REG[ops[0].reg]}][0] = MEM64(_ea); cpu->xmm[{XMM_REG[ops[0].reg]}][1] = MEM64(_ea + 8u); }}")
            elif ops[0].type == X86_OP_MEM and ops[1].type == X86_OP_REG and ops[1].reg in XMM_REG:
                s.append(f"{{ uint32_t _ea = {mem_ea(ops[0])}; MEM64(_ea) = cpu->xmm[{XMM_REG[ops[1].reg]}][0]; MEM64(_ea + 8u) = cpu->xmm[{XMM_REG[ops[1].reg]}][1]; }}")
            elif ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG and ops[0].reg in XMM_REG and ops[1].reg in XMM_REG:
                s.append(f"cpu->xmm[{XMM_REG[ops[0].reg]}][0] = cpu->xmm[{XMM_REG[ops[1].reg]}][0]; cpu->xmm[{XMM_REG[ops[0].reg]}][1] = cpu->xmm[{XMM_REG[ops[1].reg]}][1];")
        elif m in ("xorps", "pxor") and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[1].type == X86_OP_REG and ops[0].reg == ops[1].reg and ops[0].reg in XMM_REG:
            s.append(f"cpu->xmm[{XMM_REG[ops[0].reg]}][0] = 0; cpu->xmm[{XMM_REG[ops[0].reg]}][1] = 0;")
        elif m == "pxor" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in MM_REG:
            d = MM_REG[ops[0].reg]
            if ops[1].type == X86_OP_REG and ops[1].reg in MM_REG:
                s.append(f"cpu->mm[{d}] ^= cpu->mm[{MM_REG[ops[1].reg]}];")
            elif ops[1].type == X86_OP_MEM:
                s.append(f"cpu->mm[{d}] ^= MEM64({mem_ea(ops[1])});")
        elif m == "cvtpi2ps" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            src = f"cpu->mm[{MM_REG[ops[1].reg]}]" if (ops[1].type == X86_OP_REG and ops[1].reg in MM_REG) else f"MEM64({mem_ea(ops[1])})"
            s.append(f"{{ uint64_t _u = {src}; int32_t _i[2]; float _f[2]; memcpy(_i, &_u, 8); _f[0]=(float)_i[0]; _f[1]=(float)_i[1]; memcpy(&cpu->xmm[{d}][0], _f, 8); }}")
        elif m in ("cvttss2si", "cvtss2si", "cvttsd2si", "cvtsd2si") and len(ops) == 2:
            if m in ("cvttss2si", "cvtss2si"):
                src = f"MEM32({mem_ea(ops[1])})" if ops[1].type == X86_OP_MEM else f"(uint32_t)cpu->xmm[{XMM_REG[ops[1].reg]}][0]"
                expr = "(uint32_t)(int32_t)_f" if m == "cvttss2si" else "(uint32_t)(int32_t)nearbyintf(_f)"
                s.append(f"{{ uint32_t _u = {src}; float _f; memcpy(&_f, &_u, 4); {write_op(ops[0], expr)} }}")
            else:
                src = f"MEM64({mem_ea(ops[1])})" if ops[1].type == X86_OP_MEM else f"cpu->xmm[{XMM_REG[ops[1].reg]}][0]"
                expr = "(uint32_t)(int32_t)_d" if m == "cvttsd2si" else "(uint32_t)(int32_t)nearbyint(_d)"
                s.append(f"{{ uint64_t _u = {src}; double _d; memcpy(&_d, &_u, 8); {write_op(ops[0], expr)} }}")
        elif m == "fld" and len(ops) == 1 and ops[0].type == X86_OP_REG and ops[0].reg in ST_REG:
            # FLD ST(i): duplicate the i-th FPU stack slot (relative to the old top) onto
            # the top of the stack.  Capstone reports d9 c0 as fld st0 with a reg operand,
            # which the memory-only form above did not cover (Task 19 trap 0x006e8855).
            idx = ST_REG[ops[0].reg]
            s.append(f"{{ double _v = cpu->st[(cpu->st_top + {idx}) & 7]; "
                     f"cpu->st_top = (cpu->st_top - 1) & 7; cpu->st[cpu->st_top] = _v; }}")
        elif m == "fld" and len(ops) == 1 and ops[0].type == X86_OP_MEM:
            ea = mem_ea(ops[0])
            if ops[0].size == 8:
                s.append(f"{{ uint64_t _b = MEM64({ea}); memcpy(&cpu->st[(cpu->st_top = (cpu->st_top - 1) & 7)], &_b, 8); }}")
            else:
                s.append(f"{{ uint32_t _b = MEM32({ea}); float _f; memcpy(&_f, &_b, 4); cpu->st[(cpu->st_top = (cpu->st_top - 1) & 7)] = (double)_f; }}")
        elif m in ("fstp", "fst") and len(ops) == 1:
            if ops[0].type == X86_OP_MEM:
                ea = mem_ea(ops[0])
                if ops[0].size == 8:
                    s.append(f"{{ uint64_t _b; memcpy(&_b, &cpu->st[cpu->st_top], 8); MEM64({ea}) = _b; }}")
                else:
                    s.append(f"{{ float _f = (float)cpu->st[cpu->st_top]; uint32_t _b; memcpy(&_b, &_f, 4); MEM32({ea}) = _b; }}")
            elif ops[0].type == X86_OP_REG and ops[0].reg in ST_REG:
                idx = ST_REG[ops[0].reg]
                s.append(f"cpu->st[(cpu->st_top + {idx}) & 7] = cpu->st[cpu->st_top];")
            if m == "fstp":
                s.append("cpu->st_top = (cpu->st_top + 1) & 7;")
        # ---- SIMD scalar single-precision (reachable set: addss/subss/mulss/divss/minss/maxss) ----
        elif m in ("addss", "subss", "mulss", "divss", "minss", "maxss") and len(ops) == 2 \
                and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 32)
            fr = {"addss": "_fa + _fb", "subss": "_fa - _fb", "mulss": "_fa * _fb", "divss": "_fa / _fb",
                  "minss": "(_fa < _fb) ? _fa : _fb", "maxss": "(_fa > _fb) ? _fa : _fb"}[m]
            s.append(f"{{ uint32_t _a=(uint32_t)cpu->xmm[{d}][0], _b=(uint32_t)({b}); float _fa,_fb,_fr; "
                     f"memcpy(&_fa,&_a,4); memcpy(&_fb,&_b,4); _fr={fr}; memcpy(&cpu->xmm[{d}][0],&_fr,4); }}")
        elif m in ("sqrtss", "rsqrtss", "rcpss") and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 32)
            expr = "sqrtf(_f)" if m == "sqrtss" else ("1.0f / sqrtf(_f)" if m == "rsqrtss" else "1.0f / _f")
            s.append(f"{{ uint32_t _b=(uint32_t)({b}); float _f,_r; memcpy(&_f,&_b,4); _r={expr}; "
                     f"memcpy(&cpu->xmm[{d}][0],&_r,4); }}")
        # ---- SIMD scalar double-precision ----
        elif m in ("addsd", "subsd", "mulsd", "divsd", "minsd", "maxsd") and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 64)
            dr = {"addsd": "_da + _db", "subsd": "_da - _db", "mulsd": "_da * _db", "divsd": "_da / _db",
                  "minsd": "(_da < _db) ? _da : _db", "maxsd": "(_da > _db) ? _da : _db"}[m]
            s.append(f"{{ uint64_t _a=cpu->xmm[{d}][0], _b=(uint64_t)({b}); double _da,_db,_dr; "
                     f"memcpy(&_da,&_a,8); memcpy(&_db,&_b,8); _dr={dr}; memcpy(&cpu->xmm[{d}][0],&_dr,8); }}")
        elif m == "sqrtsd" and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 64)
            s.append(f"{{ uint64_t _b=(uint64_t)({b}); double _d,_r; memcpy(&_d,&_b,8); _r=sqrt(_d); "
                     f"memcpy(&cpu->xmm[{d}][0],&_r,8); }}")
        elif m == "cvtss2sd" and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 32)
            s.append(f"{{ uint32_t _u=(uint32_t)({b}); float _f; double _dr; memcpy(&_f,&_u,4); "
                     f"_dr=(double)_f; memcpy(&cpu->xmm[{d}][0],&_dr,8); }}")
        elif m == "cvtsd2ss" and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 64)
            s.append(f"{{ uint64_t _u=(uint64_t)({b}); double _d; float _fr; memcpy(&_d,&_u,8); "
                     f"_fr=(float)_d; memcpy(&cpu->xmm[{d}][0],&_fr,4); }}")
        elif m == "cvtsi2ss" and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            src = read_op(ops[1], 4)
            s.append(f"{{ int32_t _i=(int32_t)({src}); float _f=(float)_i; "
                     f"memcpy(&cpu->xmm[{d}][0],&_f,4); }}")
        elif m == "cvtsi2sd" and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            src = read_op(ops[1], 4)
            s.append(f"{{ int32_t _i=(int32_t)({src}); double _d=(double)_i; "
                     f"memcpy(&cpu->xmm[{d}][0],&_d,8); }}")
        # ---- SIMD compares (ZF/PF/CF, unordered => all three set) ----
        elif m in ("ucomiss", "comiss") and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 32)
            s.append(f"{{ uint32_t _a=(uint32_t)cpu->xmm[{d}][0], _b=(uint32_t)({b}); float _fa,_fb; "
                     f"memcpy(&_fa,&_a,4); memcpy(&_fb,&_b,4); "
                     f"if (_fa != _fa || _fb != _fb) {{ cpu->zf=1u; cpu->pf=1u; cpu->cf=1u; }} "
                     f"else {{ cpu->zf=(_fa==_fb); cpu->pf=0u; cpu->cf=(_fa<_fb); }} cpu->of=0u; cpu->sf=0u; }}")
        elif m in ("ucomisd", "comisd") and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 64)
            s.append(f"{{ uint64_t _a=cpu->xmm[{d}][0], _b=(uint64_t)({b}); double _da,_db; "
                     f"memcpy(&_da,&_a,8); memcpy(&_db,&_b,8); "
                     f"if (_da != _da || _db != _db) {{ cpu->zf=1u; cpu->pf=1u; cpu->cf=1u; }} "
                     f"else {{ cpu->zf=(_da==_db); cpu->pf=0u; cpu->cf=(_da<_db); }} cpu->of=0u; cpu->sf=0u; }}")
        # ---- SIMD packed (reachable: orpd/xorpd/subpd/haddpd/punpckldq/pinsrd/cmpneqss/roundsd) ----
        elif m == "subpd" and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 64)
            s.append(f"{{ uint64_t _a0=cpu->xmm[{d}][0], _b0=(uint64_t)({b}); double _x,_y; "
                     f"memcpy(&_x,&_a0,8); memcpy(&_y,&_b0,8); _x-=_y; memcpy(&cpu->xmm[{d}][0],&_x,8); }}")
        elif m == "haddpd" and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 64)
            s.append(f"{{ double _a[2],_b[2],_r[2]; memcpy(_a,cpu->xmm[{d}],16); "
                     f"{{ uint64_t _u=(uint64_t)({b}); memcpy(&_b[0],&_u,8); }} _b[1]=0.0; "
                     f"_r[0]=_a[1]+_a[0]; _r[1]=_b[1]+_b[0]; memcpy(cpu->xmm[{d}],_r,16); }}")
        elif m == "punpckldq" and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 64)
            s.append(f"{{ uint32_t _a[4],_b[4],_r[4]; uint64_t _u=(uint64_t)({b}); "
                     f"memcpy(_a,cpu->xmm[{d}],16); memcpy(_b,&_u,8); _b[2]=_b[3]=0u; "
                     f"_r[0]=_a[0]; _r[1]=_b[0]; _r[2]=_a[1]; _r[3]=_b[1]; memcpy(cpu->xmm[{d}],_r,16); }}")
        elif m == "punpcklwd" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 64)
            s.append(f"{{ uint16_t _a[8],_b[4],_r[8]; uint64_t _u=(uint64_t)({b}); "
                     f"memcpy(_a,cpu->xmm[{d}],16); memcpy(_b,&_u,8); "
                     f"_r[0]=_a[0]; _r[1]=_b[0]; _r[2]=_a[1]; _r[3]=_b[1]; "
                     f"_r[4]=_a[2]; _r[5]=_b[2]; _r[6]=_a[3]; _r[7]=_b[3]; memcpy(cpu->xmm[{d}],_r,16); }}")
        elif m == "punpcklwd" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in MM_REG:
            d = MM_REG[ops[0].reg]
            src = f"(uint32_t)cpu->mm[{MM_REG[ops[1].reg]}]" if (ops[1].type == X86_OP_REG and ops[1].reg in MM_REG) else f"MEM32({mem_ea(ops[1])})"
            s.append(f"{{ uint16_t _a[4],_b[2],_r[4]; uint32_t _u=(uint32_t)({src}); "
                     f"memcpy(_a,&cpu->mm[{d}],8); memcpy(_b,&_u,4); "
                     f"_r[0]=_a[0]; _r[1]=_b[0]; _r[2]=_a[1]; _r[3]=_b[1]; memcpy(&cpu->mm[{d}],_r,8); }}")
        elif m == "punpckhwd" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_bu")
            s.append(f"{{ uint16_t _a[8],_b[8],_r[8]; uint32_t _bu[4]; {load} "
                     f"memcpy(_a,cpu->xmm[{d}],16); memcpy(_b,_bu,16); "
                     f"_r[0]=_a[4]; _r[1]=_b[4]; _r[2]=_a[5]; _r[3]=_b[5]; "
                     f"_r[4]=_a[6]; _r[5]=_b[6]; _r[6]=_a[7]; _r[7]=_b[7]; memcpy(cpu->xmm[{d}],_r,16); }}")
        elif m == "punpckhwd" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in MM_REG:
            d = MM_REG[ops[0].reg]
            src = f"cpu->mm[{MM_REG[ops[1].reg]}]" if (ops[1].type == X86_OP_REG and ops[1].reg in MM_REG) else f"MEM64({mem_ea(ops[1])})"
            s.append(f"{{ uint16_t _a[4],_b[4],_r[4]; uint64_t _u=(uint64_t)({src}); "
                     f"memcpy(_a,&cpu->mm[{d}],8); memcpy(_b,&_u,8); "
                     f"_r[0]=_a[2]; _r[1]=_b[2]; _r[2]=_a[3]; _r[3]=_b[3]; memcpy(&cpu->mm[{d}],_r,8); }}")
        elif m == "pcmpgtw" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_bu")
            s.append(f"{{ int16_t _a[8],_b[8]; uint32_t _bu[4]; {load} "
                     f"memcpy(_a,cpu->xmm[{d}],16); memcpy(_b,_bu,16); "
                     f"for (int _k=0;_k<8;_k++) _a[_k] = (_a[_k] > _b[_k]) ? (int16_t)-1 : (int16_t)0; "
                     f"memcpy(cpu->xmm[{d}],_a,16); }}")
        elif m == "pcmpgtw" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in MM_REG:
            d = MM_REG[ops[0].reg]
            src = f"cpu->mm[{MM_REG[ops[1].reg]}]" if (ops[1].type == X86_OP_REG and ops[1].reg in MM_REG) else f"MEM64({mem_ea(ops[1])})"
            s.append(f"{{ int16_t _a[4],_b[4]; uint64_t _u=(uint64_t)({src}); "
                     f"memcpy(_a,&cpu->mm[{d}],8); memcpy(_b,&_u,8); "
                     f"for (int _k=0;_k<4;_k++) _a[_k] = (_a[_k] > _b[_k]) ? (int16_t)-1 : (int16_t)0; "
                     f"memcpy(&cpu->mm[{d}],_a,8); }}")
        elif m == "punpcklbw" and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 64)
            s.append(f"{{ uint8_t _a[16],_b[8],_r[16]; uint64_t _u=(uint64_t)({b}); "
                     f"memcpy(_a,cpu->xmm[{d}],16); memcpy(_b,&_u,8); "
                     f"for (int _i=0;_i<8;_i++) {{ _r[2*_i]=_a[_i]; _r[2*_i+1]=_b[_i]; }} "
                     f"memcpy(cpu->xmm[{d}],_r,16); }}")
        elif m == "pinsrd" and len(ops) == 3:
            d = XMM_REG[ops[0].reg]
            idx = ops[2].imm & 3
            src = read_op(ops[1], 4)
            s.append(f"{{ uint32_t _q[4]; uint32_t _v=(uint32_t)({src}); memcpy(_q,cpu->xmm[{d}],16); "
                     f"_q[{idx}]=_v; memcpy(cpu->xmm[{d}],_q,16); }}")
        elif m == "pinsrw" and len(ops) == 3 and ops[2].type == X86_OP_IMM:
            src = f"(uint16_t)({read_op(ops[1], 2)})"
            if ops[0].type == X86_OP_REG and ops[0].reg in MM_REG:
                d = MM_REG[ops[0].reg]
                idx = ops[2].imm & 3
                s.append(f"{{ uint16_t _q[4]; uint16_t _v={src}; memcpy(_q,&cpu->mm[{d}],8); "
                         f"_q[{idx}]=_v; memcpy(&cpu->mm[{d}],_q,8); }}")
            else:
                d = XMM_REG[ops[0].reg]
                idx = ops[2].imm & 7
                s.append(f"{{ uint16_t _q[8]; uint16_t _v={src}; memcpy(_q,cpu->xmm[{d}],16); "
                         f"_q[{idx}]=_v; memcpy(cpu->xmm[{d}],_q,16); }}")
        elif m in ("extractps", "pextrd") and len(ops) == 3 and ops[1].type == X86_OP_REG and ops[1].reg in XMM_REG and ops[2].type == X86_OP_IMM:
            src_xmm = XMM_REG[ops[1].reg]
            idx = ops[2].imm & 3
            s.append(f"{{ uint32_t _q[4]; memcpy(_q,cpu->xmm[{src_xmm}],16); {write_op(ops[0], f'_q[{idx}]')} }}")
        elif m in ("pextrb", "pextrw") and len(ops) == 3 and ops[1].type == X86_OP_REG and ops[1].reg in XMM_REG and ops[2].type == X86_OP_IMM:
            src_xmm = XMM_REG[ops[1].reg]
            if m == "pextrb":
                idx = ops[2].imm & 15
                s.append(f"{{ {write_op(ops[0], f'(uint32_t)((uint8_t*)cpu->xmm[{src_xmm}])[{idx}]')} }}")
            else:
                idx = ops[2].imm & 7
                s.append(f"{{ uint16_t _q[8]; memcpy(_q,cpu->xmm[{src_xmm}],16); {write_op(ops[0], f'(uint32_t)_q[{idx}]')} }}")
        elif m == "insertps" and len(ops) == 3 and ops[2].type == X86_OP_IMM:
            d = XMM_REG[ops[0].reg]
            imm = ops[2].imm & 0xFF
            c_dst = (imm >> 4) & 3
            zmask = imm & 0xF
            if ops[1].type == X86_OP_REG and ops[1].reg in XMM_REG:
                s_reg = XMM_REG[ops[1].reg]
                c_src = (imm >> 6) & 3
                pick = f"uint32_t _s[4]; memcpy(_s,cpu->xmm[{s_reg}],16); uint32_t _v=_s[{c_src}];"
            else:
                pick = f"uint32_t _v=(uint32_t)({read_op(ops[1], 4)});"
            zcode = " ".join(f"_q[{k}]=0u;" for k in range(4) if (zmask >> k) & 1)
            s.append(f"{{ uint32_t _q[4]; memcpy(_q,cpu->xmm[{d}],16); {pick} "
                     f"_q[{c_dst}]=_v; {zcode} memcpy(cpu->xmm[{d}],_q,16); }}")
        elif m == "blendps" and len(ops) == 3 and ops[2].type == X86_OP_IMM:
            d = XMM_REG[ops[0].reg]
            imm = ops[2].imm & 0xF
            if ops[1].type == X86_OP_REG and ops[1].reg in XMM_REG:
                s_load = f"memcpy(_s,cpu->xmm[{XMM_REG[ops[1].reg]}],16);"
            else:
                ea = mem_addr(ops[1])
                s_load = f"{{ uint32_t _ea={ea}; uint64_t _q0=MEM64(_ea), _q1=MEM64(_ea+8u); memcpy(&_s[0],&_q0,8); memcpy(&_s[2],&_q1,8); }}"
            assigns = " ".join(f"_d[{k}]=_s[{k}];" for k in range(4) if (imm >> k) & 1)
            s.append(f"{{ uint32_t _d[4], _s[4]; memcpy(_d,cpu->xmm[{d}],16); {s_load} {assigns} memcpy(cpu->xmm[{d}],_d,16); }}")
        elif m == "blendpd" and len(ops) == 3 and ops[2].type == X86_OP_IMM:
            d = XMM_REG[ops[0].reg]
            imm = ops[2].imm & 0x3
            if ops[1].type == X86_OP_REG and ops[1].reg in XMM_REG:
                s_load = f"uint64_t _s0=cpu->xmm[{XMM_REG[ops[1].reg]}][0], _s1=cpu->xmm[{XMM_REG[ops[1].reg]}][1];"
            else:
                ea = mem_addr(ops[1])
                s_load = f"uint32_t _ea={ea}; uint64_t _s0=MEM64(_ea), _s1=MEM64(_ea+8u);"
            assigns = " ".join(f"cpu->xmm[{d}][{k}]=_s{k};" for k in range(2) if (imm >> k) & 1)
            s.append(f"{{ {s_load} {assigns} }}")
        elif m.startswith("cmp") and m[-2:] in ("ss", "sd", "ps", "pd") and len(ops) >= 2 \
                and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            # CMPSS/SD/PS/PD: Capstone folds imm<8 into an alias mnemonic (cmpless, cmpnltss, ...);
            # imm>=8 stays "cmpss" with the immediate as a third operand.  Result = lane mask.
            suf = m[-2:]
            cond = m[3:-2]
            d = XMM_REG[ops[0].reg]
            _PRED_BY_NAME = {
                "eq": "{a} == {b}", "lt": "{a} < {b}", "le": "{a} <= {b}",
                "unord": "({a} != {a}) || ({b} != {b})", "neq": "!({a} == {b})",
                "nlt": "!({a} < {b})", "nle": "!({a} <= {b})",
                "ord": "({a} == {a}) && ({b} == {b})",
            }
            _PRED_BY_IDX = ["{a} == {b}", "{a} < {b}", "{a} <= {b}",
                            "({a} != {a}) || ({b} != {b})", "!({a} == {b})",
                            "!({a} < {b})", "!({a} <= {b})",
                            "({a} == {a}) && ({b} == {b})"]
            if cond in _PRED_BY_NAME:
                pred = _PRED_BY_NAME[cond]
            elif len(ops) == 3 and ops[2].type == X86_OP_IMM:
                pred = _PRED_BY_IDX[ops[2].imm & 7]
            else:
                pred = None
            if pred is None:
                s.append(f"x86_unimplemented(cpu, 0x{ins.address:08x}u); return;")
            elif suf == "ss":
                b = _xmm_or_mem(ops[1], 32)
                expr = pred.format(a="_fa", b="_fb")
                s.append(f"{{ uint32_t _a0=(uint32_t)cpu->xmm[{d}][0], _b0=(uint32_t)({b}); float _fa,_fb; "
                         f"memcpy(&_fa,&_a0,4); memcpy(&_fb,&_b0,4); uint32_t _q[4]; memcpy(_q,cpu->xmm[{d}],16); "
                         f"_q[0] = ({expr}) ? 0xFFFFFFFFu : 0u; memcpy(cpu->xmm[{d}],_q,16); }}")
            elif suf == "sd":
                b = _xmm_or_mem(ops[1], 64)
                expr = pred.format(a="_da", b="_db")
                s.append(f"{{ uint64_t _a0=cpu->xmm[{d}][0], _b0=(uint64_t)({b}); double _da,_db; "
                         f"memcpy(&_da,&_a0,8); memcpy(&_db,&_b0,8); uint64_t _q[2]; memcpy(_q,cpu->xmm[{d}],16); "
                         f"_q[0] = ({expr}) ? 0xFFFFFFFFFFFFFFFFull : 0ull; memcpy(cpu->xmm[{d}],_q,16); }}")
            elif suf == "ps":
                load = _src128_f(ops[1], "_b")
                expr = pred.replace("{a}", "_a[_k]").replace("{b}", "_b[_k]")
                s.append(f"{{ float _a[4], _b[4]; memcpy(_a, cpu->xmm[{d}], 16); {load} "
                         f"uint32_t _q[4]; for (int _k = 0; _k < 4; _k++) "
                         f"_q[_k] = ({expr}) ? 0xFFFFFFFFu : 0u; memcpy(cpu->xmm[{d}], _q, 16); }}")
            else:
                load = _src128_f(ops[1], "_b")
                expr = pred.replace("{a}", "_a[_k]").replace("{b}", "_b[_k]")
                s.append(f"{{ double _a[2], _b[2]; memcpy(_a, cpu->xmm[{d}], 16); {load} "
                         f"uint64_t _q[2]; for (int _k = 0; _k < 2; _k++) "
                         f"_q[_k] = ({expr}) ? 0xFFFFFFFFFFFFFFFFull : 0ull; memcpy(cpu->xmm[{d}], _q, 16); }}")
        elif m in ("cvtdq2pd", "cvtps2pd", "cvtpd2ps", "cvtpd2dq", "cvttpd2dq") and len(ops) == 2 \
                and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            # Packed conversions with 64-bit sources/destinations (SSE2/SSE3 mixed-width forms).
            d = XMM_REG[ops[0].reg]
            src64 = (f"cpu->xmm[{XMM_REG[ops[1].reg]}][0]" if ops[1].type == X86_OP_REG
                     else f"MEM64({mem_ea(ops[1])})")
            if m == "cvtdq2pd":
                s.append(f"{{ uint64_t _u=(uint64_t)({src64}); int32_t _i[2]; double _a[2]; "
                         f"memcpy(_i,&_u,8); _a[0]=(double)_i[0]; _a[1]=(double)_i[1]; "
                         f"memcpy(cpu->xmm[{d}],_a,16); }}")
            elif m == "cvtps2pd":
                s.append(f"{{ uint64_t _u=(uint64_t)({src64}); float _f[2]; double _a[2]; "
                         f"memcpy(_f,&_u,8); _a[0]=(double)_f[0]; _a[1]=(double)_f[1]; "
                         f"memcpy(cpu->xmm[{d}],_a,16); }}")
            elif m == "cvtpd2ps":
                s.append(f"{{ uint64_t _u=(uint64_t)({src64}); double _d0; float _f[2]; "
                         f"memcpy(&_d0,&_u,8); _f[0]=(float)_d0; _f[1]=0.0f; "
                         f"memcpy(cpu->xmm[{d}],_f,8); }}")
            else:
                cast = "(int32_t)nearbyint(_dd)" if m == "cvtpd2dq" else "(int32_t)_dd"
                s.append(f"{{ uint64_t _u=(uint64_t)({src64}); double _dd; int32_t _i[2]; "
                         f"memcpy(&_dd,&_u,8); _i[0]={cast}; _i[1]=0; "
                         f"memcpy(cpu->xmm[{d}],_i,8); }}")
        elif m == "shufps" and len(ops) == 3 and ops[2].type == X86_OP_IMM \
                and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            # SHUFPS dst,src,imm: lanes 0-1 pick from old dst, lanes 2-3 from src.
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_s")
            imm = ops[2].imm & 0xFF
            s.append(f"{{ uint32_t _a[4], _s[4], _r[4]; memcpy(_a, cpu->xmm[{d}], 16); {load} "
                     f"_r[0]=_a[{imm} & 3]; _r[1]=_a[({imm} >> 2) & 3]; "
                     f"_r[2]=_s[({imm} >> 4) & 3]; _r[3]=_s[({imm} >> 6) & 3]; "
                     f"memcpy(cpu->xmm[{d}], _r, 16); }}")
        elif m == "shufpd" and len(ops) == 3 and ops[2].type == X86_OP_IMM \
                and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            # SHUFPD dst,src,imm: lane0 picks bit0 from old dst, lane1 picks bit1 from src.
            d = XMM_REG[ops[0].reg]
            load = _src128_q(ops[1], "_s")
            imm = ops[2].imm & 0xFF
            s.append(f"{{ uint64_t _a[2], _s[2], _r[2]; memcpy(_a, cpu->xmm[{d}], 16); {load} "
                     f"_r[0]=_a[{imm} & 1]; _r[1]=_s[({imm} >> 1) & 1]; memcpy(cpu->xmm[{d}], _r, 16); }}")
        elif m == "roundss" and len(ops) == 3:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 32)
            mode = ops[2].imm & 3
            expr = {0: "nearbyintf(_f0)", 1: "floorf(_f0)", 2: "ceilf(_f0)", 3: "truncf(_f0)"}[mode]
            s.append(f"{{ uint32_t _u=(uint32_t)({b}); float _f0,_fr; memcpy(&_f0,&_u,4); _fr={expr}; "
                     f"memcpy(&cpu->xmm[{d}][0],&_fr,4); }}")
        elif m == "roundsd" and len(ops) == 3:
            d = XMM_REG[ops[0].reg]
            b = _xmm_or_mem(ops[1], 64)
            mode = ops[2].imm & 3
            expr = {0: "nearbyint(_d0)", 1: "floor(_d0)", 2: "ceil(_d0)", 3: "trunc(_d0)"}[mode]
            s.append(f"{{ uint64_t _u=(uint64_t)({b}); double _d0,_dr; memcpy(&_d0,&_u,8); _dr={expr}; "
                     f"memcpy(&cpu->xmm[{d}][0],&_dr,8); }}")
        elif m == "pshufd" and len(ops) == 3:
            d = XMM_REG[ops[0].reg]
            imm = ops[2].imm & 0xFF
            s.append(f"{{ uint32_t _s[4], _r[4]; {_src128_i(ops[1], '_s')} "
                     f"for (int _k=0;_k<4;_k++) _r[_k]=_s[({imm}u >> (2u*_k)) & 3u]; memcpy(cpu->xmm[{d}], _r, 16); }}")
        elif m == "palignr" and len(ops) == 3 and ops[2].type == X86_OP_IMM \
                and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            imm = ops[2].imm & 0xFF
            load = _src128_i(ops[1], "_s")
            s.append(f"{{ uint8_t _buf[48] = {{0}}; uint32_t _s[4]; {load} "
                     f"memcpy(_buf, _s, 16); memcpy(_buf + 16, cpu->xmm[{d}], 16); "
                     f"memcpy(cpu->xmm[{d}], _buf + {min(imm, 32)}, 16); }}")
        elif m in ("orps", "andps", "andnps", "andnpd", "pandn", "orpd", "andpd", "xorpd", "xorps", "pxor") \
                and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_q(ops[1], "_b")
            if m in ("xorps", "xorpd", "pxor"):
                expr = "_a[_k] ^ _b[_k]"
            elif m in ("andps", "andpd"):
                expr = "_a[_k] & _b[_k]"
            elif m in ("andnps", "andnpd", "pandn"):
                expr = "(~_a[_k]) & _b[_k]"
            else:
                expr = "_a[_k] | _b[_k]"
            s.append(f"{{ uint64_t _a[2], _b[2]; memcpy(_a, cpu->xmm[{d}], 16); {load} "
                     f"for (int _k = 0; _k < 2; _k++) {{ _a[_k] = {expr}; }} memcpy(cpu->xmm[{d}], _a, 16); }}")
        elif m in ("sqrtps", "rsqrtps", "rcpps") and len(ops) == 2 \
                and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_f(ops[1], "_b")
            expr = {"sqrtps": "sqrtf(_b[_k])", "rsqrtps": "1.0f / sqrtf(_b[_k])", "rcpps": "1.0f / _b[_k]"}[m]
            s.append(f"{{ float _b[4]; {load} for (int _k = 0; _k < 4; _k++) _b[_k] = {expr}; memcpy(cpu->xmm[{d}], _b, 16); }}")
        elif m == "movmskps" and len(ops) == 2 and ops[1].type == X86_OP_REG and ops[1].reg in XMM_REG:
            src_xmm = XMM_REG[ops[1].reg]
            s.append(f"{{ uint32_t _q[4], _m=0u; memcpy(_q,cpu->xmm[{src_xmm}],16); "
                     f"for (int _k=0;_k<4;_k++) _m |= ((_q[_k] >> 31) << _k); {write_op(ops[0], '_m')} }}")
        elif m in ("addps", "subps", "mulps", "divps", "minps", "maxps") and len(ops) == 2 \
                and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_f(ops[1], "_b")
            if m == "minps":
                body = "_a[_k] = (_a[_k] < _b[_k]) ? _a[_k] : _b[_k];"
            elif m == "maxps":
                body = "_a[_k] = (_a[_k] > _b[_k]) ? _a[_k] : _b[_k];"
            else:
                body = "_a[_k] = _a[_k] %s _b[_k];" % {"addps": "+", "subps": "-", "mulps": "*", "divps": "/"}[m]
            s.append(f"{{ float _a[4], _b[4]; memcpy(_a, cpu->xmm[{d}], 16); {load} "
                     f"for (int _k = 0; _k < 4; _k++) {{ {body} }} memcpy(cpu->xmm[{d}], _a, 16); }}")
        elif m in ("paddd", "psubd", "pand", "por") and len(ops) == 2 \
                and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_b")
            op = {"paddd": "+", "psubd": "-"}.get(m)
            body = ("_a[_k] = _a[_k] %s _b[_k];" % op) if op else (
                "_a[_k] = _a[_k] & _b[_k];" if m == "pand" else "_a[_k] = _a[_k] | _b[_k];")
            s.append(f"{{ uint32_t _a[4], _b[4]; memcpy(_a, cpu->xmm[{d}], 16); {load} "
                     f"for (int _k = 0; _k < 4; _k++) {{ {body} }} memcpy(cpu->xmm[{d}], _a, 16); }}")
        elif m in ("pslld", "psrld", "psrad") and len(ops) == 2 \
                and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            if ops[1].type == X86_OP_IMM:
                cnt = ops[1].imm & 0xFF
                shift = "_a[_k] << %du" % cnt if m == "pslld" else (
                    "_a[_k] >> %du" % cnt if m == "psrld" else "((uint32_t)((int32_t)_a[_k] >> %d))" % cnt)
                s.append(f"{{ uint32_t _a[4]; memcpy(_a, cpu->xmm[{d}], 16); "
                         f"for (int _k = 0; _k < 4; _k++) {{ _a[_k] = {shift}; }} memcpy(cpu->xmm[{d}], _a, 16); }}")
            else:
                s.append(f"x86_unimplemented(cpu, 0x{ins.address:08x}u); return;")
        elif m in ("pslld", "psrld", "psrad") and len(ops) == 2 \
                and ops[0].type == X86_OP_REG and ops[0].reg in MM_REG:
            d = MM_REG[ops[0].reg]
            cnt_expr = f"{ops[1].imm & 0xFF}u" if ops[1].type == X86_OP_IMM else (
                f"cpu->mm[{MM_REG[ops[1].reg]}]" if (ops[1].type == X86_OP_REG and ops[1].reg in MM_REG) else f"MEM64({mem_ea(ops[1])})")
            if m == "pslld":
                op_expr = "(_c >= 32u) ? 0u : (_a[_k] << _c)"
            elif m == "psrld":
                op_expr = "(_c >= 32u) ? 0u : (_a[_k] >> _c)"
            else:
                op_expr = "(uint32_t)((int32_t)_a[_k] >> ((_c >= 31u) ? 31u : _c))"
            s.append(f"{{ uint32_t _a[2]; uint64_t _c = (uint64_t)({cnt_expr}); memcpy(_a, &cpu->mm[{d}], 8); "
                     f"for (int _k = 0; _k < 2; _k++) {{ _a[_k] = {op_expr}; }} memcpy(&cpu->mm[{d}], _a, 8); }}")
        elif m in ("psllq", "psrlq") and len(ops) == 2 \
                and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG and ops[1].type == X86_OP_IMM:
            d = XMM_REG[ops[0].reg]
            cnt = ops[1].imm & 0xFF
            if cnt >= 64:
                s.append(f"cpu->xmm[{d}][0] = 0u; cpu->xmm[{d}][1] = 0u;")
            elif m == "psllq":
                s.append(f"cpu->xmm[{d}][0] <<= {cnt}u; cpu->xmm[{d}][1] <<= {cnt}u;")
            else:
                s.append(f"cpu->xmm[{d}][0] >>= {cnt}u; cpu->xmm[{d}][1] >>= {cnt}u;")
        elif m in ("cvtdq2ps", "cvtps2dq", "cvttps2dq") and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            if m == "cvtdq2ps":
                load = _src128_i(ops[1], "_b")
                s.append(f"{{ uint32_t _b[4]; float _a[4]; {load} "
                         f"for (int _k = 0; _k < 4; _k++) _a[_k] = (float)(int32_t)_b[_k]; memcpy(cpu->xmm[{d}], _a, 16); }}")
            else:
                load = _src128_f(ops[1], "_b")
                cast = "(int32_t)nearbyintf(_b[_k])" if m == "cvtps2dq" else "(int32_t)_b[_k]"
                s.append(f"{{ float _b[4]; uint32_t _a[4]; {load} "
                         f"for (int _k = 0; _k < 4; _k++) _a[_k] = (uint32_t)({cast}); memcpy(cpu->xmm[{d}], _a, 16); }}")
        elif m in ("unpcklps", "unpckhps") and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            load = _src128_f(ops[1], "_b")
            if m == "unpcklps":
                body = "_r[0]=_a[0]; _r[1]=_b[0]; _r[2]=_a[1]; _r[3]=_b[1];"
            else:
                body = "_r[0]=_a[2]; _r[1]=_b[2]; _r[2]=_a[3]; _r[3]=_b[3];"
            s.append(f"{{ float _a[4], _b[4], _r[4]; memcpy(_a, cpu->xmm[{d}], 16); {load} "
                     f"{body} memcpy(cpu->xmm[{d}], _r, 16); }}")
        elif m in ("movhlps", "movlhps") and len(ops) == 2:
            d = XMM_REG[ops[0].reg]
            src = XMM_REG[ops[1].reg] if ops[1].type == X86_OP_REG and ops[1].reg in XMM_REG else None
            if src is None:
                s.append(f"x86_unimplemented(cpu, 0x{ins.address:08x}u); return;")
            elif m == "movhlps":
                s.append(f"cpu->xmm[{d}][0] = cpu->xmm[{src}][1];")
            else:
                s.append(f"cpu->xmm[{d}][1] = cpu->xmm[{src}][0];")
        elif m == "pcmpeqd" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_b")
            s.append(f"{{ uint32_t _a[4], _b[4]; memcpy(_a, cpu->xmm[{d}], 16); {load} "
                     f"for (int _k = 0; _k < 4; _k++) _a[_k] = (_a[_k] == _b[_k]) ? 0xFFFFFFFFu : 0u; "
                     f"memcpy(cpu->xmm[{d}], _a, 16); }}")
        elif m == "pcmpgtd" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_b")
            s.append(f"{{ uint32_t _a[4], _b[4]; memcpy(_a, cpu->xmm[{d}], 16); {load} "
                     f"for (int _k = 0; _k < 4; _k++) _a[_k] = ((int32_t)_a[_k] > (int32_t)_b[_k]) ? 0xFFFFFFFFu : 0u; "
                     f"memcpy(cpu->xmm[{d}], _a, 16); }}")
        elif m == "pcmpgtb" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_bu")
            s.append(f"{{ int8_t _a[16], _b[16]; uint32_t _bu[4]; {load} "
                     f"memcpy(_a, cpu->xmm[{d}], 16); memcpy(_b, _bu, 16); "
                     f"for (int _k = 0; _k < 16; _k++) _a[_k] = (_a[_k] > _b[_k]) ? (int8_t)-1 : (int8_t)0; "
                     f"memcpy(cpu->xmm[{d}], _a, 16); }}")
        elif m == "pcmpeqw" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_bu")
            s.append(f"{{ uint16_t _a[8], _b[8]; uint32_t _bu[4]; {load} "
                     f"memcpy(_a, cpu->xmm[{d}], 16); memcpy(_b, _bu, 16); "
                     f"for (int _k = 0; _k < 8; _k++) _a[_k] = (_a[_k] == _b[_k]) ? 0xFFFFu : 0u; "
                     f"memcpy(cpu->xmm[{d}], _a, 16); }}")
        elif m == "pcmpeqb" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_bu")
            s.append(f"{{ uint8_t _a[16], _b[16]; uint32_t _bu[4]; {load} "
                     f"memcpy(_a, cpu->xmm[{d}], 16); memcpy(_b, _bu, 16); "
                     f"for (int _k = 0; _k < 16; _k++) _a[_k] = (_a[_k] == _b[_k]) ? 0xFFu : 0u; "
                     f"memcpy(cpu->xmm[{d}], _a, 16); }}")
        elif m == "punpckhqdq" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_q(ops[1], "_b")
            s.append(f"{{ uint64_t _b[2]; {load} uint64_t _a1 = cpu->xmm[{d}][1]; "
                     f"cpu->xmm[{d}][0] = _a1; cpu->xmm[{d}][1] = _b[1]; }}")
        elif m == "punpcklqdq" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_q(ops[1], "_b")
            s.append(f"{{ uint64_t _b[2]; {load} cpu->xmm[{d}][1] = _b[0]; }}")
        elif m == "punpckhdq" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_b")
            s.append(f"{{ uint32_t _a[4], _b[4], _r[4]; memcpy(_a, cpu->xmm[{d}], 16); {load} "
                     f"_r[0] = _a[2]; _r[1] = _b[2]; _r[2] = _a[3]; _r[3] = _b[3]; "
                     f"memcpy(cpu->xmm[{d}], _r, 16); }}")
        elif m == "punpckhbw" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_bu")
            s.append(f"{{ uint8_t _a[16], _b[16], _r[16]; uint32_t _bu[4]; {load} "
                     f"memcpy(_a, cpu->xmm[{d}], 16); memcpy(_b, _bu, 16); "
                     f"for (int _i = 0; _i < 8; _i++) {{ _r[2*_i] = _a[8+_i]; _r[2*_i+1] = _b[8+_i]; }} "
                     f"memcpy(cpu->xmm[{d}], _r, 16); }}")
        elif m == "psrldq" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG and ops[1].type == X86_OP_IMM:
            d = XMM_REG[ops[0].reg]
            cnt = ops[1].imm & 0xFF
            if cnt == 0:
                pass
            elif cnt >= 16:
                s.append(f"cpu->xmm[{d}][0] = 0u; cpu->xmm[{d}][1] = 0u;")
            else:
                s.append(f"{{ uint8_t _s[16], _r[16] = {{0}}; memcpy(_s, cpu->xmm[{d}], 16); "
                         f"memcpy(_r, _s + {cnt}, {16 - cnt}); memcpy(cpu->xmm[{d}], _r, 16); }}")
        elif m == "pslldq" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG and ops[1].type == X86_OP_IMM:
            d = XMM_REG[ops[0].reg]
            cnt = ops[1].imm & 0xFF
            if cnt == 0:
                pass
            elif cnt >= 16:
                s.append(f"cpu->xmm[{d}][0] = 0u; cpu->xmm[{d}][1] = 0u;")
            else:
                s.append(f"{{ uint8_t _s[16], _r[16] = {{0}}; memcpy(_s, cpu->xmm[{d}], 16); "
                         f"memcpy(_r + {cnt}, _s, {16 - cnt}); memcpy(cpu->xmm[{d}], _r, 16); }}")
        elif m in ("paddw", "psubw") and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_bu")
            op = "+" if m == "paddw" else "-"
            s.append(f"{{ uint16_t _a[8], _b[8]; uint32_t _bu[4]; {load} "
                     f"memcpy(_a, cpu->xmm[{d}], 16); memcpy(_b, _bu, 16); "
                     f"for (int _k = 0; _k < 8; _k++) _a[_k] = (uint16_t)(_a[_k] {op} _b[_k]); "
                     f"memcpy(cpu->xmm[{d}], _a, 16); }}")
        elif m == "packusdw" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_bu")
            s.append(f"{{ int32_t _a[4], _b[4]; uint32_t _bu[4]; uint16_t _r[8]; {load} "
                     f"memcpy(_a, cpu->xmm[{d}], 16); memcpy(_b, _bu, 16); "
                     f"for (int _k = 0; _k < 4; _k++) {{ int32_t _v = _a[_k]; _r[_k] = (uint16_t)(_v < 0 ? 0 : (_v > 65535 ? 65535 : _v)); }}"
                     f"for (int _k = 0; _k < 4; _k++) {{ int32_t _v = _b[_k]; _r[4+_k] = (uint16_t)(_v < 0 ? 0 : (_v > 65535 ? 65535 : _v)); }}"
                     f"memcpy(cpu->xmm[{d}], _r, 16); }}")
        elif m == "packssdw" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_bu")
            s.append(f"{{ int32_t _a[4], _b[4]; uint32_t _bu[4]; int16_t _r[8]; {load} "
                     f"memcpy(_a, cpu->xmm[{d}], 16); memcpy(_b, _bu, 16); "
                     f"for (int _k = 0; _k < 4; _k++) {{ int32_t _v = _a[_k]; _r[_k] = (int16_t)(_v < -32768 ? -32768 : (_v > 32767 ? 32767 : _v)); }}"
                     f"for (int _k = 0; _k < 4; _k++) {{ int32_t _v = _b[_k]; _r[4+_k] = (int16_t)(_v < -32768 ? -32768 : (_v > 32767 ? 32767 : _v)); }}"
                     f"memcpy(cpu->xmm[{d}], _r, 16); }}")
        elif m == "packuswb" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_bu")
            s.append(f"{{ int16_t _a[8], _b[8]; uint32_t _bu[4]; uint8_t _r[16]; {load} "
                     f"memcpy(_a, cpu->xmm[{d}], 16); memcpy(_b, _bu, 16); "
                     f"for (int _k = 0; _k < 8; _k++) {{ int32_t _v = _a[_k]; _r[_k] = (uint8_t)(_v < 0 ? 0 : (_v > 255 ? 255 : _v)); }}"
                     f"for (int _k = 0; _k < 8; _k++) {{ int32_t _v = _b[_k]; _r[8+_k] = (uint8_t)(_v < 0 ? 0 : (_v > 255 ? 255 : _v)); }}"
                     f"memcpy(cpu->xmm[{d}], _r, 16); }}")
        elif m == "packsswb" and len(ops) == 2 and ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
            d = XMM_REG[ops[0].reg]
            load = _src128_i(ops[1], "_bu")
            s.append(f"{{ int16_t _a[8], _b[8]; uint32_t _bu[4]; int8_t _r[16]; {load} "
                     f"memcpy(_a, cpu->xmm[{d}], 16); memcpy(_b, _bu, 16); "
                     f"for (int _k = 0; _k < 8; _k++) {{ int32_t _v = _a[_k]; _r[_k] = (int8_t)(_v < -128 ? -128 : (_v > 127 ? 127 : _v)); }}"
                     f"for (int _k = 0; _k < 8; _k++) {{ int32_t _v = _b[_k]; _r[8+_k] = (int8_t)(_v < -128 ? -128 : (_v > 127 ? 127 : _v)); }}"
                     f"memcpy(cpu->xmm[{d}], _r, 16); }}")
        elif m == "movd" and len(ops) == 2:
            if ops[0].type == X86_OP_REG and ops[0].reg in XMM_REG:
                d = XMM_REG[ops[0].reg]
                s.append(f"cpu->xmm[{d}][0] = (uint64_t)(uint32_t)({read_op(ops[1], 4)}); cpu->xmm[{d}][1] = 0u;")
            elif ops[0].type == X86_OP_REG and ops[0].reg in MM_REG:
                d = MM_REG[ops[0].reg]
                s.append(f"cpu->mm[{d}] = (uint64_t)(uint32_t)({read_op(ops[1], 4)});")
            elif ops[1].type == X86_OP_REG and ops[1].reg in MM_REG:
                s.append(write_op(ops[0], f"(uint32_t)cpu->mm[{MM_REG[ops[1].reg]}]"))
            else:
                s.append(write_op(ops[0], f"(uint32_t)cpu->xmm[{XMM_REG[ops[1].reg]}][0]"))
        # ---- x87 integer load/store (reachable: fild/fisttp) ----
        elif m in ("fldz", "fld1"):
            val = "0.0" if m == "fldz" else "1.0"
            s.append(f"cpu->st[(cpu->st_top = (cpu->st_top - 1) & 7)] = {val};")
        elif m == "fchs":
            s.append("cpu->st[cpu->st_top & 7] = -cpu->st[cpu->st_top & 7];")
        elif m == "fabs":
            s.append("cpu->st[cpu->st_top & 7] = fabs(cpu->st[cpu->st_top & 7]);")
        elif m in ("fldcw", "fstcw", "fnstcw") and len(ops) == 1 and ops[0].type == X86_OP_MEM:
            ea = mem_ea(ops[0])
            if m == "fldcw":
                s.append(f"cpu->fpucw = (uint32_t)MEM16({ea});")
            else:
                s.append(f"MEM16({ea}) = (uint16_t)bs_x87_cw(cpu->fpucw);")
        elif m in ("fstsw", "fnstsw") and len(ops) == 1 and ops[0].type == X86_OP_REG and ops[0].reg == X86_REG_AX:
            s.append("cpu->eax = (cpu->eax & 0xFFFF0000u) | (uint32_t)(bs_x87_cw(cpu->fpucw) & 0xFFFFu);")
        elif m in ("fistp", "fist") and len(ops) == 1 and ops[0].type == X86_OP_MEM:
            ea = mem_ea(ops[0])
            store = (f"MEM64({ea}) = (uint64_t)bs_x87_round(cpu->st[cpu->st_top], cpu->fpucw);"
                     if ops[0].size == 8 else
                     f"MEM32({ea}) = (uint32_t)(int32_t)bs_x87_round(cpu->st[cpu->st_top], cpu->fpucw);"
                     if ops[0].size == 4 else
                     f"MEM16({ea}) = (uint16_t)(int16_t)bs_x87_round(cpu->st[cpu->st_top], cpu->fpucw);")
            pop = " cpu->st_top = (cpu->st_top + 1) & 7;" if m == "fistp" else ""
            s.append(f"{{ {store}{pop} }}")
        elif m == "fild" and len(ops) == 1 and ops[0].type == X86_OP_MEM:
            ea = mem_ea(ops[0])
            if ops[0].size == 8:
                src = f"(int64_t)MEM64({ea})"
            elif ops[0].size == 4:
                src = f"(int32_t)MEM32({ea})"
            else:
                src = f"(int32_t)(int16_t)MEM16({ea})"
            s.append(f"cpu->st[(cpu->st_top = (cpu->st_top - 1) & 7)] = (double)({src});")
        elif m == "fisttp" and len(ops) == 1 and ops[0].type == X86_OP_MEM:
            ea = mem_ea(ops[0])
            if ops[0].size == 8:
                store = f"MEM64({ea}) = (uint64_t)(int64_t)cpu->st[cpu->st_top];"
            elif ops[0].size == 4:
                store = f"MEM32({ea}) = (uint32_t)(int32_t)cpu->st[cpu->st_top];"
            else:
                store = f"MEM16({ea}) = (uint16_t)(int16_t)cpu->st[cpu->st_top];"
            s.append(f"{{ {store} cpu->st_top = (cpu->st_top + 1) & 7; }}")
        elif m in ("fadd", "fsub", "fmul", "fdiv") and len(ops) == 1 and ops[0].type == X86_OP_MEM and ops[0].size in (4, 8):
            ea = mem_ea(ops[0])
            op_ch = {"fadd": "+", "fsub": "-", "fmul": "*", "fdiv": "/"}[m]
            if ops[0].size == 4:
                s.append(f"{{ uint32_t _b = MEM32({ea}); float _f; memcpy(&_f, &_b, 4); cpu->st[cpu->st_top] {op_ch}= (double)_f; }}")
            else:
                s.append(f"{{ uint64_t _b = MEM64({ea}); double _d; memcpy(&_d, &_b, 8); cpu->st[cpu->st_top] {op_ch}= _d; }}")
        # ---- Misc integer / special (reachable: bswap/rol/shld/cpuid/mfence/lock xadd/prefetch) ----
        elif m == "bswap" and len(ops) == 1:
            s.append(write_op(ops[0], f"__builtin_bswap32({read_op(ops[0])})"))
        elif m == "rol" and len(ops) == 2:
            a, cnt = read_op(ops[0]), read_op(ops[1])
            s.append(f"{{ uint32_t _v=(uint32_t)({a}); uint32_t _c=((uint32_t)({cnt})) & 31u; "
                     f"uint32_t _r = _c ? (uint32_t)((_v << _c) | (_v >> (32u - _c))) : _v; "
                     f"{write_op(ops[0], '_r')} cpu->cf = _r & 1u; }}")
        elif m == "shld" and len(ops) == 3:
            a, b2, cnt = read_op(ops[0]), read_op(ops[1]), read_op(ops[2])
            s.append(f"{{ uint32_t _d=(uint32_t)({a}), _s=(uint32_t)({b2}); uint32_t _c=((uint32_t)({cnt})) & 31u; "
                     f"uint32_t _r = _c ? (uint32_t)((_d << _c) | (_s >> (32u - _c))) : _d; {write_op(ops[0], '_r')} }}")
        elif m == "shrd" and len(ops) == 3:
            a, b2, cnt = read_op(ops[0]), read_op(ops[1]), read_op(ops[2])
            s.append(f"{{ uint32_t _d=(uint32_t)({a}), _s=(uint32_t)({b2}); uint32_t _c=((uint32_t)({cnt})) & 31u; "
                     f"if (_c) {{ cpu->cf = (_d >> (_c - 1u)) & 1u; uint32_t _r = (uint32_t)((_d >> _c) | (_s << (32u - _c))); "
                     f"{write_op(ops[0], '_r')} cpu->zf = (_r == 0u); cpu->sf = ((_r & 0x80000000u) != 0u); "
                     f"cpu->pf = (uint32_t)(__builtin_parity(_r & 0xffu) == 0); }} }}")
        elif m == "cpuid":
            s.append("bs_cpuid(cpu);")
        elif m == "mfence" or m == "sfence" or m == "lfence":
            s.append("__atomic_thread_fence(__ATOMIC_SEQ_CST);")
        elif m.startswith("prefetch"):
            pass
        elif m == "lock cmpxchg8b" and len(ops) == 1 and ops[0].type == X86_OP_MEM:
            s.append(f"bs_atomic_cmpxchg8b(cpu, {mem_ea(ops[0])});")
        elif m in ("cmpxchg", "lock cmpxchg") and len(ops) == 2 and ops[0].type == X86_OP_MEM:
            s.append(f"bs_atomic_cmpxchg(cpu, {mem_ea(ops[0])}, cpu->eax, (uint32_t)({read_op(ops[1], 4)}));")
        elif m in ("xchg", "lock xchg") and len(ops) == 2:
            if ops[0].type == X86_OP_MEM:
                s.append(f"{{ uint32_t _old = bs_atomic_xchg({mem_ea(ops[0])}, (uint32_t)({read_op(ops[1], 4)})); {write_op(ops[1], '_old')} }}")
            elif ops[1].type == X86_OP_MEM:
                s.append(f"{{ uint32_t _old = bs_atomic_xchg({mem_ea(ops[1])}, (uint32_t)({read_op(ops[0], 4)})); {write_op(ops[0], '_old')} }}")
            else:
                s.append(f"{{ uint32_t _t = (uint32_t)({read_op(ops[0], 4)}); {write_op(ops[0], read_op(ops[1], 4))} {write_op(ops[1], '_t')} }}")
        elif m == "lock xadd" and len(ops) == 2 and ops[0].type == X86_OP_MEM:
            ea = mem_ea(ops[0])
            src = read_op(ops[1], 4)
            s.append(f"{{ uint32_t _old = bs_atomic_xadd({ea}, (uint32_t)({src})); {write_op(ops[1], '_old')} }}")
        else:
            # No silent drops any more: an unhandled instruction is a hard runtime trap that names
            # the guest pc, instead of a comment that silently changes semantics (Step 4).
            s.append(f"x86_unimplemented(cpu, 0x{ins.address:08x}u); return;")

        for line in s:
            out.append("    " + line)

    # A well-formed body must reach a terminator (ret, or an unconditional jmp we lower to a
    # dispatch).  Bodies without one were truncated by a bad size hint - report them so a batch
    # lift can be audited (grep TRUNCATED).
    if not any(i.mnemonic == "ret" or i.mnemonic == "jmp" for i in insns):
        print(f"[lift] TRUNCATED 0x{fn_addr:08x}: no terminator in {len(insns)} instructions (size {size})",
              file=sys.stderr)

    out.append("}\n")
    return "\n".join(out), callees, findings


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("addrs", nargs="*")
    ap.add_argument("--bin", type=pathlib.Path, default=DEFAULT_BIN)
    ap.add_argument("--bfs", help="BFS lift from hex address")
    ap.add_argument("--missing-log", type=pathlib.Path)
    ap.add_argument("--max-funcs", type=int, default=32)
    ap.add_argument("--shard-dir", type=pathlib.Path, required=True)
    ap.add_argument("--shard-size", type=int, default=64)
    ap.add_argument("--shard-index-base", type=int, default=0,
                    help="first shard number to emit (for batched full re-lifts)")
    ap.add_argument("--no-registry", action="store_true",
                    help="do not emit x86_shards_reg.c (batched runs keep the existing aggregate)")
    ap.add_argument("--size-hint-file", type=pathlib.Path,
                    help="sorted hex function-start list; used as function-size hints with --no-ghidra")
    ap.add_argument("--size-map-file", type=pathlib.Path,
                    help="TSV of addr<TAB>size (authoritative body sizes, e.g. dumped from Ghidra)")
    ap.add_argument("--insn-seed-file", type=pathlib.Path,
                    help="extra instruction addresses to seed decoding with (runtime dispatch targets)")
    ap.add_argument("--no-ghidra", action="store_true", help="Skip Ghidra HTTP size queries")
    ap.add_argument("--merge-policy", choices=("auto", "off"), default="auto",
                    help="auto: lift live-frame out-of-body jump targets into the same function")
    ap.add_argument("--strict", action="store_true",
                    help="exit non-zero if any verifier finding is produced for the batch")
    ap.add_argument("--audit-json", type=pathlib.Path,
                    help="write per-batch finding counts as JSON (for build/lift_audit.py)")
    args = ap.parse_args()
    _insn_seeds: set[int] = set()
    if args.insn_seed_file and args.insn_seed_file.exists():
        for _line in args.insn_seed_file.read_text().splitlines():
            _line = _line.split('#')[0].strip()
            if _line:
                _insn_seeds.add(int(_line, 16) & 0xFFFFFFFF)
        print(f'[lift] loaded {len(_insn_seeds)} decode seed(s) from {args.insn_seed_file}', file=sys.stderr)
    global _use_ghidra, _size_hints, _size_map
    _use_ghidra = not args.no_ghidra
    if args.size_hint_file:
        _size_hints = sorted(int(x, 16) for x in args.size_hint_file.read_text().split())
    if args.size_map_file:
        for line in args.size_map_file.read_text().splitlines():
            parts = line.split()
            if len(parts) == 2:
                _size_map[int(parts[0], 16)] = int(parts[1])

    bin_obj = MachOBinary(args.bin)
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True

    imp_stubs = set()
    if IMPORT_STUBS_TXT.exists():
        for line in IMPORT_STUBS_TXT.read_text().splitlines():
            p = line.split()
            if p: imp_stubs.add(int(p[0], 16))

    stub_to_real = {}
    real_to_stubs = collections.defaultdict(list)
    if INTERNAL_STUBS_TXT.exists():
        for line in INTERNAL_STUBS_TXT.read_text().splitlines():
            p = line.split()
            if len(p) == 2:
                s, r = int(p[0], 16), int(p[1], 16)
                stub_to_real[s] = r
                real_to_stubs[r].append(s)

    seeds = [int(a, 16) for a in args.addrs]
    if args.missing_log:
        raw = re.findall(r"\[x86\] MISSING target (0x[0-9a-fA-F]+)", args.missing_log.read_text())
        seeds.extend(int(a, 16) for a in dict.fromkeys(raw))
    if args.bfs:
        seeds.insert(0, int(args.bfs, 16))

    visited: set[int] = set()
    q = collections.deque(seeds)
    funcs: list[tuple[int, str]] = []
    findings: list[tuple[int, str, int, str]] = []  # (fn, kind, pc, detail)

    while q and len(funcs) < args.max_funcs:
        addr = q.popleft()
        addr = stub_to_real.get(addr, addr)
        if addr in visited or addr < TEXT_LO or addr in imp_stubs or (STUB_LO <= addr <= STUB_HI) or not bin_obj.has_vma(addr):
            continue
        visited.add(addr)
        sz = fetch_fn_size(addr)
        code, callees, fn_findings = lift_function(md, bin_obj, addr, sz, args.merge_policy,
                                                    seed_addrs=_insn_seeds)
        findings.extend((addr,) + f for f in fn_findings)
        funcs.append((addr, code))
        if args.bfs:
            for c in sorted(callees):
                c_real = stub_to_real.get(c, c)
                if c_real not in visited and c_real not in imp_stubs and not (STUB_LO <= c_real <= STUB_HI):
                    q.append(c_real)

    args.shard_dir.mkdir(parents=True, exist_ok=True)
    hdr = '/* Auto-lifted x86 -> C (X86Cpu ESP stack) via Capstone */\n#include "recomp_runtime.h"\n#include <string.h>\n#include <math.h>\n\n'
    n_shards = (len(funcs) + args.shard_size - 1) // args.shard_size
    for idx in range(0, len(funcs), args.shard_size):
        s_idx = args.shard_index_base + idx // args.shard_size
        chunk = funcs[idx:idx + args.shard_size]
        lines = [hdr] + [c for _, c in chunk]
        lines.append(f"void bs_register_x86_shard_{s_idx:03d}(void) {{\n")
        for addr, _ in chunk:
            lines.append(f"    x86_register(0x{addr:08x}u, x86_sub_{addr:08x});\n")
            for svma in real_to_stubs.get(addr, ()):
                lines.append(f"    x86_register(0x{svma:08x}u, x86_sub_{addr:08x});\n")
        lines.append("}\n")
        (args.shard_dir / f"x86_shard_{s_idx:03d}.c").write_text("".join(lines))

    counts = collections.Counter(kind for _, kind, _, _ in findings)
    if findings:
        print("[lift] FINDINGS " + " ".join(f"{k}={n}" for k, n in sorted(counts.items())), file=sys.stderr)
    if args.audit_json:
        args.audit_json.parent.mkdir(parents=True, exist_ok=True)
        args.audit_json.write_text(json.dumps({
            "functions": len(funcs),
            "findings": dict(counts),
            "details": [{"fn": f"0x{fn:08x}", "kind": kind, "pc": f"0x{pc:08x}", "detail": d}
                        for fn, kind, pc, d in findings],
        }))

    if args.no_registry:
        print(f"Lifted {len(funcs)} x86 functions into {args.shard_dir} ({n_shards} shards, base {args.shard_index_base})")
        if args.strict and findings:
            raise SystemExit(1)
        return

    reg = ['/* Auto-generated x86 shard registry */\n']
    for s_idx in range(n_shards):
        reg.append(f"void bs_register_x86_shard_{s_idx:03d}(void);\n")
    reg.append("void bs_recomp_register_x86_shards(void) {\n")
    for s_idx in range(n_shards):
        reg.append(f"    bs_register_x86_shard_{s_idx:03d}();\n")
    reg.append("}\n")
    (args.shard_dir / "x86_shards_reg.c").write_text("".join(reg))
    print(f"Lifted {len(funcs)} x86 functions into {args.shard_dir} ({n_shards} shards)")
    if args.strict and findings:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
