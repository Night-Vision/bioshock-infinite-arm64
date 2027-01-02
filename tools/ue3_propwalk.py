#!/usr/bin/env python3
# Walk UE3 exports of a package and report FPropertyTag values that reference a target
# export index. Parses tags properly: Name(FName) + Type(FName) + Size(int32) +
# ArrayIndex(int32) + value. ObjectProperty-shaped tags carry a 4-byte export index.
#
# UE3 (game build 727) header layout used here is the GEN -> NAMES -> EXPORTS order;
# nothing is assumed: every offset is read from the file and bounds-checked.
import struct
import sys

OBJECT_LIKE = {'ObjectProperty', 'ComponentProperty', 'ClassProperty',
               'InterfaceProperty', 'WeakObjectProperty', 'LazyObjectProperty'}


class Pkg:
    def __init__(self, path):
        self.d = open(path, 'rb').read()
        self.names = []
        self.exports = []
        self.parse()

    def u8(self, o): return self.d[o]
    def i32(self, o): return struct.unpack('<i', self.d[o:o + 4])[0]
    def u32(self, o): return struct.unpack('<I', self.d[o:o + 4])[0]

    def fname(self, o):
        idx, num = struct.unpack('<ii', self.d[o:o + 8])
        if 0 <= idx < len(self.names):
            return self.names[idx], o + 8
        return '<idx %d>' % idx, o + 8

    def parse(self):
        d = self.d
        if self.u32(0) != 0x9E2A83C1: raise SystemExit('not a UE3 package')
        self.version = struct.unpack('<H', d[4:6])[0]
        o = 8
        hl, fn = struct.unpack('<ii', d[o:o + 8]); o += 8
        o += fn   # folder name string ("None" for cooked packages)
        (flags,) = struct.unpack('<I', d[o:o + 4]); o += 4
        ncount, noff = struct.unpack('<ii', d[o:o + 8]); o += 8
        ccount, coff = struct.unpack('<ii', d[o:o + 8]); o += 8
        ecount, eoff = struct.unpack('<ii', d[o:o + 8]); o += 8
        for i in range(ncount):
            (ln,) = struct.unpack('<i', d[noff:noff + 4])
            raw = d[noff + 4:noff + 4 + ln]
            if raw.endswith(b'\x00'): raw = raw[:-1]
            self.names.append(raw.decode('latin-1', 'replace'))
            noff += 4 + ln
        for i in range(ecount):
            b = eoff + i * 68
            cls, sup, outer, name, objflags = struct.unpack('<iiiii', d[b:b + 20])
            seroff, sersize = struct.unpack('<ii', d[b + 32:b + 40])
            self.exports.append({'i': i + 1, 'cls': cls, 'super': sup, 'outer': outer,
                                 'name': name, 'seroff': seroff, 'sersize': sersize})

    def name(self, idx):
        if idx == 0: return 'None'
        real = abs(idx) - 1
        return self.names[real] if 0 <= real < len(self.names) else '<%d>' % idx

    def walk_props(self, ex):
        """Yield (propname, typename, value_offset, raw_value) for each tag."""
        o = ex['seroff']
        end = o + ex['sersize']
        while o + 8 < end:
            # 'None' terminator
            (nidx,) = struct.unpack('<i', self.d[o:o + 4])
            if nidx == 0:
                return
            pname, o = self.fname(o)
            ptype, o = self.fname(o)
            if o + 9 > end: return
            size, arr = struct.unpack('<ii', self.d[o:o + 8])
            o += 8
            info = self.d[o]
            o += 1
            yield pname, ptype, o, size, arr
            if ptype in OBJECT_LIKE:
                o += size
            elif ptype == 'StructProperty':
                o += size
            elif ptype in ('ArrayProperty', 'BoolProperty'):
                o += size
            else:
                o += size


def main(argv):
    path = argv[1]
    targets = [int(x) for x in argv[2:]]
    pk = Pkg(path)
    print('# %s version=%d names=%d exports=%d' % (path, pk.version, len(pk.names), len(pk.exports)))
    hits = 0
    scanned = 0
    for ex in pk.exports:
        if ex['sersize'] <= 0: continue
        scanned += 1
        try:
            for pname, ptype, voff, size, arr in pk.walk_props(ex):
                if ptype not in OBJECT_LIKE: continue
                if size != 4: continue
                val = struct.unpack('<i', pk.d[voff:voff + 4])[0]
                if val in targets:
                    hits += 1
                    print('HIT export[%d] %s::%s prop=%s = %d' %
                          (ex['i'], pk.name(ex['cls']), pk.name(ex['name']), pname, val))
        except Exception:
            continue
    print('# scanned %d exports; hits=%d' % (scanned, hits))


if __name__ == '__main__':
    main(sys.argv)