#!/usr/bin/env python3
"""Contract tests for the opt-in guest ISteamRemoteStorage v004 in thunk_bridge.c.

Run: python3 tests/test_rstorage_contract.py
The C helpers are regex-extracted from the shipped source and compiled into a
small harness, so the tests exercise the real implementation (not a Python copy).
"""
import pathlib
import re
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
SOURCE = ROOT / "src" / "recomp" / "thunk_bridge.c"
TEXT = SOURCE.read_text()


def extract_function(name):
    pattern = re.compile(r"(?:static\s+)?[A-Za-z_][A-Za-z0-9_ \*]*?\b" + re.escape(name)
                          + r"\s*\([^;{]*?\)\s*\{")
    match = pattern.search(TEXT)
    if not match:
        raise AssertionError("function not found: " + name)
    brace = TEXT.index("{", match.end() - 1)
    depth = 0
    for index in range(brace, len(TEXT)):
        if TEXT[index] == "{":
            depth += 1
        elif TEXT[index] == "}":
            depth -= 1
            if depth == 0:
                return TEXT[match.start():index + 1]
    raise AssertionError("unterminated function: " + name)


HEADER = "\n".join([
    "#include <stdio.h>", "#include <stdlib.h>", "#include <string.h>", "#include <strings.h>",
    "#include <sys/stat.h>", "#include <dirent.h>", "#include <errno.h>", "#include <stdint.h>", "#include <unistd.h>", "#include <sys/statvfs.h>",
    "typedef struct { unsigned char* base; size_t size; unsigned heap_top, stack_top; } X86Arena;",
    "X86Arena g_x86_arena;",
    "#define MEM8(a) (*(volatile unsigned char*)(g_x86_arena.base + (unsigned)(a)))",
    "#define MEM32(a) (*(volatile uint32_t*)(g_x86_arena.base + (unsigned)(a)))",
    "typedef struct { uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi; } X86Cpu;",
    "#define BS_RS_GUEST_SLOTS 23u",
    "static uint32_t g_rs_name_vma;",
    "static int bs_mkdir_p(const char* p) { return mkdir(p, 0755) == 0 || errno == EEXIST ? 0 : -1; }",
    "static int bs_steam_remote_base(char* out, size_t cap) { (void)out; (void)cap; return 0; }",
])

HELPERS = [extract_function(n) for n in (
    "bs_rs_cstr", "bs_rs_safe_name", "bs_rs_resolve_name", "bs_rs_base_dir", "bs_rs_path_for",
    "bs_rs_is_save_file", "bs_rs_name_cmp", "bs_rs_nth_name",
    "bs_rs_file_size", "bs_rs_write_file", "bs_rs_read_file",
    "bs_rs_guest_in", "bs_rs_guest_out", "bs_rs_note", "bs_rs_dispatch")]

