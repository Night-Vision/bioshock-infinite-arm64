#!/usr/bin/env python3
"""Instruction-semantics regressions for the lifter (Steps 2-4).

Each snippet is lifted to C, compiled against the real X86Cpu/MEM macros with stub thunk
externals, executed, and its register/memory/flag effect asserted. This is the check that the
emitted code means what the mnemonics mean - the lift-time audit only proves shape, not semantics.
"""
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "recomp"))
import lift_x86 as L  # noqa: E402


class FakeBin:
    def __init__(self, vma, blob):
        self.vma = vma
        self.blob = blob

    def has_vma(self, a):
        return self.vma <= a < self.vma + len(self.blob)

    def read_bytes(self, a, n):
        off = a - self.vma
        return self.blob[off:off + n]


_BASE = 0x00010000  # each snippet lives at _BASE + i*0x100


def snippet(i, blob):
    addr = _BASE + i * 0x100
    md = L.Cs(L.CS_ARCH_X86, L.CS_MODE_32)
    md.detail = True
    code, _callees, findings = L.lift_function(md, FakeBin(addr, blob), addr, len(blob))
    assert not [f for f in findings if f[0] in ("FALLTHROUGH", "FRAME-SHORT")], findings
    return code


# ---- snippets (hex) --------------------------------------------------------------------------
SNIPPETS = [
    ("addss",        bytes.fromhex("f30f58c1c3")),               # addss xmm0, xmm1 (F3 prefix!)
    ("mulss",        bytes.fromhex("f30f59c1c3")),               # mulss xmm0, xmm1
    ("ucomiss_cmp",  bytes.fromhex("0f2ec1c3")),                 # ucomiss xmm0, xmm1
    ("pshufd",       bytes.fromhex("660f70c11bc3")),             # pshufd xmm0, xmm1, 0x1b
    ("xadd",         bytes.fromhex("f00fc10500200000c3")),       # lock xadd [0x2000], eax
    ("bswap",        bytes.fromhex("0fc8c3")),                   # bswap eax
    ("rol",          bytes.fromhex("c1c008c3")),                 # rol eax, 8
    ("shld",         bytes.fromhex("0fa4d804c3")),               # shld eax, ebx, 4
    ("jecxz",        bytes.fromhex("e305b801000000c3")),         # jecxz +5; mov eax,1
    ("jp",           bytes.fromhex("0f2ec17a05b801000000c3")),   # ucomiss; jp +5; mov eax,1
    ("fild",         bytes.fromhex("db0500300000db0d00400000c3")),  # fild [0x3000]; fisttp [0x4000]
    ("fld_st0",      bytes.fromhex("d9c0c3")),                    # fld st0; ret (Task 19 trap 0x006e8855)
    ("cpuid",        bytes.fromhex("0fa2c3")),                   # cpuid
    ("div_zero",     bytes.fromhex("f7f1c3")),                   # div ecx (ecx == 0)
    ("pinsrw_xmm_real", bytes.fromhex("660fc4c701c3")),          # pinsrw xmm0, edi, 1
    ("pinsrw_xmm_mem",  bytes.fromhex("660fc4050030000002c3")),  # pinsrw xmm0, word [0x3000], 2
    ("pinsrw_xmm_mask", bytes.fromhex("660fc4c009c3")),          # pinsrw xmm0, eax, 9 (9&7=1)
    ("pinsrw_mmx",      bytes.fromhex("0fc4c003c3")),            # pinsrw mm0, eax, 3
    ("pinsrw_mmx_mask", bytes.fromhex("0fc4c0ffc3")),            # pinsrw mm0, eax, 0xff (0xff&3=3)
]

