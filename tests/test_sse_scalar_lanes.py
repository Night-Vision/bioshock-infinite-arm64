#!/usr/bin/env python3
"""
test_sse_scalar_lanes.py — Regression test for SSE scalar lane semantics (commit 0ac9790).

Verifies that recomp/lift_x86.py emits correct Intel SDM lane semantics for:
  - movss xmm, xmm   : preserves upper 96 bits (bits [127:32]) of dst
  - movss xmm, m32   : zero-extends bits [127:32] (sets xmm[d][1] = 0u)
  - movsd xmm, xmm   : preserves upper 64 bits (xmm[d][1]) of dst
  - movsd xmm, m64   : zeroes upper 64 bits (sets xmm[d][1] = 0u)
  - cvtsi2ss xmm, r/m: preserves upper 96 bits via 4-byte memcpy into xmm[d][0]

Runs both a static contract check on recomp/lift_x86.py (works in any Python 3
environment without capstone) and, when capstone is installed, a live lifter
disassembly check on real x86 machine bytes.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
LIFT_PY = ROOT / "recomp" / "lift_x86.py"


def check_source_contract() -> None:
    src = LIFT_PY.read_text(encoding="utf-8")

    # 1. movsd xmm, m64 zeroes xmm[d][1]
    assert (
        'cpu->xmm[{XMM_REG[ops[0].reg]}][0] = MEM64({mem_ea(ops[1])}); '
        'cpu->xmm[{XMM_REG[ops[0].reg]}][1] = 0u;'
    ) in src, "movsd xmm, m64 must zero xmm[d][1]"

    # 2. movsd xmm, xmm preserves xmm[d][1] (only assigns lane [0], no [1] = 0)
    assert (
        'cpu->xmm[{XMM_REG[ops[0].reg]}][0] = cpu->xmm[{XMM_REG[ops[1].reg]}][0];"'
    ) in src, "movsd xmm, xmm must preserve upper 64 bits"

    # 3. movss xmm, m32 zero-extends bits [127:32]
    assert (
        'cpu->xmm[{XMM_REG[ops[0].reg]}][0] = (uint64_t)MEM32({mem_ea(ops[1])}); '
        'cpu->xmm[{XMM_REG[ops[0].reg]}][1] = 0u;'
    ) in src, "movss xmm, m32 must zero-extend bits [127:32]"

    # 4. movss xmm, xmm preserves bits [63:32] via 0xFFFFFFFF00000000ULL mask and leaves [1] untouched
    assert re.search(
        r'cpu->xmm\[\{d\}\]\[0\]\s*=\s*\(cpu->xmm\[\{d\}\]\[0\]\s*&\s*0xFFFFFFFF00000000ULL\)\s*\|\s*'
        r'\(uint64_t\)\(uint32_t\)cpu->xmm\[\{sr\}\]\[0\];',
        src,
    ), "movss xmm, xmm must preserve bits [127:32] using 0xFFFFFFFF00000000ULL mask"

    # 5. cvtsi2ss preserves upper 96 bits via 4-byte memcpy into xmm[d][0] (not 64-bit/128-bit overwrite)
    m_cvt = re.search(
        r'elif m == "cvtsi2ss" and len\(ops\) == 2:(.*?)elif m == "cvtsi2sd"',
        src,
        re.S,
    )
    assert m_cvt, "cvtsi2ss handler not found"
    cvt_block = m_cvt.group(1)
    assert "memcpy(&cpu->xmm[{d}][0],&_f,4);" in cvt_block, (
        f"cvtsi2ss must write only 4 bytes into xmm[d][0]: {cvt_block}"
    )
    assert "[1] = 0" not in cvt_block, "cvtsi2ss must not clobber xmm[d][1]"


def check_live_lifter_if_capstone() -> bool:
    try:
        import capstone  # noqa: F401
    except ImportError:
        return False

    sys.path.insert(0, str(ROOT / "recomp"))
    import lift_x86 as L

    class FakeBin:
        def __init__(self, vma: int, blob: bytes):
            self.vma = vma
            self.blob = blob

        def has_vma(self, a: int) -> bool:
            return self.vma <= a < self.vma + len(self.blob)

        def read_bytes(self, a: int, n: int) -> bytes:
            off = a - self.vma
            return self.blob[off : off + n]

    md = L.Cs(L.CS_ARCH_X86, L.CS_MODE_32)
    md.detail = True

    def lift_one(blob_hex: str) -> str:
        blob = bytes.fromhex(blob_hex)
        code, _callees, _findings = L.lift_function(md, FakeBin(0x00100000, blob), 0x00100000, len(blob))
        return code

    # movss xmm0, xmm1; ret — preserves bits [127:32]
    c_movss_rr = lift_one("F30F10C1 C3")
    assert "0xFFFFFFFF00000000ULL" in c_movss_rr and "xmm[0][1]" not in c_movss_rr, c_movss_rr

    # movss xmm0, dword ptr [eax]; ret — zero-extends bits [127:32]
    c_movss_rm = lift_one("F30F1000 C3")
    assert "(uint64_t)MEM32(" in c_movss_rm and "cpu->xmm[0][1] = 0u;" in c_movss_rm, c_movss_rm

    # movsd xmm0, xmm1; ret — preserves upper 64 bits
    c_movsd_rr = lift_one("F20F10C1 C3")
    assert "cpu->xmm[0][0] = cpu->xmm[1][0];" in c_movsd_rr and "xmm[0][1]" not in c_movsd_rr, c_movsd_rr

    # movsd xmm0, qword ptr [eax]; ret — zeroes upper 64 bits
    c_movsd_rm = lift_one("F20F1000 C3")
    assert "MEM64(" in c_movsd_rm and "cpu->xmm[0][1] = 0u;" in c_movsd_rm, c_movsd_rm

    # cvtsi2ss xmm0, eax; ret — preserves upper 96 bits via 4-byte memcpy
    c_cvt = lift_one("F30F2AC0 C3")
    assert "memcpy(&cpu->xmm[0][0],&_f,4);" in c_cvt and "xmm[0][1]" not in c_cvt, c_cvt

    return True


def main() -> int:
    check_source_contract()
    live = check_live_lifter_if_capstone()
    mode = "source+capstone" if live else "source-only (capstone unavailable)"
    print(f"[sse_scalar_lanes] movss/movsd/cvtsi2ss lane semantics OK ({mode})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
