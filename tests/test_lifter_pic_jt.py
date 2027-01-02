#!/usr/bin/env python3
"""Regression test for the PIC switch-table fix in recomp/lift_x86.py.

i386 PIC code reaches switch bodies through a table addressed relative to a PIC base
('call $+5; pop ebx' then 'mov eax,[ebx+eax*4+disp]; add eax,ebx; jmp eax').  The old lifter
treated mem.disp as a table VMA, never resolved these, and emitted x86_call() on a mid-function
address; linear Capstone disassembly also stopped at the table data.  This test pins both fixes.
"""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "recomp"))

import lift_x86 as L  # noqa: E402
from capstone import Cs, CS_ARCH_X86, CS_MODE_32  # noqa: E402

# Function containing the table at 0x00144ea0 (PIC base 0x00144d8e + disp 0x112).
FN_ADDR = 0x00144D80
FN_SIZE = 0x400


def main() -> int:
    if not L.DEFAULT_BIN.exists():
        print("SKIP: BioShock3 binary not installed")
        return 0
    bin_obj = L.MachOBinary(L.DEFAULT_BIN)
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True

    insns = L._cfg_disasm(md, bin_obj, [(FN_ADDR, FN_ADDR + FN_SIZE)])
    assert insns, "recursive disassembly decoded nothing"

    bases = L._pic_bases(insns)
    assert bases, "PIC base idiom (call to next instruction then pop) not detected"

    jt, tables = L._resolve_pic_jumptables(bin_obj, insns, FN_ADDR, FN_ADDR + FN_SIZE, bases)
    targets = [t for v in jt.values() for t in v]
    assert len(targets) >= 3, f"PIC switch table not resolved: {jt}"
    assert tables, "resolved table range not reported"

    code, _, _findings = L.lift_function(md, bin_obj, FN_ADDR, FN_SIZE)
    assert "switch (_jt)" in code, "lifted code does not dispatch the table through a switch"
    for t in targets:
        assert f"L_{t:08x}:" in code, f"case body L_{t:08x} missing from lifted code"
    print(f"PASS: PIC table at 0x{tables[0][0]:08x} resolved to {len(targets)} case labels")
    return 0


if __name__ == "__main__":
    sys.exit(main())