MAIN = "\n".join([
    "int main(int argc, char** argv) {",
    "    if (argc < 3) return 2;",
    "    g_x86_arena.base = (unsigned char*)calloc(1, 0x10000);",
    "    g_x86_arena.size = 0x10000;",
    "    if (!strcmp(argv[1], \"safe\")) {",
    "        char out[256] = {0}; unsigned vma = 0x1000, i;",
    "        for (i = 0; argv[2][i]; ++i) MEM8(vma + i) = (unsigned char)argv[2][i];",
    "        printf(\"%s %s\\n\", bs_rs_safe_name(vma, out, sizeof(out)) ? \"OK\" : \"REFUSED\", out);",
    "    } else if (!strcmp(argv[1], \"path\")) {",
    "        char out[1500];",
    "        setenv(\"BS_RSTORAGE_DIR\", argv[3], 1);",
    "        printf(\"%s %s\\n\", bs_rs_path_for(argv[2], out, sizeof(out)) ? \"OK\" : \"REFUSED\", out);",
    "    } else if (!strcmp(argv[1], \"files\")) {",
    "        char path[1500], back[64] = {0}; long size;",
    "        setenv(\"BS_RSTORAGE_DIR\", argv[2], 1);",
    "        if (!bs_rs_path_for(argv[3], path, sizeof(path))) return 3;",
    "        if (!bs_rs_write_file(path, argv[4], strlen(argv[4]))) { printf(\"WRITE_FAIL\\n\"); return 4; }",
    "        size = bs_rs_file_size(path);",
    "        if (size <= 0 || bs_rs_read_file(path, back, sizeof(back) - 1) != (size_t)size ||",
    "            strcmp(back, argv[4])) { printf(\"BAD_CONTENT size=%ld\\n\", size); return 5; }",
    "        printf(\"OK size=%ld\\n\", size);",
    "    } else if (!strcmp(argv[1], \"count\")) {",
    "        char name[256]; int n = 0;",
    "        setenv(\"BS_RSTORAGE_DIR\", argv[2], 1);",
    "        while (n < 128 && bs_rs_nth_name(n, name, sizeof(name))) ++n;",
    "        printf(\"COUNT=%d\\n\", n);",
    "    } else if (!strcmp(argv[1], \"dispatch\")) {",
    "        X86Cpu cpu; int slot = atoi(argv[3]); char dummy[1500], name[256];",
    "        setenv(\"BS_RSTORAGE_DIR\", argv[2], 1);",
    "        if (!bs_rs_path_for(\"Slot1.sav\", dummy, sizeof(dummy))) return 3;",
    "        if (!bs_rs_write_file(dummy, \"checkpoint\", 10)) return 4;",
    "        g_rs_name_vma = 0x2000u;",
    "        memset(&cpu, 0, sizeof(cpu)); cpu.esp = 0x8000u;",
    "        MEM32(cpu.esp) = 0x12345678u; MEM32(cpu.esp + 4u) = 0x100u;",
    "        if (slot == 12) { MEM32(cpu.esp + 8u) = 0u; MEM32(cpu.esp + 12u) = 0x3000u; }",
    "        if (slot == 13) { MEM32(cpu.esp + 8u) = 0x3010u; MEM32(cpu.esp + 12u) = 0x3014u; }",
    "        if (slot == 0 || slot == 8 || slot == 9) { unsigned k; for (k = 0; k < 10u; ++k) MEM8(0x1000u + k) = \"Slot1.sav\"[k];",
    "            MEM8(0x100au) = 0; MEM32(cpu.esp + 8u) = 0x1000u; }",
    "        if (slot == 0) { unsigned k; for (k = 0; k < 10u; ++k) MEM8(0x1200u + k) = \"checkpoint\"[k];",
    "            MEM32(cpu.esp + 12u) = 0x1200u; MEM32(cpu.esp + 16u) = 10u; }",
    "        bs_rs_dispatch(&cpu, slot);",
    "        if (slot == 0) printf(\"DISPATCH write=%u esp=0x%x\\n\", cpu.eax, cpu.esp);",
    "        else if (slot == 8) printf(\"DISPATCH size=%u esp=0x%x\\n\", cpu.eax, cpu.esp);",
    "        else if (slot == 9) printf(\"DISPATCH stamp=%u esp=0x%x\\n\", cpu.eax, cpu.esp);",
    "        else if (slot == 11) printf(\"DISPATCH count=%u esp=0x%x\\n\", cpu.eax, cpu.esp);",
    "        else if (slot == 12) {",
    "            memcpy(name, (const void*)(g_x86_arena.base + cpu.eax), sizeof(name));",
    "            printf(\"DISPATCH ptr=0x%x size=%u name=%s esp=0x%x\\n\",",
    "                   cpu.eax, MEM32(0x3000u), name, cpu.esp);",
    "        } else if (slot == 13) printf(\"DISPATCH ok=%u total=%u avail=%u esp=0x%x\\n\",",
    "                                      cpu.eax, MEM32(0x3010u), MEM32(0x3014u), cpu.esp);",
    "        else return 2;",
    "    } else if (!strcmp(argv[1], \"dispatch-name\")) {",
    "        X86Cpu cpu; int slot = atoi(argv[3]); unsigned k;",
    "        setenv(\"BS_RSTORAGE_DIR\", argv[2], 1);",
    "        memset(&cpu, 0, sizeof(cpu)); cpu.esp = 0x8000u;",
    "        MEM32(cpu.esp) = 0x12345678u; MEM32(cpu.esp + 4u) = 0x100u;",
    "        for (k = 0; k < 255u && argv[4][k]; ++k) MEM8(0x1000u + k) = (unsigned char)argv[4][k];",
    "        MEM8(0x1000u + k) = 0; MEM32(cpu.esp + 8u) = 0x1000u;",
    "        if (slot == 1) { MEM32(cpu.esp + 12u) = 0x1200u; MEM32(cpu.esp + 16u) = 64u; }",
    "        bs_rs_dispatch(&cpu, slot);",
    "        if (slot == 8) printf(\"DISPATCH size=%u\\n\", cpu.eax);",
    "        else if (slot == 1) { char got[65]; memcpy(got, (const void*)(g_x86_arena.base + 0x1200u), cpu.eax); got[cpu.eax] = 0;",
    "            printf(\"DISPATCH read=%u data=%s\\n\", cpu.eax, got); }",
    "        else return 2;",
    "    } else return 2;",
    "    return 0;",
    "}",
])


