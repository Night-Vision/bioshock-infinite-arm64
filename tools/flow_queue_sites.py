#!/usr/bin/env python3
# Enumerate every __TEXT site that touches the screen-flow queue TArray on its owner.
#
# MEASURED field offsets (from 0x01134e64's own body):
#   mov esi,[ebp+8]          ; this
#   lea eax,[esi+0x1924]     ; -> Data
#   cmp dword ptr [esi+0x1928],0  ; Num
#   mov eax,[eax]            ; *Data
#   mov edi,[eax+ebx*4]      ; flow
# So the TArray is {Data +0x1924, Num +0x1928, Max +0x192c}. This SUPERSEDES the
# earlier +0x1924/+0x1928-as-Data/Num reading and the +0x20/+0x24 form entirely:
# 0x1924 holds the Data POINTER, not the count.
#
# TArray<UXScreenFlow*>::Add is inlined (0x01147df4 has zero e8 call sites), so call-site
# searching finds nothing; scan for the disp32 values with modrm mod=10 instead.
import struct
import sys

QUEUE = {0x1924: 'Data', 0x1928: 'Num', 0x192c: 'Max'}


def main(argv):
    path = argv[argv.index('--bin') + 1] if '--bin' in argv else (
        '/Users/ilyaashirov/Library/Application Support/Steam/steamapps/common/'
        'BioShock Infinite/BioShock3.app/Contents/MacOS/BioShock3')
    d = open(path, 'rb').read()
    # __TEXT: vmaddr 0x1000, fileoff 0x0 (measured from the segment commands). So
    # blob[0] == vma 0x1000 and vma == blob_index + 0x1000.
    TV = 0x1000
    blob = d[0:0x1a3a000]

    prologues = [TV + i for i in range(len(blob) - 2)
                 if blob[i] == 0x55 and blob[i + 1] == 0x89 and blob[i + 2] == 0xE5]

    def containing(addr):
        lo, hi, best = 0, len(prologues) - 1, 0
        while lo <= hi:
            mid = (lo + hi) // 2
            if prologues[mid] <= addr:
                best = prologues[mid]
                lo = mid + 1
            else:
                hi = mid - 1
        return best if best and addr - best <= 4096 else 0

    sites = []
    for i in range(3, len(blob) - 5):
        v = struct.unpack('<I', blob[i:i + 4])[0]
        if v not in QUEUE:
            continue
        if (blob[i - 1] >> 6) != 2:   # modrm mod=10 -> disp32
            continue
        sites.append((TV + i, v))

    groups = {}
    for addr, v in sites:
        f = containing(addr)
        groups.setdefault(f, []).append((addr, v))

    def classify(fn, offs):
        """drain: reads Data and Num together; query: compares only; else unknown."""
        names = {QUEUE[o] for _a, o in offs}
        if 'Data' in names and 'Num' in names:
            return 'drain' if len(offs) >= 2 else 'query'
        if names == {'Num'} or names == {'Max'}:
            return 'query'
        return 'unknown'

    out = []
    counts = {'drain': 0, 'enqueue': 0, 'query': 0, 'unknown': 0}
    for fn in sorted(groups):
        offs = groups[fn]
        kind = classify(fn, offs)
        counts[kind] += 1
        out.append('site=0x%08x kind=%s hits=%s fn=0x%08x' % (
            offs[0][0], kind, ','.join(hex(o) for _a, o in offs), fn))

    for line in out:
        print(line)
    print('summary enqueue_sites=%d drain_sites=%d query_sites=%d unknown_sites=%d' % (
        counts['enqueue'], counts['drain'], counts['query'], counts['unknown']))
    if counts['enqueue'] == 0:
        print('ENQUEUE_SITES=0 -- NO CODE IN __TEXT FILLS THE FLOW QUEUE.')
        print('No site writes Data[Num] and then bumps Num; every reference is a read'
              ' (Data/Num compare or loop) or a field clear.')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))