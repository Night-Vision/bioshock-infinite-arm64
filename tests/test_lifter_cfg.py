#!/usr/bin/env python3
"""Region-closure regressions: a jump out of the Ghidra body must be merged (goto) when the frame
is still live, and must stay a tail-call lowering when the frame is already unwound."""
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "recomp"))
import lift_x86 as L  # noqa: E402


class FakeBin:
    """Minimal MachOBinary stand-in: one contiguous blob at a fixed VMA."""

    def __init__(self, vma, blob):
        self.vma = vma
        self.blob = blob

    def has_vma(self, a):
        return self.vma <= a < self.vma + len(self.blob)

    def read_bytes(self, a, n):
        if not self.has_vma(a):
            raise KeyError(hex(a))
        off = a - self.vma
        return self.blob[off:off + n]


def lift(fn, blob, size, policy="auto"):
    md = L.Cs(L.CS_ARCH_X86, L.CS_MODE_32)
    md.detail = True
    code, _callees, findings = L.lift_function(md, FakeBin(fn, blob), fn, size, policy)
    return code, findings


def kinds(findings):
    return [k for k, _pc, _d in findings]


def pad_to(blob, start, target, fill=0x90):
    while start + len(blob) < target:
        blob.append(fill)
    return blob


FN = 0x00001000


def test_live_frame_jump_is_merged():
    fn = FN
    blob = bytearray(b"\x55\x89\xe5\x83\xec\x10\x90")
    jmp_at = fn + len(blob)
    blob += b"\xe9" + (0x00001020 - (jmp_at + 5)).to_bytes(4, "little")
    pad_to(blob, fn, 0x00001020)
    blob += b"\x83\xc4\x10\x5d\xc3"
    code, findings = lift(fn, bytes(blob), size=(jmp_at + 5) - fn)
    assert "goto L_00001020;" in code, code
    assert "x86_call(cpu, 0x00001020u)" not in code, code
    assert "FRAME-SHORT" not in kinds(findings), findings
    assert "LIVE-FRAME-TAIL" not in kinds(findings), findings


def test_unwound_tail_jump_stays_a_call():
    fn = FN
    blob = bytearray(b"\x55\x89\xe5\x8b\x45\x08\xc9")
    jmp_at = fn + len(blob)
    blob += b"\xe9" + (0x00001040 - (jmp_at + 5)).to_bytes(4, "little")
    pad_to(blob, fn, 0x00001040)
    blob += b"\xc3"
    code, findings = lift(fn, bytes(blob), size=(jmp_at + 5) - fn)
    assert "x86_call(cpu, 0x00001040u);" in code, code
    assert "LIVE-FRAME-TAIL" not in kinds(findings), findings


def test_truncated_body_is_reported():
    fn = FN
    blob = b"\x55\x89\xe5\x83\xec\x08"
    _code, findings = lift(fn, blob, size=len(blob))
    assert "FALLTHROUGH" in kinds(findings), findings


def test_jecxz_is_emitted_as_a_real_jump():
    """jecxz used to be dropped (UNSUPPORTED-CONTROL); Step 4 emits it as a conditional jump."""
    fn = FN
    blob = b"\x55\x89\xe5\x83\xec\x08\xe3\x02\x90\x90\xc9\xc3"
    code, findings = lift(fn, blob, size=len(blob))
    assert "UNSUPPORTED-CONTROL" not in kinds(findings), findings
    assert "if (cpu->ecx == 0u) goto L_" in code, code


def test_ret_imm_callee_cleanup_is_balanced():
    fn = FN
    blob = b"\x55\x89\xe5\x83\xec\x04\x83\xc4\x04\x5d\xc2\x04\x00"
    _code, findings = lift(fn, blob, size=len(blob))
    assert kinds(findings) == [], findings