def run_harness(*args):
    harness = HEADER + "\n\n" + "\n\n".join(HELPERS) + "\n" + MAIN + "\n"
    with tempfile.TemporaryDirectory() as temporary_directory:
        source = pathlib.Path(temporary_directory) / "harness.c"
        binary = pathlib.Path(temporary_directory) / "harness"
        source.write_text(harness)
        compiled = subprocess.run(
            ["clang", "-std=gnu11", "-O0", "-o", str(binary), str(source)],
            capture_output=True, text=True, timeout=60)
        assert compiled.returncode == 0, compiled.stderr
        result = subprocess.run([str(binary)] + list(args), capture_output=True, text=True, timeout=20)
        assert result.returncode == 0, result.stderr
        return result.stdout.strip()


def test_default_null_and_opt_in_gating():
    assert "static int bs_steam_ifaces_enabled(void)" in TEXT
    assert "getenv(\"BS_STEAM_IFACES\")" in TEXT
    assert "if (bs_steam_ifaces_enabled()) {" in TEXT
    assert "s_rstorage_on ? (void*)thunk_steam_remote_storage : (void*)thunk_ret0" in TEXT
    assert "return s_rstorage_on ? g_rs_obj_vma : 0u;" in TEXT
    assert "return bs_handle_intern((void*)s_rs_vtable)" not in TEXT
    assert "bs_rs_build_guest_objects();" in TEXT
    assert "x86_register(k_rs_stubs[i].vma, k_rs_stubs[i].fn);" in TEXT


def test_v004_slot_order_and_count():
    assert "#define BS_RS_GUEST_SLOTS     23u" in TEXT
    slots = re.findall(r"BS_RS_STUB\((\d+)\)", TEXT)
    assert slots == [str(i) for i in range(23)], slots
    order = re.search(r"/\* v004 order: (.*?) \*/", TEXT, re.S)
    assert order and "13 GetQuota" in order.group(1) and "21 GetCachedUGCHandle" in order.group(1)
    assert "case 8: {   /* v004: int32 GetFileSize(this, name) -- no out pointer */" in TEXT


def test_all_required_getters_opt_in():
    for needle in ("s_rstorage_on ? (void*)thunk_steam_get_mm",
                   "s_rstorage_on ? (void*)thunk_steam_get_mms",
                   "s_rstorage_on ? (void*)thunk_steam_get_net",
                   "s_rstorage_on ? (void*)thunk_steam_get_client",
                   "s_rstorage_on ? (void*)thunk_steam_get_gsinit",
                   "return s_rstorage_on ? bs_rs_dummy_object() : 0u;"):
        assert needle in TEXT, needle


def test_safe_filename_mapping():
    for name in ("profile.bin", "S_Light_P-0.sav", "TWN-0_12_16_2026_21_19_46_2.bkm"):
        assert run_harness("safe", name) == "OK " + name
    for bad in ("../evil", "/etc/passwd", "sub/x", "..", ".hidden", "a\\b", "bad name", ""):
        assert run_harness("safe", bad).startswith("REFUSED"), bad


def test_path_base_and_file_backed_methods():
    with tempfile.TemporaryDirectory() as temporary_directory:
        assert run_harness("path", "profile.bin", temporary_directory) == "OK " + temporary_directory + "/profile.bin"
        assert run_harness("files", temporary_directory, "Slot1.sav", "checkpoint").startswith("OK size=10")
        assert run_harness("count", temporary_directory) == "COUNT=1"
        (pathlib.Path(temporary_directory) / "profile.bin").write_bytes(b"x")
        assert run_harness("count", temporary_directory) == "COUNT=2"


