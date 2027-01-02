#!/usr/bin/env python3
# UE3 727 Kismet walker, built from the engine's own FPropertyTag deserializer.
# Tag layout verified against XEntry_p.xxx export 6664/6665 (clean walks):
#   leading int32, then Name(FName 8) Type(FName 8) Size(int32) ArrayIndex(int32),
#   type-specific extra (Bool 1 / Byte 1 / Struct 8), then Size bytes of value.
# Struct-array elements embed their OWN tag stream, so OutputLinks -> Links -> LinkedOp
# is walked the same way at element level.
import struct
import sys
sys.path.insert(0, '/Users/ilyaashirov/Documents/bioshock-infinite-arm64/tools')
import dump_xxx_names as dx

EXTRA = {1: 1, 3: 1, 10: 8}


def u32(b, o):
    return struct.unpack('<i', b[o:o + 4])[0]


def tags(body, start=4, nt=None):
    o = start
    out = {}
    while o + 24 <= len(body):
        nidx = u32(body, o)
        if nidx == 0:
            break
        tidx = u32(body, o + 8)
        size = u32(body, o + 16)
        vo = o + 24 + EXTRA.get(tidx, 0)
        if size < 0 or vo + size > len(body):
            break
        _n = nt[nidx] if (nt and 0 <= nidx < len(nt)) else '?%d' % nidx
        out[_n] = (tidx, size, vo)
        o = vo + size
    return out


def main(path):
    data = open(path, 'rb').read()
    img = dx.reassemble(data)
    nt = dx.names(data)
    imports, exports = dx.export_tables(data, nt)

    def desc(i):
        if i <= 0:
            return 'import%d' % i
        e = exports[i - 1]
        return '%s [%s]' % (nt[e[1]], dx.class_name(e[0], imports, exports, nt))

    flows = [(i + 1, nt[e[1]], dx.class_name(e[0], imports, exports, nt))
             for i, e in enumerate(exports)
             if 'ScreenFlow' in dx.class_name(e[0], imports, exports, nt)]
    print('# UXScreenFlow-family exports: %d' % len(flows))

    events = [(i + 1, nt[e[1]]) for i, e in enumerate(exports)
              if nt[e[1]] in ('SeqEvent_LevelLoaded', 'SeqEvent_LevelStartup')]
    print('# level-event exports: %s' % [e[0] for e in events])

    for ei, enm in events:
        e = exports[ei - 1]
        body = img[e[3]:e[3] + e[2]]
        t = tags(body, 4, nt)
        oidx = 'OutputLinks' if 'OutputLinks' in t else None
        if oidx is None:
            print('EVENT[%d] %s NO_OUTPUTLINKS' % (ei, enm))
            continue
        _t, size, vo = t[oidx]
        count = u32(body, vo)
        print('EVENT[%d] %s OutputLinks=%d' % (ei, enm, count))
        base = vo + 4
        for k in range(min(count, 8)):
            el = body[base + k * (size // max(count, 1)):base + (k + 1) * (size // max(count, 1))]
            ep = tags(el, 4, nt)
            for pk, (pt, psz, pvo) in ep.items():
                if pk != 'LinkedOp':
                    continue
                tgt = u32(el, pvo)
                print('   link -> export %d %s' % (tgt, desc(tgt)))


if __name__ == '__main__':
    main(sys.argv[1])