HARNESS = r"""
#include "recomp_runtime.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static uint8_t arena[1 << 20];
X86Arena g_x86_arena = { arena, sizeof(arena), 0x1000, sizeof(arena) - 16 };

void x86_call(X86Cpu* c, uint32_t t) { (void)c; printf("CALL 0x%08x\n", t); }
void x86_reentry_fallback(X86Cpu* c, uint32_t e) { (void)c; (void)e; }
uint32_t bs_atomic_xadd(uint32_t ea, uint32_t v) {
    uint32_t* p = (uint32_t*)(void*)(g_x86_arena.base + ea); uint32_t o = *p; *p += v; return o;
}
uint32_t bs_atomic_xchg(uint32_t ea, uint32_t v) {
    uint32_t* p = (uint32_t*)(void*)(g_x86_arena.base + ea); uint32_t o = *p; *p = v; return o;
}
void bs_atomic_cmpxchg(X86Cpu* c, uint32_t ea, uint32_t e, uint32_t v) {
    uint32_t* p = (uint32_t*)(void*)(g_x86_arena.base + ea);
    if (*p == e) { *p = v; c->zf = 1u; } else { c->zf = 0u; c->eax = *p; }
}
void bs_cpuid(X86Cpu* c) { c->eax = 7u; c->ebx = 0x756e6547u; c->ecx = 0x49656e69u; c->edx = 0x6c65746eu; }
void x86_unimplemented(X86Cpu* c, uint32_t pc) { (void)c; printf("TRAP 0x%08x\n", pc); exit(3); }

static void f32(X86Cpu* c, int r, float v) { uint32_t u; memcpy(&u, &v, 4); c->xmm[r][0] = u; }

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    X86Cpu cpu; memset(&cpu, 0, sizeof(cpu));
    cpu.esp = g_x86_arena.stack_top - 0x100u;
    const char* k = argv[1];
    if (!strcmp(k, "addss") || !strcmp(k, "mulss")) {
        f32(&cpu, 0, 1.5f); f32(&cpu, 1, 2.0f);
    } else if (!strcmp(k, "ucomiss_cmp")) {
        if (argc > 2 && !strcmp(argv[2], "unordered")) cpu.xmm[0][0] = 0x7fc00000u; else f32(&cpu, 0, 1.0f);
        f32(&cpu, 1, 2.0f);
    } else if (!strcmp(k, "pshufd")) {
        uint32_t v[4] = { 1u, 2u, 3u, 4u }; memcpy(cpu.xmm[1], v, 16);
    } else if (!strcmp(k, "xadd")) {
        MEM32(0x2000u) = 5u; cpu.eax = 3u;
    } else if (!strcmp(k, "bswap")) {
        cpu.eax = 0x11223344u;
    } else if (!strcmp(k, "rol")) {
        cpu.eax = 0x12345678u;
    } else if (!strcmp(k, "shld")) {
        cpu.eax = 0x12345678u; cpu.ebx = 0x9abcdef0u;
    } else if (!strcmp(k, "jecxz") || !strcmp(k, "jp")) {
        cpu.eax = 0xaau;
        if (!strcmp(k, "jecxz")) cpu.ecx = 0u;
        else cpu.xmm[0][0] = 0x7fc00000u;   /* NaN -> PF=1 -> jp taken */
        f32(&cpu, 1, 1.0f);
    } else if (!strcmp(k, "fild")) {
        MEM32(0x3000u) = (uint32_t)(int32_t)-7;
    } else if (!strcmp(k, "fld_st0")) {
        cpu.st_top = 3; cpu.st[3] = 12.5;   /* ST(0) relative to old top */
    } else if (!strcmp(k, "div_zero")) {
        cpu.eax = 100u; cpu.edx = 0u; cpu.ecx = 0u;
    } else if (!strncmp(k, "pinsrw_xmm", 10)) {
        uint16_t words[8] = { 0x1111u, 0x2222u, 0x3333u, 0x4444u,
                              0x5555u, 0x6666u, 0x7777u, 0x8888u };
        memcpy(cpu.xmm[0], words, 16);
        if (!strcmp(k, "pinsrw_xmm_mem")) MEM16(0x3000u) = 0xABCDu;
        else cpu.edi = cpu.eax = 0xAAAABBBBu;
    } else if (!strncmp(k, "pinsrw_mmx", 10)) {
        cpu.mm[0] = 0x1122334455667788ULL; cpu.eax = 0xAAAABBBBu;
    }
%(dispatch)s
    if (!strcmp(k, "addss") || !strcmp(k, "mulss")) printf("xmm0=%08x\n", (uint32_t)cpu.xmm[0][0]);
    else if (!strcmp(k, "ucomiss_cmp"))                  printf("zf=%u pf=%u cf=%u\n", cpu.zf, cpu.pf, cpu.cf);
    else if (!strcmp(k, "pshufd"))                       printf("d=%u,%u,%u,%u\n", (uint32_t)cpu.xmm[0][0] & 0xffffffffu,
                                                                 (uint32_t)(cpu.xmm[0][0] >> 32), (uint32_t)cpu.xmm[0][1] & 0xffffffffu,
                                                                 (uint32_t)(cpu.xmm[0][1] >> 32));
    else if (!strcmp(k, "xadd"))                         printf("mem=%u eax=%u\n", MEM32(0x2000u), cpu.eax);
    else if (!strcmp(k, "fild"))                         printf("mem=%08x st_top=%d\n", MEM32(0x4000u), cpu.st_top);
    else if (!strcmp(k, "fld_st0"))                      printf("st_top=%d st=%g\n", cpu.st_top, cpu.st[cpu.st_top]);
    else if (!strcmp(k, "cpuid"))                        printf("eax=%u ebx=%08x\n", cpu.eax, cpu.ebx);
    else if (!strncmp(k, "pinsrw_xmm", 10)) {
        uint16_t w[8]; memcpy(w, cpu.xmm[0], 16);
        printf("words=%04x,%04x,%04x,%04x,%04x,%04x,%04x,%04x\n",
               w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
    else if (!strncmp(k, "pinsrw_mmx", 10))             printf("mm0=%016llx\n", (unsigned long long)cpu.mm[0]);
    else                                                 printf("eax=%08x\n", cpu.eax);
    return 0;
}
"""


