#!/usr/bin/env python3
"""Dynamic-dispatch target seeding regression.

When a live-frame indirect jump cannot be resolved to a static table, recursive descent cannot reach
its case bodies without extra seed addresses.  This test verifies that seed_addrs decodes and
registers those targets in the re-entry switch (and that 0x00101CD0 -> 0x00107080 now resolves
natively without seeds).
"""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "recomp"))
import lift_x86 as L  # noqa: E402

SIZES = ROOT / "build" / "ghidra_sizes_clean.tsv"


class _MemBinary:
    def __init__(self, base: int, blob: bytes):
        self.base = base
        self.blob = blob

    def has_vma(self, vma: int) -> bool:
        return self.base <= vma < self.base + len(self.blob)

    def read_bytes(self, vma: int, size: int) -> bytes:
        off = vma - self.base
        return self.blob[off:off + size]


def main():
    md = L.Cs(L.CS_ARCH_X86, L.CS_MODE_32)
    md.detail = True

    # 1. Synthetic unresolvable live-frame indirect jump: target at +0x20 requires seed_addrs.
    fn = 0x00220000
    tgt = fn + 0x20
    buf = bytearray(b"\x90" * 0x40)
    buf[0x00:0x08] = bytes.fromhex("55 89 e5 83 ec 08 ff e0")        # push ebp; mov ebp,esp; sub esp,8; jmp eax
    buf[0x20:0x29] = bytes.fromhex("b8 2a 00 00 00 89 ec 5d c3")     # mov eax,42; mov esp,ebp; pop ebp; ret
    bin_obj = _MemBinary(fn, bytes(buf))

    seeded, _, _ = L.lift_function(md, bin_obj, fn, len(buf), "auto", {tgt})
    plain, _, _ = L.lift_function(md, bin_obj, fn, len(buf), "auto", set())
    assert f"L_{tgt:08x}:" in seeded, "target label missing with seeds"
    assert f"case 0x{tgt:08x}u: goto L_{tgt:08x};" in seeded, "dispatch case missing with seeds"
    assert f"L_{tgt:08x}:" not in plain, "unseeded lift unexpectedly decoded unreachable target"
    print(f"ok synthetic 0x{fn:08x} target 0x{tgt:08x} decoded+dispatched with seeds, absent without")

    # 2. Real binary check: 0x00101CD0 -> 0x00107080 is now resolved natively without seeds.
    if L.DEFAULT_BIN.exists() and SIZES.exists():
        sizes = {int(a, 16): int(s) for a, s in (ln.split() for ln in SIZES.read_text().splitlines())}
        code, _, _ = L.lift_function(md, L.MachOBinary(L.DEFAULT_BIN), 0x00101CD0, sizes[0x00101CD0], "auto", set())
        assert "L_00107080:" in code, "0x00101cd0 target 0x00107080 missing without seeds"
        assert "switch (_jt)" in code, "0x00101cd0 did not emit switch (_jt)"
        assert "x86_reentry_fallback" not in code, "0x00101cd0 still emits x86_reentry_fallback"
        print("ok 0x00101cd0 target 0x00107080 resolved natively via switch (_jt) without seeds")

    print("test_lifter_insn_seeds: ok")


if __name__ == "__main__":
    main()
