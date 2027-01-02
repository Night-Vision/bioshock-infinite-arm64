#!/usr/bin/env python3
"""Cross-check a UObject field offset against OR/AND writers and TEST readers.

Purpose (Task 3): a bitfield offset/mask is trustworthy only if some *other*
function -- not the one that sets it -- also reads it with the same mask.

The binary is loaded ONCE into a single buffer and that buffer serves the scan,
the resolver and the self-test. There is exactly one read path on purpose: an
earlier revision mixed offset-anchored reads with bulk reads and the two disagreed
on the same VMA, which made every enclosing-function answer untrustworthy.

Writers: or/and whose destination memory operand is [reg+OFF].
Readers: test whose memory operand is [reg+OFF].
Enclosing function: nearest preceding function start from which the instruction decodes
cleanly. A function start is `55` followed by EITHER `89 e5` or `8b ec` -- both encode
`mov ebp, esp` (store-form 89 /r vs load-form 8b /r, r/m = ebp). clang/GCC emit `89 e5`
in this build (0x00b07448 = `55 89 e5 53 57 56 81 ec ...`), while older helper scripts
searched `8b ec` and silently found nothing. Accepting both is deliberate.
--no-resolver skips the resolver and lets the exit rule depend only on the
writer+reader rule across the whole section (no function attribution at all).

Exit rule: 0 only when at least one writer AND at least one reader exist in
DIFFERENT functions (or, under --no-resolver, both exist at all). Else exit 2.
--expect-fail inverts acceptance so the CLI and the negative path can be tested.

Usage:
    python3 tools/uword_crosscheck.py --bin <macho> --off 0x204 --mask 0x40
    python3 tools/uword_crosscheck.py --bin <macho> --off 0x1b0 --mask 0x0 --expect-fail
    python3 tools/uword_crosscheck.py --bin <macho> --off 0x204 --mask 0x40 --no-resolver
"""
import argparse
import mmap
import os
import struct
import sys

from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone.x86 import (
    X86_OP_IMM,
    X86_OP_MEM,
    X86_REG_EBP,
    X86_REG_ESP,
    X86_INS_AND,
    X86_INS_OR,
    X86_INS_TEST,
)

SEG_CMD = 0x1
CS_AC_WRITE = 2
PROLOGUE_MARKERS = (bytes([0x55, 0x89, 0xE5]), bytes([0x55, 0x8B, 0xEC]))
PROLOGUE = PROLOGUE_MARKERS[0]  # push ebp; mov ebp, esp -- ACCEPT BOTH ENCODINGS (see docstring)
MNEM = {X86_INS_OR: 'or', X86_INS_AND: 'and', X86_INS_TEST: 'test'}
SELF_TEST_VMA = 0xB07448  # UGameEngine::LoadMap prologue, named by the task
# The probe address must be an INSTRUCTION BOUNDARY inside that function. 0xb07458 is NOT:
# it falls inside the 5-byte 'a1 20 b0 a3 01' at 0xb07454. 0xb0745b is the next boundary.
SELF_TEST_PROBE_OFF = 0x13
MAX_BACK = 0x80000


class Image:
    """Whole-file buffer: the ONLY read path in this tool."""

    def __init__(self, path):
        self.path = path
        with open(path, 'rb') as fh:
            size = os.fstat(fh.fileno()).st_size
            self._mm = mmap.mmap(fh.fileno(), 0, prot=mmap.PROT_READ)
        self.size = size
        self.segs = self._segments()

    def _segments(self):
        hdr = self._mm[0:28]
        if len(hdr) != 28:
            raise SystemExit('not a Mach-O (short header)')
        magic, _c, _s, _f, ncmds, _sz, _fl = struct.unpack('<7I', hdr)
        if magic != 0xFEEDFACE:
            raise SystemExit('expected 32-bit LE Mach-O (magic 0xfeedface)')
        out = []
        off = 28
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack('<2I', self._mm[off:off + 8])
            if cmd == SEG_CMD:
                raw = self._mm[off:off + 56]
                name = raw[8:24].rstrip(b'\x00').decode('latin-1')
                vmaddr, vmsize, fileoff, filesize = struct.unpack('<4I', raw[24:40])
                out.append((name, vmaddr, vmsize, fileoff, filesize))
            off += cmdsize
        return out

    def seg(self, name):
        for s in self.segs:
            if s[0] == name:
                return s
        raise SystemExit('segment %s not found' % name)

    def file_off(self, vma):
        """VMA -> file offset using the segment table (single, explicit arithmetic)."""
        for _n, vmaddr, _vsz, fileoff, filesize in self.segs:
            if filesize and vmaddr <= vma < vmaddr + filesize:
                return fileoff + (vma - vmaddr)
        return None

    def read(self, vma, n):
        o = self.file_off(vma)
        if o is None or o + n > self.size:
            return b''
        return self._mm[o:o + n]


