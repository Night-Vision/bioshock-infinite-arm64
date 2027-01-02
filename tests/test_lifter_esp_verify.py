#!/usr/bin/env python3
"""ESP/EBP abstract-verifier unit tests: each synthetic body must produce exactly one class of
finding (or none), proving the frame invariant checks work per instruction family."""
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "recomp"))
import lift_x86 as L  # noqa: E402

FN = 0x00002000


class FakeBin:
    def __init__(self, vma, blob):
        self.vma = vma
        self.blob = blob

    def has_vma(self, a):
        return self.vma <= a < self.vma + len(self.blob)

    def read_bytes(self, a, n):
        off = a - self.vma
        return self.blob[off:off + n]


def findings_for(blob):
    md = L.Cs(L.CS_ARCH_X86, L.CS_MODE_32)
    md.detail = True
    _code, _callees, findings = L.lift_function(md, FakeBin(FN, blob), FN, len(blob), "off")
    return [k for k, _pc, _d in findings]


def test_balanced_function_has_no_findings():
    assert findings_for(b"\x55\x89\xe5\x83\xec\x10\x83\xc4\x10\x5d\xc3") == []


def test_frame_short_is_detected():
    assert "FRAME-SHORT" in findings_for(b"\x55\x89\xe5\x50\xc3")


def test_over_pop_is_detected():
    assert "FRAME-OVER-POP" in findings_for(b"\x55\x89\xe5\x58\x58\xc3")


def test_esp_and_alignment_makes_the_frame_unknown():
    assert "FRAME-UNKNOWN" in findings_for(b"\x55\x89\xe5\x83\xe4\xf0\xc3")


def test_leave_restores_the_frame():
    assert findings_for(b"\x55\x89\xe5\x83\xec\x20\xc9\xc3") == []


if __name__ == "__main__":
    test_balanced_function_has_no_findings()
    test_frame_short_is_detected()
    test_over_pop_is_detected()
    test_esp_and_alignment_makes_the_frame_unknown()
    test_leave_restores_the_frame()
    print("test_lifter_esp_verify: ok")