def test_dispatch_slots_11_12_13():
    with tempfile.TemporaryDirectory() as temporary_directory:
        write_out = run_harness("dispatch", temporary_directory, "0")
        assert write_out == "DISPATCH write=1 esp=0x8004", write_out
        assert (pathlib.Path(temporary_directory) / "Slot1.sav").read_bytes() == b"checkpoint"
        size_out = run_harness("dispatch", temporary_directory, "8")
        assert size_out == "DISPATCH size=10 esp=0x8004", size_out
        stamp_out = run_harness("dispatch", temporary_directory, "9")
        assert stamp_out.startswith("DISPATCH stamp=") and stamp_out.endswith("esp=0x8004"), stamp_out
        count = run_harness("dispatch", temporary_directory, "11")
        assert count == "DISPATCH count=1 esp=0x8004", count
        name_out = run_harness("dispatch", temporary_directory, "12")
        assert name_out == "DISPATCH ptr=0x2000 size=10 name=Slot1.sav esp=0x8004", name_out
        quota = run_harness("dispatch", temporary_directory, "13")
        fields = dict(part.split("=") for part in quota.split()[1:])
        assert fields["ok"] == "1" and int(fields["avail"]) >= 84 * 1024 * 1024, quota
        assert int(fields["total"]) >= int(fields["avail"]), quota
        assert fields["esp"] == "0x8004", quota


def test_steam_savedata_subdir_layout():
    with tempfile.TemporaryDirectory() as temporary_directory:
        base = pathlib.Path(temporary_directory)
        (base / "profile.bin").write_bytes(b"prof")
        savedata = base / "savedata"
        savedata.mkdir()
        (savedata / "TWN-0_later.sav").write_bytes(b"savedata123")
        (savedata / "TWN-0_later.bkm").write_bytes(b"bookmark")
        assert run_harness("path", "profile.bin", temporary_directory) == "OK " + str(base / "profile.bin")
        assert run_harness("path", "TWN-0_later.sav", temporary_directory) == "OK " + str(savedata / "TWN-0_later.sav")
        assert run_harness("path", "TWN-0_later.bkm", temporary_directory) == "OK " + str(savedata / "TWN-0_later.bkm")
        assert run_harness("count", temporary_directory) == "COUNT=3"


def test_getfilesize_savedata_relative_and_zero_semantics():
    with tempfile.TemporaryDirectory() as temporary_directory:
        base = pathlib.Path(temporary_directory)
        (base / "savedata").mkdir()
        (base / "savedata" / "Slot1.sav").write_bytes(b"1234567890")
        (base / "savedata" / "TWN-0_later.sav").write_bytes(b"abcdefghij")
        assert run_harness("dispatch-name", temporary_directory, "8",
                           "savedata/Slot1.sav") == "DISPATCH size=10"
        assert run_harness("dispatch-name", temporary_directory, "8",
                           "SaveData\\TWN-0_later.sav") == "DISPATCH size=10"
        assert run_harness("dispatch-name", temporary_directory, "8",
                           "savedata/TWN-0_later.sav") == "DISPATCH size=10"
        for bad in ("savedata/missing.sav", "missing.sav", "", "..", "../x.sav",
                    "/etc/passwd", "savedata/../x.sav", "savedata/sub/x.sav",
                    "other/x.sav", "other\\x.sav", ".hidden"):
            assert run_harness("dispatch-name", temporary_directory, "8", bad) == "DISPATCH size=0", bad


def test_fileread_savedata_relative_and_traversal():
    with tempfile.TemporaryDirectory() as temporary_directory:
        base = pathlib.Path(temporary_directory)
        (base / "savedata").mkdir()
        (base / "savedata" / "Slot1.sav").write_bytes(b"1234567890")
        assert run_harness("dispatch-name", temporary_directory, "1",
                           "savedata/Slot1.sav") == "DISPATCH read=10 data=1234567890"
        assert run_harness("dispatch-name", temporary_directory, "1",
                           "SaveData\\Slot1.sav") == "DISPATCH read=10 data=1234567890"
        for bad in ("savedata/../x.sav", "/etc/passwd", "other\\x.sav", "other/x.sav"):
            assert run_harness("dispatch-name", temporary_directory, "1", bad) == "DISPATCH read=0 data=", bad


if __name__ == "__main__":
    failures = []
    for name, case in sorted(globals().items()):
        if not name.startswith("test_") or not callable(case):
            continue
        try:
            case()
            print("PASS", name)
        except Exception as exc:  # noqa: BLE001 - standalone runner reports all cases
            failures.append(name)
            print("FAIL", name, repr(exc))
    raise SystemExit(1 if failures else 0)
