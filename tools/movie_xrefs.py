#!/usr/bin/env python3
"""Map movie-name string references in the shipped i386 Mach-O to their enclosing
functions and those functions' direct callers.

Read-only. It never writes to GameData and never executes the binary.

The x86-32 PIC idiom for taking the address of a literal string is one of

    push imm32, mov reg,imm32, or lea reg,[imm32]

so each string VA is searched for as a little-endian 4-byte pattern and every hit
inside an instruction the sweep actually decodes is reported -- not just the first.

The enclosing-function resolver is NOT reimplemented here (controller ruling R2: a
silent second matcher is a defect). It is imported from tools/uword_crosscheck.py,
whose prologue matcher accepts both the 55 89 e5 and 55 8b ec forms of mov ebp,esp.
"""
import argparse
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from capstone import Cs, CS_ARCH_X86, CS_MODE_32  # noqa: E402
from capstone.x86 import (  # noqa: E402
    X86_OP_IMM, X86_OP_MEM, X86_REG_EIP, X86_REG_RIP,
)

import uword_crosscheck as uc  # noqa: E402  (the certified resolver)

LOADMOVIE_VA = 0x005CA20C  # UGameEngine/GFx movie loader; see report §11

DEFAULT_BIN = (
    "/Users/ilyaashirov/Library/Application Support/Steam/steamapps/common/"
    "BioShock Infinite/BioShock3.app/Contents/MacOS/BioShock3"
)


def name_in(blob, name, enc):
    """Offset of name inside blob in the given encoding, or None."""
    pattern = name.encode(enc)
    i = blob.find(pattern)
    return None if i < 0 else i


def _encodings(name):
    """ASCII+UTF-16LE (the two a Mach-O can hold), plus ASCII only for the VA map."""
    a = name.encode()
    return a, name.encode("utf-16-le"), name.encode("utf-16-be")


def scanned_segments(img):
    """Every segment with a file-backed range (skips __PAGEZERO, which has none)."""
    return [s for s in img.segs if s[4]]


def find_string_va(img, name):
    """Every VA where name starts, searching EVERY file-backed segment.

    Searching only __TEXT was a real gap: this binary has no __cstring segment at
    all, and a name living in __DATA/__const would have been reported absent.
    """
    want = name.encode() + b"\x00"
    out = []
    for _n, vmaddr, _vsz, fileoff, filesize in scanned_segments(img):
        blob = img._mm[fileoff:fileoff + filesize]
        start = 0
        while True:
            i = blob.find(want, start)
            if i < 0:
                break
            out.append(vmaddr + i)
            start = i + 1
    return out


def find_string_any_encoding(img, name):
    """(name, segment, encoding) for ASCII / UTF-16LE / UTF-16BE across all segments."""
    found = []
    for _n, vmaddr, _vsz, fileoff, filesize in scanned_segments(img):
        blob = img._mm[fileoff:fileoff + filesize]
        for enc in ("ascii", "utf-16-le", "utf-16-be"):
            if name_in(blob, name, enc) is not None:
                found.append((_n, enc))
    return found


def imm_operands(ins):
    """Every immediate or absolute-address operand as an unsigned 32-bit."""
    vals = []
    for op in ins.operands:
        if op.type == X86_OP_IMM:
            vals.append(op.imm & 0xFFFFFFFF)
        elif op.type == X86_OP_MEM and op.mem.base in (0, X86_REG_EIP, X86_REG_RIP) \
                and op.mem.index == 0:
            vals.append(op.mem.disp & 0xFFFFFFFF)
    return vals


def scan_refs(img, va):
    """Linear sweep of __TEXT; every instruction whose operand equals va."""
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    text_lo, text_vsz = img.seg("__TEXT")[1], img.seg("__TEXT")[2]
    blob = img.read(text_lo, text_vsz)
    if not blob:
        return []
    pat = struct.pack("<I", va)
    hits = []
    for off in range(len(blob)):
        if blob[off:off + 4] != pat:
            continue
        for back in range(0, 16):
            start = off - back
            if start < 0:
                break
            try:
                it = md.disasm(blob[start:off + 8], text_lo + start, count=1)
            except Exception:
                continue
            ins = next(it, None)
            if ins is None:
                continue
            if ins.address + ins.size <= text_lo + off:
                continue
            if va in imm_operands(ins):
                hits.append(ins)
                break
    return hits


def direct_callers(img, fn_va):
    """A call rel32 landing on fn_va, reported with the function that contains it."""
    if fn_va is None:
        return []
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    text_lo, text_vsz = img.seg("__TEXT")[1], img.seg("__TEXT")[2]
    blob = img.read(text_lo, text_vsz)
    if not blob:
        return []
    # BYTE-ANCHORED, not a linear sweep. A linear `md.disasm` from the segment
    # start stops at the first undecodable byte -- on this image that is after 585
    # instructions (0x149a, i.e. 0.015% of __TEXT), which silently produced
    # "caller=none" for functions that have callers. Scan for `e8` instead and
    # keep the site only when the rel32 actually lands on the target.
    out = []
    for i in range(len(blob) - 5):
        if blob[i] != 0xE8:
            continue
        rel = struct.unpack("<i", blob[i + 1:i + 5])[0]
        site = text_lo + i
        if (site + 5 + rel) & 0xFFFFFFFF != fn_va:
            continue
        cf = uc.enclosing_function(img, site)
        if cf is not None and cf != fn_va:
            out.append((site, cf))
    return out


