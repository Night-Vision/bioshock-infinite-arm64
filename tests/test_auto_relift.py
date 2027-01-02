#!/usr/bin/env python3
"""Unit tests for tools/auto_relift.py and nested PIC jump-table lifting in recomp/lift_x86.py."""
from __future__ import annotations

import os
import pathlib
import struct
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "recomp"))

import auto_relift  # noqa: E402

try:
    import lift_x86  # noqa: E402
    HAS_CAPSTONE = True
except ModuleNotFoundError:
    lift_x86 = None
    HAS_CAPSTONE = False


class _MemBinary:
    """Minimal MachOBinary-compatible memory slice for synthetic lifter unit tests."""

    def __init__(self, base: int, blob: bytes):
        self.base = base
        self.blob = blob

    def has_vma(self, vma: int) -> bool:
        return self.base <= vma < self.base + len(self.blob)

    def read_bytes(self, vma: int, size: int) -> bytes:
        off = vma - self.base
        return self.blob[off:off + size]


class AutoReliftTests(unittest.TestCase):
    def test_parse_crash_log_extracts_and_filters(self):
        log = "\n".join([
            "[x86] REENTRY FALLBACK eip=0x0013dacc esp=0x097454f4 (no dispatch label)",
            "[x86] REENTRY FALLBACK eip=0x0013dacc esp=0x097454f4 (duplicate)",
            "[x86] UNIMPLEMENTED guest pc=0x006e8855 esp=0x77fee93c (trap)",
            "[x86] MISSING target 0x00140020 callsite=0x00123456",
            "[x86] MISSING target 0x013ef4bc callsite=0x00123456",  # import stub: must be filtered
            "[x86] MISSING target 0x00000000 callsite=0x00123456",  # null: must be filtered
        ])
        parsed = auto_relift.parse_crash_log(log)
        self.assertEqual(parsed["reentry"], [0x0013dacc])
        self.assertEqual(parsed["unimpl"], [0x006e8855])
        self.assertEqual(parsed["missing"], [0x00140020])

    def test_find_containing_function(self):
        starts = [0x00100000, 0x0013ca10, 0x0013e410]
        self.assertEqual(auto_relift.find_containing_function(0x0013dacc, starts), (0x0013ca10, 0x1a00))
        self.assertEqual(auto_relift.find_containing_function(0x0013ca10, starts), (0x0013ca10, 0x1a00))
        self.assertIsNone(auto_relift.find_containing_function(0x00090000, starts))
        self.assertIsNone(auto_relift.find_containing_function(0x0013ca10, []))

    def test_accept_relifted_body_guard(self):
        old_fn = (
            "void x86_sub_0013ca10(X86Cpu* cpu) {\n"
            "L_0013ca20:;\n"
            "L_0013ca30:;\n"
            "    switch (_jt) { case 0x0013ca20u: goto L_0013ca20; }\n"
            "}\n"
        )
        dropped_labels = (
            "void x86_sub_0013ca10(X86Cpu* cpu) {\n"
            "L_0013ca20:;\n"
            "    switch (_jt) { case 0x0013ca20u: goto L_0013ca20; }\n"
            "    switch (_jt) { case 0x0013ca20u: goto L_0013ca20; }\n"
            "}\n"
        )
        added_switch = (
            "void x86_sub_0013ca10(X86Cpu* cpu) {\n"
            "L_0013ca20:;\n"
            "L_0013ca30:;\n"
            "L_0013dacc:;\n"
            "    switch (_jt) { case 0x0013ca20u: goto L_0013ca20; }\n"
            "    switch (_jt) { case 0x0013daccu: goto L_0013dacc; }\n"
            "}\n"
        )
        swapped_labels = (
            "void x86_sub_0013ca10(X86Cpu* cpu) {\n"
            "L_0013ca20:;\n"
            "L_0013dacc:;\n"
            "L_0013dad0:;\n"
            "    switch (_jt) { case 0x0013ca20u: goto L_0013ca20; }\n"
            "    switch (_jt) { case 0x0013daccu: goto L_0013dacc; }\n"
            "}\n"
        )
        self.assertFalse(auto_relift.accept_relifted_body(old_fn, dropped_labels))
        self.assertFalse(auto_relift.accept_relifted_body(old_fn, swapped_labels))
        self.assertFalse(auto_relift.accept_relifted_body(old_fn, old_fn))
        self.assertTrue(auto_relift.accept_relifted_body(old_fn, added_switch))
        old_reentry = (
            "void x86_sub_00101cd0(X86Cpu* cpu) {\n"
            "    extern void x86_reentry_fallback(X86Cpu* cpu, uint32_t eip);\n"
            "L_00101cd0:;\nL_00101cd1:;\nL_00101cd3:;\n"
            "}\n"
        )
        clean_switch = (
            "void x86_sub_00101cd0(X86Cpu* cpu) {\n"
            "L_00101cd0:;\n"
            "    switch (_jt) { case 0x00101cd0u: goto L_00101cd0; }\n"
            "}\n"
        )
        self.assertTrue(auto_relift.accept_relifted_body(old_reentry, clean_switch))
        old_reentry_with_cases = (
            "void x86_sub_001467d0(X86Cpu* cpu) {\n"
            "    extern void x86_reentry_fallback(X86Cpu* cpu, uint32_t eip);\n"
            "    switch (_jt) { case 0x00146e86u: goto L_00146e86; case 0x00146e31u: goto L_00146e31; }\n"
            "}\n"
        )
        dropped_case = (
            "void x86_sub_001467d0(X86Cpu* cpu) {\n"
            "    switch (_jt) { case 0x00146e31u: goto L_00146e31; }\n"
            "}\n"
        )
        self.assertFalse(auto_relift.accept_relifted_body(old_reentry_with_cases, dropped_case))
        old_tail_reentry = (
            "void x86_sub_00126569(X86Cpu* cpu) {\n"
            "    extern void x86_reentry_fallback(X86Cpu* cpu, uint32_t eip);\n"
            "L_00126569:;\nL_001265e0:;\n"
            "    cpu->eip = (uint32_t)(cpu->eax);\n"
            "    return;\n"
            "}\n"
        )
        clean_tail = (
            "void x86_sub_00126569(X86Cpu* cpu) {\n"
            "    x86_call(cpu, cpu->eax);\n"
            "    return;\n"
            "}\n"
        )
        self.assertTrue(auto_relift.accept_relifted_body(old_tail_reentry, clean_tail))

    def test_accept_relifted_body_allows_div_inline_zero_guard(self):
        old_fn = (
            "void x86_sub_0081a146(X86Cpu* cpu) {\n"
            "    x86_unimplemented(cpu, 0x0081a230u); return;\n"
            "}\n"
        )
        new_fn = (
            "void x86_sub_0081a146(X86Cpu* cpu) {\n"
            "    { uint32_t _n = cpu->eax & 0xFFFFu; uint32_t _d = (uint32_t)(uint8_t)((uint8_t)(cpu->ecx & 0xFFu)); "
            "if (_d == 0u) { x86_unimplemented(cpu, 0x0081a230u); return; } "
            "cpu->eax = (cpu->eax & 0xFFFF0000u) | ((_n / _d) & 0xFFu) | (((_n % _d) & 0xFFu) << 8); }\n"
            "}\n"
        )
        self.assertTrue(auto_relift.is_standalone_unimpl("    x86_unimplemented(cpu, 0x0081a230u); return;"))
        self.assertFalse(auto_relift.is_standalone_unimpl(
            "    { uint32_t _n = cpu->eax & 0xFFFFu; if (_d == 0u) { x86_unimplemented(cpu, 0x0081a230u); return; } }"
        ))
        self.assertTrue(auto_relift.accept_relifted_body(old_fn, new_fn))

    def test_index_shard_functions(self):
        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td)
            (p / "x86_shard_001.c").write_text(
                "void x86_sub_0039e306(X86Cpu* cpu) {\n}\n"
                "void x86_sub_0039fd52(X86Cpu* cpu) {\n}\n"
            )
            starts, fn_to_shards = auto_relift.index_shard_functions(p)
            self.assertEqual(starts, [0x0039E306, 0x0039FD52])
            self.assertEqual(fn_to_shards[0x0039E306], [p / "x86_shard_001.c"])

    def test_resolve_default_bin_honors_bs_gamedata(self):
        with tempfile.TemporaryDirectory() as td:
            contents = pathlib.Path(td) / "BioShock3.app" / "Contents"
            gd = contents / "GameData"
            macos = contents / "MacOS"
            gd.mkdir(parents=True)
            macos.mkdir(parents=True)
            fake_bin = macos / "BioShock3"
            fake_bin.write_bytes(b"\xce\xfa\xed\xfe")
            prev = os.environ.get("BS_GAMEDATA")
            try:
                os.environ["BS_GAMEDATA"] = str(gd)
                self.assertEqual(auto_relift.resolve_default_bin(), fake_bin.resolve())
            finally:
                if prev is None:
                    os.environ.pop("BS_GAMEDATA", None)
                else:
                    os.environ["BS_GAMEDATA"] = prev

    @unittest.skipUnless(HAS_CAPSTONE, "capstone not installed in this Python environment")
    def test_lift_single_insn_accepts_div_and_idiv_zero_guards(self):
        import patch_wwise_traps  # noqa: PLC0415

        md = lift_x86.Cs(lift_x86.CS_ARCH_X86, lift_x86.CS_MODE_32)
        md.detail = True
        for vma, raw in (
            (0x0081A230, bytes.fromhex("f6 f1")),     # div cl
            (0x0081A232, bytes.fromhex("f6 f9")),     # idiv cl
            (0x0081A234, bytes.fromhex("66 f7 f9")),  # idiv cx
        ):
            ins, body, err = patch_wwise_traps.lift_single_insn(md, _MemBinary(vma, raw), vma)
            self.assertIsNone(err, msg=f"unexpected error for {ins}: {err}")
            self.assertTrue(body)
            self.assertFalse(any(auto_relift.is_standalone_unimpl(ln) for ln in body))
        for vma, raw in (
            (0x000524CE, bytes.fromhex("0f 0b")),  # ud2
            (0x004C3357, bytes.fromhex("cc")),     # int3
        ):
            _ins, body, err = patch_wwise_traps.lift_single_insn(md, _MemBinary(vma, raw), vma)
            self.assertEqual(err, "still unimplemented")
            self.assertIsNone(body)

    @unittest.skipUnless(HAS_CAPSTONE, "capstone not installed in this Python environment")
    def test_nested_pic_jumptable_fixed_point(self):
        # Build a synthetic i386 function with an outer PIC switch whose case 1
        # contains a nested PIC switch (matching CAkAudioMgr::ProcessMsgQueue 0x0013ca10).
        fn_addr = 0x00200000
        # Prologue:
        #   0x00: 55               push ebp
        #   0x01: 89 e5            mov ebp, esp
        #   0x03: e8 00 00 00 00   call $+5
        #   0x08: 5b               pop ebx          ; pic_base = fn_addr + 8
        # Outer switch dispatch (at 0x09):
        #   0x09: 8b 84 83 80 00 00 00   mov eax, [ebx + eax*4 + 0x80]
        #   0x10: 01 d8                  add eax, ebx
        #   0x12: ff e0                  jmp eax
        # Outer case 0 (at 0x20):
        #   0x20: b8 01 00 00 00   mov eax, 1
        #   0x25: 5d               pop ebp
        #   0x26: c3               ret
        # Outer case 1 / inner switch dispatch (at 0x30):
        #   0x30: 8b 84 8b 90 00 00 00   mov eax, [ebx + ecx*4 + 0x90]
        #   0x37: 01 d8                  add eax, ebx
        #   0x39: ff e0                  jmp eax
        # Inner case 0 (at 0x40):
        #   0x40: b8 02 00 00 00   mov eax, 2
        #   0x45: 5d               pop ebp
        #   0x46: c3               ret
        # Inner case 1 (at 0x50):
        #   0x50: b8 03 00 00 00   mov eax, 3
        #   0x55: 5d               pop ebp
        #   0x56: c3               ret
        # Outer PIC table at pic_base + 0x80 = fn_addr + 0x88 -> offsets to 0x20, 0x30
        # Inner PIC table at pic_base + 0x90 = fn_addr + 0x98 -> offsets to 0x40, 0x50
        buf = bytearray(b"\x90" * 0xB0)
        pic_base = fn_addr + 8

        def place(off: int, data: bytes) -> None:
            buf[off:off + len(data)] = data

        place(0x00, bytes.fromhex("55 89 e5 e8 00 00 00 00 5b"))
        place(0x09, bytes.fromhex("8b 84 83 80 00 00 00 01 d8 ff e0"))
        place(0x20, bytes.fromhex("b8 01 00 00 00 5d c3"))
        place(0x30, bytes.fromhex("8b 84 8b 90 00 00 00 01 d8 ff e0"))
        place(0x40, bytes.fromhex("b8 02 00 00 00 5d c3"))
        place(0x50, bytes.fromhex("b8 03 00 00 00 5d c3"))

        place(0x88, struct.pack("<ii", (fn_addr + 0x20) - pic_base, (fn_addr + 0x30) - pic_base))
        place(0x98, struct.pack("<ii", (fn_addr + 0x40) - pic_base, (fn_addr + 0x50) - pic_base))

        bin_obj = _MemBinary(fn_addr, bytes(buf))
        md = lift_x86.Cs(lift_x86.CS_ARCH_X86, lift_x86.CS_MODE_32)
        md.detail = True

        code, _callees, _findings = lift_x86.lift_function(md, bin_obj, fn_addr, len(buf))
        self.assertEqual(code.count("switch (_jt)"), 2, msg=code)
        self.assertIn(f"L_{fn_addr + 0x40:08x}:;", code)
        self.assertIn(f"L_{fn_addr + 0x50:08x}:;", code)
        self.assertNotIn("x86_reentry_fallback", code)

    @unittest.skipUnless(HAS_CAPSTONE, "capstone not installed in this Python environment")
    def test_large_pic_jumptable_and_live_frame_skips_reentry_fallback(self):
        # Live frame (sub esp, 0x10) + >256-entry PIC jump table (like 0x00101cd0's 768-entry table):
        # must resolve entries beyond 256, report full table span, and omit x86_reentry_fallback.
        fn_addr = 0x00210000
        n_entries = 300
        table_off = 0x40
        buf = bytearray(b"\x90" * (table_off + n_entries * 4 + 0x40))
        pic_base = fn_addr + 0x0B

        def place(off: int, data: bytes) -> None:
            buf[off:off + len(data)] = data

        # 0x00: push ebp; mov ebp, esp; sub esp, 0x10; call $+5; pop ebx
        place(0x00, bytes.fromhex("55 89 e5 83 ec 10 e8 00 00 00 00 5b"))
        # 0x0c: mov eax, [ebx + eax*4 + (table_off - 0x0b)]; add eax, ebx; jmp eax
        disp = table_off - 0x0B
        place(0x0C, bytes.fromhex("8b 84 83") + struct.pack("<i", disp) + bytes.fromhex("01 d8 ff e0"))
        # Case A at 0x20, Case B (only at index 299) at 0x30
        place(0x20, bytes.fromhex("b8 01 00 00 00 89 ec 5d c3"))
        place(0x30, bytes.fromhex("b8 02 00 00 00 89 ec 5d c3"))

        rel_a = (fn_addr + 0x20) - pic_base
        rel_b = (fn_addr + 0x30) - pic_base
        for idx in range(n_entries):
            rel = rel_b if idx == n_entries - 1 else rel_a
            place(table_off + idx * 4, struct.pack("<i", rel))

        bin_obj = _MemBinary(fn_addr, bytes(buf))
        md = lift_x86.Cs(lift_x86.CS_ARCH_X86, lift_x86.CS_MODE_32)
        md.detail = True

        insns = lift_x86._cfg_disasm(md, bin_obj, [(fn_addr, fn_addr + len(buf))])
        bases = lift_x86._pic_bases(insns)
        jt, tables = lift_x86._resolve_pic_jumptables(bin_obj, insns, fn_addr, fn_addr + len(buf), bases)
        self.assertEqual(tables, [(fn_addr + table_off, fn_addr + table_off + n_entries * 4)])
        self.assertIn(fn_addr + 0x30, jt[fn_addr + 0x15])

        code, _callees, _findings = lift_x86.lift_function(md, bin_obj, fn_addr, len(buf))
        self.assertEqual(code.count("switch (_jt)"), 1, msg=code)
        self.assertIn(f"L_{fn_addr + 0x30:08x}:;", code)
        self.assertNotIn("x86_reentry_fallback", code)
        self.assertNotIn("switch (_re)", code)


if __name__ == "__main__":
    unittest.main()