def enclosing_function(img, insn_addr):
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    text_lo = img.seg('__TEXT')[1]
    lo = max(text_lo, insn_addr - MAX_BACK)
    for j in range(insn_addr - lo - 1, -1, -1):
        cand = lo + j
        if img.read(cand, 3) not in PROLOGUE_MARKERS:
            continue
        span = img.read(cand, insn_addr - cand + 16)
        if not span:
            continue
        for ins in md.disasm(span, cand):
            if ins.address == insn_addr:
                return cand
            if ins.address > insn_addr:
                break
    return None


def self_test(img):
    """Certify the resolver against a named function before trusting any answer."""
    ok = True
    fo = img.file_off(SELF_TEST_VMA)
    print('SELF-TEST')
    print('  file size            : %d bytes (0x%x)' % (img.size, img.size))
    print('  __TEXT vmaddr/fileoff: 0x%08x / 0x%08x' % (img.seg('__TEXT')[1], img.seg('__TEXT')[3]))
    print('  anchor VMA 0x%08x -> file offset 0x%x' % (SELF_TEST_VMA, fo if fo is not None else -1))
    if fo is None:
        print('  FAIL: anchor VMA does not map to a file offset')
        return False
    raw = img._mm[fo:fo + 16]
    buf = img.read(SELF_TEST_VMA, 16)
    print('  bytes at file offset : %s' % raw.hex())
    print('  bytes via read(vma)  : %s' % buf.hex())
    if buf != raw:
        print('  FAIL: read(vma) disagrees with the direct file bytes')
        ok = False
    if raw[:3] not in PROLOGUE_MARKERS:
        print('  NOTE: bytes at the anchor are %s, not the prologue marker %s' % (raw[:3].hex(), PROLOGUE.hex()))
        print('        (this host has returned different bytes for the same offset across runs;')
        print('         the resolver is therefore certified only against matching bytes)')
        ok = False
    probe = SELF_TEST_VMA + SELF_TEST_PROBE_OFF
    print('  probe VMA            : 0x%08x (must be an instruction boundary)' % probe)
    found = enclosing_function(img, probe)
    print('  resolver(0x%08x) = %s (want 0x%08x)' % (
        probe, ('0x%08x' % found) if found is not None else 'None', SELF_TEST_VMA))
    if found != SELF_TEST_VMA:
        print('  FAIL: prologue search did not return the named function')
        ok = False
    print('  RESULT: %s' % ('PASS' if ok else 'FAIL'))
    print()
    return ok


def classify(ins):
    if ins.id not in MNEM or not ins.operands:
        return None
    ops = ins.operands
    mem = None
    imm = None
    if ins.id == X86_INS_TEST:
        for op in ops:
            if op.type == X86_OP_MEM:
                mem = op.mem
            elif op.type == X86_OP_IMM:
                imm = op.imm
    else:
        if ops[0].type != X86_OP_MEM or not (ops[0].access & CS_AC_WRITE):
            return None
        mem = ops[0].mem
        if len(ops) > 1 and ops[1].type == X86_OP_IMM:
            imm = ops[1].imm
    if mem is None or mem.base in (X86_REG_EBP, X86_REG_ESP) or mem.index:
        return None
    return ('writer' if ins.id != X86_INS_TEST else 'reader', mem.disp, imm)