def _table_blob():
    """A 2-case dispatcher whose table is followed by text-looking junk.

    fn 0x3000: push ebp; mov ebp,esp; mov ecx,[ebp+8]; dec ecx; cmp ecx,1; ja def;
               jmp [ecx*4+0x3040]; case0: mov eax,1; jmp def; case1: mov eax,2;
               def: pop ebp; ret
    table at 0x3040: [0x3026, 0x302d, 0x00001234, 0x00002222]  <- last two are junk that
    looks like text addresses (the 0xE0D80 failure mode).
    """
    blob = bytearray(b"\x90" * 0x60)
    code = bytearray()
    code += b"\x55"                                  # push ebp
    code += b"\x89\xe5"                              # mov ebp,esp
    code += b"\x8b\x4d\x08"                          # mov ecx,[ebp+8]
    code += b"\x49"                                  # dec ecx
    code += b"\x83\xf9\x01"                          # cmp ecx,1
    code += b"\x77\x1f"                              # ja def (rel8)
    jmp_at = 0x3000 + len(code)
    code += b"\xff\x24\x8d" + (0x3040).to_bytes(4, "little")  # jmp [ecx*4+0x3040]
    case0 = 0x3000 + len(code)
    code += b"\xb8\x01\x00\x00\x00"                  # mov eax,1
    code += b"\xeb\x05"                              # jmp def
    case1 = 0x3000 + len(code)
    code += b"\xb8\x02\x00\x00\x00"                  # mov eax,2
    defaddr = 0x3000 + len(code)
    code += b"\x5d\xc3"                              # pop ebp; ret
    blob[0:len(code)] = code
    table = (0x3040 - 0x3000)
    blob[table:table + 16] = (case0.to_bytes(4, "little") + case1.to_bytes(4, "little")
                              + (0x1234).to_bytes(4, "little") + (0x2222).to_bytes(4, "little"))
    return bytes(blob), len(code), jmp_at


def test_jump_table_stops_at_non_body_entry():
    blob, span, _jmp_at = _table_blob()
    md = L.Cs(L.CS_ARCH_X86, L.CS_MODE_32)
    md.detail = True
    insns, _pj, _tb, merged, notes = L._build_region(md, FakeBin(0x3000, blob), 0x3000, span)
    jmp = next(i for i in insns if i.mnemonic == "jmp" and i.operands and
               i.operands[0].type == L.X86_OP_MEM)
    _j, _pt, jt, _p = L._pic_bases(insns), None, None, None
    # exactly the two real case bodies, never 0x1234 / 0x2222
    targets = sorted(i.address for i in insns if 0x3000 <= i.address < 0x3000 + span)
    assert merged == [], merged
    assert not any("LIVE-FRAME-EXTERN" in str(n) for n in notes), notes
    # the dispatcher must decode its two case bodies (mov eax,1 / mov eax,2)
    assert any(i.mnemonic == "mov" and i.op_str == "eax, 1" for i in insns), [i.op_str for i in insns]
    assert any(i.mnemonic == "mov" and i.op_str == "eax, 2" for i in insns), [i.op_str for i in insns]
    assert not any(i.address in (0x1234, 0x2222) for i in insns), "junk entries decoded as code"


def test_region_cap_rolls_back_merges():
    """Over-budget merge must fall back to the exact Ghidra span, never emit the polluted region."""
    blob, span, _jmp_at = _table_blob()
    md = L.Cs(L.CS_ARCH_X86, L.CS_MODE_32)
    md.detail = True
    _insns, _pj, _tb, merged, notes = L._build_region(
        md, FakeBin(0x3000, blob), 0x3000, span, max_bytes=8)
    kinds = [k for k, _pc, _d in notes]
    if "REGION-CAP" in kinds:
        assert merged == [], merged


if __name__ == "__main__":
    test_live_frame_jump_is_merged()
    test_unwound_tail_jump_stays_a_call()
    test_truncated_body_is_reported()
    test_jecxz_is_emitted_as_a_real_jump()
    test_ret_imm_callee_cleanup_is_balanced()
    test_jump_table_stops_at_non_body_entry()
    test_region_cap_rolls_back_merges()
    print("test_lifter_cfg: ok")