def main():
    out = ["#include \"recomp_runtime.h\"", "#include <string.h>"]
    cases = []
    for i, (name, blob) in enumerate(SNIPPETS):
        out.append(snippet(i, blob))
        cases.append((name, _BASE + i * 0x100))
    dispatch = "\n".join(
        "    %s (!strcmp(k, \"%s\")) x86_sub_%08x(&cpu);"
        % ("if" if idx == 0 else "else if", name, at)
        for idx, (name, at) in enumerate(cases))
    harness = HARNESS.replace("%(dispatch)s", dispatch)
    src = "\n".join(out) + "\n" + harness
    cpath = ROOT / "build" / "lifter_semantics_probe.c"
    cpath.write_text(src)
    exe = ROOT / "build" / "lifter_semantics_probe"
    subprocess.run([
        "clang", "-std=gnu11", "-O0", "-o", str(exe), str(cpath),
        "-I", str(ROOT / "src" / "recomp"), "-I", str(ROOT / "src" / "stubs"),
    ], check=True)

    def run(case, *extra):
        p = subprocess.run([str(exe), case, *extra], capture_output=True, text=True, timeout=20)
        return p.returncode, p.stdout.strip()

    def expect(case, want, *extra):
        rc, got = run(case, *extra)
        assert got == want, (case, "got", got, "want", want)
        print("ok", case)

    # addss 1.5 + 2.0 = 3.5 -> 0x40600000 ; mulss 1.5 * 2.0 = 3.0 -> 0x40400000
    expect("addss", "xmm0=40600000")
    expect("mulss", "xmm0=40400000")
    expect("ucomiss_cmp", "zf=1 pf=1 cf=1", "unordered")
    expect("ucomiss_cmp", "zf=0 pf=0 cf=1")
    expect("pshufd", "d=4,3,2,1")
    expect("xadd", "mem=8 eax=5")
    expect("bswap", "eax=44332211")
    expect("rol", "eax=34567812")
    expect("shld", "eax=23456789")
    expect("jecxz", "eax=000000aa")
    expect("jp", "eax=000000aa")
    expect("fild", "mem=fffffff9 st_top=0")
    expect("fld_st0", "st_top=2 st=12.5")
    expect("cpuid", "eax=7 ebx=756e6547")
    expect("pinsrw_xmm_real", "words=1111,bbbb,3333,4444,5555,6666,7777,8888")
    expect("pinsrw_xmm_mem",  "words=1111,2222,abcd,4444,5555,6666,7777,8888")
    expect("pinsrw_xmm_mask", "words=1111,bbbb,3333,4444,5555,6666,7777,8888")
    expect("pinsrw_mmx",      "mm0=bbbb334455667788")
    expect("pinsrw_mmx_mask", "mm0=bbbb334455667788")
    rc, got = run("div_zero")
    assert rc == 3 and got.startswith("TRAP 0x"), (rc, got)
    print("ok div_zero (TRAP)")
    print("all lifter instruction semantics OK")


if __name__ == "__main__":
    main()