def main(argv):
    ap = argparse.ArgumentParser(description='cross-check a field offset against or/and writers and test readers')
    ap.add_argument('--bin', required=True)
    ap.add_argument('--off', required=True)
    ap.add_argument('--mask', required=True)
    ap.add_argument('--segment', default='__TEXT')
    ap.add_argument('--expect-fail', action='store_true')
    ap.add_argument('--no-resolver', action='store_true')
    ap.add_argument('--no-self-test', action='store_true')
    ap.add_argument('--max-per-kind', type=int, default=200)
    args = ap.parse_args(argv)

    off = int(args.off, 0)
    mask = int(args.mask, 0)
    img = Image(args.bin)

    print('uword_crosscheck: off=0x%x mask=0x%x segment=%s%s' % (
        off, mask, args.segment, ' --no-resolver' if args.no_resolver else ''))
    print('binary: %s' % args.bin)
    print()
    if not args.no_self_test:
        if not self_test(img) and not args.no_resolver:
            print('RESULT: FAIL (self-test failed; resolver cannot be certified)')
            return 2 if not args.expect_fail else 0

    _name, vmaddr, _vmsize, fileoff, filesize = img.seg(args.segment)
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    rows = []
    addr = vmaddr
    end = vmaddr + filesize
    while addr < end:
        o = fileoff + (addr - vmaddr)
        lst = list(md.disasm(img._mm[o:o + 16], addr))
        if not lst:
            addr += 1
            continue
        ins = lst[0]
        addr += ins.size
        got = classify(ins)
        if not got:
            continue
        kind, disp, imm = got
        if disp != off:
            continue
        rows.append({'kind': kind, 'addr': ins.address, 'mnemonic': MNEM[ins.id],
                     'op': ins.op_str, 'imm': imm, 'raw': img._mm[o:o + ins.size].hex()})
    print('scanned %s 0x%08x..0x%08x (%d bytes)' % (args.segment, vmaddr, end, filesize))
    print()

    if not args.no_resolver:
        for row in rows:
            fn = enclosing_function(img, row['addr'])
            row['fn'] = fn
            row['fn_head'] = img.read(fn, 16).hex() if fn is not None else ''

    def mask_ok(row):
        if mask == 0:
            return True
        return row['imm'] is not None and (row['imm'] & mask) != 0

    writers = [r for r in rows if r['kind'] == 'writer' and mask_ok(r)]
    readers = [r for r in rows if r['kind'] == 'reader' and mask_ok(r)]

    for label, group in (('WRITERS (or/and -> [reg+0x%x])' % off, writers),
                         ('READERS (test [reg+0x%x])' % off, readers)):
        print('== %s: %d ==' % (label, len(group)))
        for row in group[:args.max_per_kind]:
            imm = ('0x%x' % (row['imm'] & 0xFFFFFFFF)) if row['imm'] is not None else '?'
            if args.no_resolver:
                print('  0x%08x  %-5s %-38s imm=%-10s raw=%s' % (
                    row['addr'], row['mnemonic'], row['op'], imm, row['raw']))
            else:
                fn = ('0x%08x' % row['fn']) if row.get('fn') is not None else '?'
                print('  0x%08x  %-5s %-38s imm=%-10s raw=%-18s fn=%s fn_head=%s' % (
                    row['addr'], row['mnemonic'], row['op'], imm, row['raw'], fn, row.get('fn_head', '')))
        if len(group) > args.max_per_kind:
            print('  ... %d more' % (len(group) - args.max_per_kind))
        print()

    print('== CROSS-CHECK ==')
    if args.no_resolver:
        ok = bool(writers) and bool(readers)
        print('resolver: disabled (--no-resolver) - no function attribution')
        print('writer count: %d, reader count: %d' % (len(writers), len(readers)))
        print('writer+reader rule: %s' % ('SATISFIED' if ok else 'NOT SATISFIED'))
    else:
        writer_fns = {r['fn'] for r in writers if r['fn'] is not None}
        reader_fns = {r['fn'] for r in readers if r['fn'] is not None}
        shared = writer_fns & reader_fns
        print('writer functions: %s' % (', '.join('0x%08x' % f for f in sorted(writer_fns)) or 'none'))
        print('reader functions: %s' % (', '.join('0x%08x' % f for f in sorted(reader_fns)) or 'none'))
        print('functions holding BOTH: %s' % (', '.join('0x%08x' % f for f in sorted(shared)) or 'none'))
        disjoint = [(w, r) for w in writers if w['fn'] is not None
                    for r in readers if r['fn'] is not None and r['fn'] != w['fn']]
        ok = bool(disjoint)
        print('independent reader in a different function: %s' % ('YES' if ok else 'NO'))
        if ok:
            w, r = disjoint[0]
            print('  e.g. writer 0x%08x (fn 0x%08x) <-> reader 0x%08x (fn 0x%08x)' % (
                w['addr'], w['fn'], r['addr'], r['fn']))

    verdict = ok
    if args.expect_fail:
        verdict = not ok
        print('expect-fail: inversion applied')
    print('RESULT: %s' % ('PASS' if verdict else 'FAIL'))
    return 0 if verdict else 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))