def describe_call_site(img, addr):
    """Classify a logged address and resolve the function and ITS direct caller.

    `fn` is the function enclosing `addr`; `caller` is the direct caller of that
    function (never the same number printed twice). A return address (addr-5 is a
    call) is reported as kind=return-site and the call target is named, so a
    loader can be labelled as such instead of being mistaken for a requester.
    """
    blob = img.read(img.seg("__TEXT")[1], img.seg("__TEXT")[2])
    text_lo = img.seg("__TEXT")[1]
    fn = uc.enclosing_function(img, addr)
    kind = "unvalidated"
    callee = None
    if addr - 5 >= text_lo:
        i = addr - 5 - text_lo
        if blob[i] == 0xE8:
            rel = struct.unpack("<i", blob[i + 1:i + 5])[0]
            callee = (addr + rel) & 0xFFFFFFFF
            kind = "return-site"
    if kind == "unvalidated" and addr >= text_lo:
        i = addr - text_lo
        if blob[i:i + 1] == b"\xe8" and i + 5 <= len(blob):
            kind = "call-site"
    # Name the case that actually carries meaning: a return address inside the
    # movie loader, i.e. someone asked LoadMovie and this is where it resumes.
    if kind == "return-site" and callee == LOADMOVIE_VA:
        kind = "return-site-into-loader"
    # ALL callers, not the first one: a two-caller function must not look like a
    # single fact.
    callers = []
    if fn is not None:
        callers = [cf for _site, cf in direct_callers(img, fn)]
    return {"kind": kind, "fn": fn, "callers": callers,
            "caller": callers[0] if callers else None, "callee": callee}


def main(argv=None):
    ap = argparse.ArgumentParser(description="Map movie-name string xrefs to functions")
    ap.add_argument("--bin", default=DEFAULT_BIN)
    ap.add_argument("--name", action="append", required=True, help="repeatable")
    ap.add_argument("--require-all", action="store_true")
    ap.add_argument("--caller-of", action="append", default=[], metavar="NAME=0xADDR",
                    help="resolve an already-logged request site: the enclosing "
                         "function of 0xADDR, reported as source=log NAME")
    args = ap.parse_args(argv)

    img = uc.Image(args.bin)
    names_with = names_total = 0
    missing = []
    for name in args.name:
        names_total += 1
        vas = find_string_va(img, name)
        found = False
        seen = set()
        for va in vas:
            for ins in scan_refs(img, va):
                fn = uc.enclosing_function(img, ins.address)
                callers = direct_callers(img, fn) if fn else []
                fn_s = ("0x%08x" % fn) if fn else "none"
                for cva, cfn in callers:
                    key = (fn, cfn)
                    if key in seen:
                        continue
                    seen.add(key)
                    print("name=%s va=0x%08x xref=0x%08x fn=%s caller=0x%08x"
                          % (name, va, ins.address, fn_s, cfn))
                if not callers:
                    print("name=%s va=0x%08x xref=0x%08x fn=%s caller=none"
                          % (name, va, ins.address, fn_s))
                found = True
        if not found:
            encs = find_string_any_encoding(img, name)
            enc_s = ",".join("%s:%s" % (s, e) for s, e in encs) if encs else "absent"
            print("name=%s va=%s xref=none fn=none caller=none encodings=%s"
                  % (name, ("0x%08x" % vas[0]) if vas else "none", enc_s))
            missing.append(name)
        else:
            names_with += 1

    # Request sites the runtime logs already named are resolved here, so the two
    # requester facts are tool-produced rather than transcribed into prose.
    for spec in args.caller_of:
        label, _, addr_s = spec.partition("=")
        try:
            addr = int(addr_s, 16)
        except ValueError:
            print("bad --caller-of %r" % spec, file=sys.stderr)
            continue
        info = describe_call_site(img, addr)
        if info["kind"] == "unvalidated":
            print("WARNING: --caller-of %s: 0x%08x is neither a call-site nor a "
                  "return-address boundary; treating it as an interior address"
                  % (label, addr), file=sys.stderr)
        cs = info["callers"]
        if not cs:
            caller_s = "unresolved"
        elif len(cs) == 1:
            caller_s = "0x%08x" % cs[0]
        else:
            caller_s = "%d callers: %s" % (len(cs), ",".join("0x%08x" % c for c in cs))
        print("name=%s xref=0x%08x kind=%s fn=%s caller=%s source=log"
              % (label, addr, info["kind"],
                 ("0x%08x" % info["fn"]) if info["fn"] else "none", caller_s))

    for name in missing:
        print("no xref for %s" % name, file=sys.stderr)
    print("SUMMARY names=%d with_xrefs=%d" % (names_total, names_with))
    if args.require_all and missing:
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())