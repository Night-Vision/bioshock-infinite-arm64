#!/usr/bin/env python3
"""Read-only UE3 .xxx name dumper (stdlib). Header bytes CHT[0:0x30]:
c1 83 2a 9e d7 02 4b 00 67 01 00 00 e4 19 00 00 05 00 00 00
4e 6f 6e 65 00 09 00 88 02 5d 00 00 00 00 37 01 00 = tag
9E2A83C1 | version 004B02D7 (UE3=727/lic=75) | BSI word 0x167 |
HeadersSize 0x19E4 | FString "None" | flags 0x2880009 | names 93@0x137.
Chunk header at 0x167: tag, blocksize 0x20000, (c,u) totals, (c,u) blocks,
block data. Names: [u32 len][ASCII+NUL][u64 flags]. Compression 2=LZO1X,
1=zlib, 0=raw; else print flags/bytes and stop. Never guess.

Exports: 48-byte records. [i32 class][i32][i32][u32 name][i32][i32][u32][u32]
[u32 serial size][u32 serial offset][u32][u32]; class<0 = -(import index+1).
Imports: 28-byte records [u32 package][u32][u32 class][u32][i32 outer][u32
object name][u32]. Record boundaries are confirmed by serial offset equality:
offset[i+1] == offset[i] + size[i] (only strides 48 and 76 occur).
--imports prints every import as ClassPackage.<index-2 name>.Object.
--defaults prints menu-class exports, their serial (DefaultProperties) bytes
and a token/hex window scan. --props decodes that serial: leading u32,
then tagged properties of [name FName][type FName][size][arrayIndex][value];
FNames here are u32 index + u32 instance. Arrays carry a u32 inner count.
Fully compressed packages (marker 0x20000, e.g. XCore.xxx/GFxUI.xxx) hold
tag, marker, total-compressed, total-uncompressed, (comp,ucomp) block pairs,
then the blocks; they are reassembled in memory and reuse these parsers.
Block codec: zlib magic -> zlib, otherwise LZO1X; unknown -> header words,
stop.
--scan <substr> reassembles the image (chunk-compressed or fully compressed)
and prints printable runs >=6 chars containing the substring, with 32 bytes
of printable-or-dot context on each side."""
import collections, os, re, struct, sys, zlib
TAG = 0x9E2A83C1
GD = os.environ.get("BSI_GAMEDATA", "/Users/ilyaashirov/Library/Application Support/Steam/steamapps/common/BioShock Infinite/BioShock3.app/Contents/GameData/XGame/CookedPCConsole_FR")
def u32(data, offset):
    if offset < 0 or offset + 4 > len(data): raise ValueError("short read 0x%x" % offset)
    return struct.unpack_from("<I", data, offset)[0]
def bad(data, offset, why):
    print("ERROR %s @0x%x: %s" % (why, offset, data[offset:offset + 32].hex()), file=sys.stderr)
    raise SystemExit(2)
def lzo(src, want):
    """LZO1X decompressor ported from MiniLZO's state machine (lzo1x_decompress_safe).

    State 0 expects a literal run; state 4 follows a literal run; state 1..3 is
    the trailing-literal count from the previous match. The previous decoder
    used tail truthiness and ignored state 4, which silently corrupted ~44% of
    the cooked packages (verified byte-for-byte against liblzo2).
    """
    out, ip, state = bytearray(), 0, 0
    def literal(count):
        nonlocal ip
        out.extend(src[ip:ip + count]); ip += count
    def match_next(trailing):
        nonlocal state
        state = trailing; literal(trailing)
    if src[0] == 16: raise ValueError("LZOv1 stream unsupported")
    if src[0] > 17:
        ip = 1; token = src[0] - 17
        if token < 4: match_next(token)
        else: literal(token); state = 4
    while True:
        token = src[ip]; ip += 1
        if token < 16:
            if state == 0:
                if token == 0:
                    extra = 0
                    while src[ip] == 0: extra += 255; ip += 1
                    token += extra + 15 + src[ip]; ip += 1
                literal(token + 3); state = 4; continue
            if state != 4:                                  # M2, short match
                trailing = token & 3
                pos = len(out) - 1 - (token >> 2) - (src[ip] << 2); ip += 1
                if pos < 0: bad(src, ip, "M2 lookbehind")
                out.extend(out[pos:pos + 2]); match_next(trailing); continue
            trailing = token & 3                            # M2, far match
            token = 3
            pos = len(out) - 0x801 - (token >> 2) - (src[ip] << 2); ip += 1
        elif token >= 64:                                   # M1
            trailing = token & 3
            pos = len(out) - 1 - ((token >> 2) & 7) - (src[ip] << 3); ip += 1
            token = (token >> 5) + 1
        elif token >= 32:                                   # M3
            token = (token & 31) + 2
            if token == 2:
                extra = 0
                while src[ip] == 0: extra += 255; ip += 1
                token += extra + 31 + src[ip]; ip += 1
            pos = len(out) - 1
            value = src[ip] | src[ip + 1] << 8; ip += 2
            pos -= value >> 2; trailing = value & 3
        else:                                               # M4
            pos = len(out) - ((token & 8) << 11)
            token = (token & 7) + 2
            if token == 2:
                extra = 0
                while src[ip] == 0: extra += 255; ip += 1
                token += extra + 7 + src[ip]; ip += 1
            value = src[ip] | src[ip + 1] << 8; ip += 2
            pos -= value >> 2; trailing = value & 3
            if pos == len(out): break                       # end marker
            pos -= 0x4000
        if pos < 0: bad(src, ip, "match lookbehind")
        end = len(out) + token
        while len(out) < end:
            out.append(out[pos]); pos += 1
        match_next(trailing)
    if want and len(out) != want: raise ValueError("lzo size %d != %d" % (len(out), want))
    return bytes(out)
def summary(data):
    if u32(data, 0) != TAG: bad(data, 0, "bad UE3 tag")
    version = u32(data, 4); engine, licensee = version & 0xFFFF, version >> 16
    if version in (TAG, 0x20000): bad(data, 4, "fully compressed header 0x%x" % version)
    offset = 8
    if licensee >= 66: offset += 4            # BioShock Infinite extra word
    if engine >= 249: headers = u32(data, offset); offset += 4
    else: headers = 0
    if engine >= 269:
        length = u32(data, offset)
        group = data[offset + 4:offset + 4 + length - 1]; offset += 4 + length
    else: group = b''
    flags = u32(data, offset); offset += 4
    name_count, name_offset = u32(data, offset), u32(data, offset + 4); offset += 8
    export_count, export_offset, import_count, import_offset = struct.unpack_from("<4I", data, offset); offset += 16
    if engine >= 415: offset += 4            # DependsOffset
    if licensee == 75: offset += 4           # BIOSHOCK3 read_unk38
    offset += 16                             # Guid
    generations = u32(data, offset); offset += 4 + generations * 12
    if engine >= 245: offset += 4            # EngineVersion
    if engine >= 277: offset += 4            # CookerVersion
    compression, count, chunks = 0, 0, []
    if engine >= 334:
        compression, count = u32(data, offset), u32(data, offset + 4); offset += 8
        chunks = [struct.unpack_from("<4I", data, offset + 16 * i) for i in range(count)]
    print("UE3=%d lic=%d flags=0x%x names=%d@0x%x exports=%d@0x%x imports=%d@0x%x comp=0x%x chunks=%d" %
          (engine, licensee, flags, name_count, name_offset, export_count, export_offset,
           import_count, import_offset, compression, count), file=sys.stderr)
    return (name_count, name_offset, export_count, export_offset, import_count,
            import_offset, compression, chunks)
_STREAM_CACHE = {}   # one decompressed stream at a time; keyed by id(data)

def unpacked(data, offset, compression, chunks):
    """Map a header offset into the decompressed stream (shared by all tables).

    Tables can cross chunk boundaries (big map packages have 171 chunks), so
    stitch every chunk once per file instead of returning only the chunk that
    contains the first byte of a table.
    """
    if not chunks: return data[offset:], offset
    cached = _STREAM_CACHE.get(id(data))
    if cached is None or cached[0] is not data:
        _STREAM_CACHE.clear()
        stream, base = bytearray(), None
        for uncomp_offset, uncomp_size, comp_offset, _comp_size in sorted(chunks):
            if base is None: base = uncomp_offset
            if uncomp_offset != base + len(stream):
                bad(data, comp_offset, "non-contiguous chunk 0x%x" % uncomp_offset)
            pos = comp_offset + 4
            blocksize, total, _ = struct.unpack_from("<3I", data, pos); pos += 12
            if u32(data, comp_offset) != TAG or blocksize != 0x20000:
                bad(data, comp_offset, "bad chunk header blocksize=0x%x" % blocksize)
            blocks, seen = [], 0
            while seen < total:
                compressed, uncompressed = struct.unpack_from("<2I", data, pos); pos += 8
                blocks.append((compressed, uncompressed)); seen += compressed
            for compressed, uncompressed in blocks:
                raw = data[pos:pos + compressed]; pos += compressed
                if compression == 1: stream += zlib.decompress(raw)
                elif compression == 2: stream += lzo(raw, uncompressed)
                elif compression == 0: stream += raw
                else: bad(data, comp_offset, "unknown compression 0x%x" % compression)
            if len(stream) != uncomp_offset - base + uncomp_size:
                bad(data, comp_offset, "size %d != %d" % (len(stream), uncomp_size))
        cached = (data, bytes(stream), base)
        _STREAM_CACHE[id(data)] = cached
    _, stream, base = cached
    if offset < base or offset > base + len(stream):
        bad(data, offset, "table offset outside chunks")
    return stream[offset - base:], offset

def decompress_container(data):
    """Fully compressed container -> flat UE3 image, parsed by the same tables."""
    tag, marker, total_comp, total_uncomp = struct.unpack_from('<4I', data, 0)
    header = len(data) - total_comp
    if tag != TAG or marker not in (TAG, 0x20000) or header < 16 or (header - 16) % 8:
        bad(data, 0, "bad fully compressed container header")
    blocks = [struct.unpack_from('<II', data, 16 + 8 * i) for i in range((header - 16) // 8)]
    words = "tag=0x%x marker=0x%x comp=%d uncomp=%d blocks=%s" % (
        tag, marker, total_comp, total_uncomp, blocks)

    def stop(why):
        print("ERROR %s: %s" % (why, words), file=sys.stderr)
        raise SystemExit(2)

    if sum(comp for comp, _ in blocks) != total_comp or \
       sum(uncomp for _, uncomp in blocks) != total_uncomp:
        stop("container block table mismatch")
    image, pos = bytearray(), header
    for index, (comp, uncomp) in enumerate(blocks):
        raw = data[pos:pos + comp]; pos += comp
        if len(raw) != comp: stop("short block %d" % index)
        zlib_magic = len(raw) >= 2 and (raw[0] & 15) == 8 and ((raw[0] << 8) | raw[1]) % 31 == 0
        try:
            part = zlib.decompress(raw) if zlib_magic else lzo(raw, uncomp)
        except BaseException as exc:
            stop("block %d codec failed (%s)" % (index, exc))
        if len(part) != uncomp:
            stop("block %d size %d != %d" % (index, len(part), uncomp))
        image += part
    if len(image) != total_uncomp or u32(image, 0) != TAG or u32(image, 4) in (TAG, 0x20000):
        stop("reassembled image is not a UE3 package")
    return bytes(image)

def read_package(path):
    """Read a package: raw for normal files, flat image for fully compressed ones."""
    data = open(path, 'rb').read()
    if len(data) >= 8 and u32(data, 0) == TAG and u32(data, 4) in (TAG, 0x20000):
        return decompress_container(data)
    return data

def reassemble(data):
    """Flat package image: raw, stitched compressed chunks, or full container."""
    if len(data) >= 8 and u32(data, 0) == TAG and u32(data, 4) in (TAG, 0x20000):
        return decompress_container(data)
    if u32(data, 0) != TAG: bad(data, 0, "bad UE3 tag")
    _, _, _, _, _, _, compression, chunks = summary(data)
    if not chunks: return data
    source, base = unpacked(data, min(chunk[0] for chunk in chunks), compression, chunks)
    return data[:base] + source

def scan_strings(image, needle):
    """Yield (offset, verbatim text) for printable runs >=6 chars containing needle."""
    token = needle.encode('ascii', 'ignore').lower()
    for match in re.finditer(rb'[ -~]{6,}', image):
        if token and token in match.group().lower():
            yield match.start(), match.group().decode('ascii')

def report_scan(path, needle):
    """Print every matching run with 32 bytes of printable-or-dot context each side."""
    image = reassemble(open(path, 'rb').read())
    print("FILE=%s bytes=%d needle=%s" % (os.path.basename(path), len(image), needle))
    count = 0
    for offset, text in scan_strings(image, needle):
        count += 1
        end = offset + len(text)
        window = image[max(0, offset - 32):min(len(image), end + 32)]
        print("  @0x%08x len=%d %s" % (offset, len(text), text))
        print("    |%s|" % ''.join(chr(b) if 32 <= b < 127 else '.' for b in window))
    print("HITS=%d" % count)

def names(data):
    count, offset, *_tail = summary(data)
    compression, chunks = _tail[-2:]
    source, base = unpacked(data, offset, compression, chunks)
    result, pos = [], 0
    for index in range(count):
        if pos + 12 > len(source): bad(data, base + pos, "truncated name %d" % index)
        length = u32(source, pos)
        if not 0 < length <= 8192 or pos + length + 8 > len(source):
            bad(data, base + pos, "bad length %d at name %d" % (length, index))
        raw = source[pos + 4:pos + 4 + length - 1]
        if any(byte < 32 or byte > 126 for byte in raw):
            bad(data, base + pos, "non-ASCII name %d" % index)
        result.append(raw.decode('ascii')); pos += length + 12   # u64 flags
    return result

def export_tables(data, name_table):
    """Return (imports as 7-u32 tuples, export records as 5-tuples).

    Export record = (class, name-index, serial-size, serial-offset, outer).
    Outer is a positive export index or a negative import index, and lets us
    name the Package.Object that a SwfMovie export resolves to.
    """
    (name_count, _, export_count, export_offset, import_count, import_offset,
     compression, chunks) = summary(data)
    source, _base = unpacked(data, import_offset, compression, chunks)
    imports = [struct.unpack_from("<7I", source, 28 * i) for i in range(import_count)]
    source, base = unpacked(data, export_offset, compression, chunks)
    exports, pos, previous = [], 0, None
    while len(exports) < export_count and pos + 48 <= len(source):
        cls = struct.unpack_from("<i", source, pos)[0]
        name_index = u32(source, pos + 12)
        outer = struct.unpack_from("<i", source, pos + 8)[0]
        size, serial = struct.unpack_from("<II", source, pos + 32)
        valid = (-import_count <= cls < export_count and 0 <= name_index < name_count
                 and serial >= export_offset and size < 0x1000000
                 and (previous is None or serial == previous[0] + previous[1]))
        if valid:
            exports.append((cls, name_index, size, serial, outer))
            previous = (serial, size); pos += 48
        else:
            pos += 4
    if len(exports) != export_count:
        bad(data, base + pos, "only %d/%d exports" % (len(exports), export_count))
    return imports, exports

def class_name(cls, imports, exports, name_table):
    """Class name of an export/import package index (negative = import)."""
    if cls < 0: return name_table[imports[-cls - 1][5]]
    return name_table[exports[cls][1]]

def outer_name(outer, imports, exports, name_table):
    """Name of an object's outer package index (0 = None, negative = import)."""
    if outer == 0: return 'None'
    if outer < 0: return name_table[imports[-outer - 1][5]]
    if outer < len(exports): return name_table[exports[outer][1]]
    return '<outer %d>' % outer

def print_imports(imports, name_table, exports):
    """Print all imports as ClassPackage.<index-2 name>.Object with their index.

    The three name indices are printed verbatim; in this flavour index 2 is a
    class name ('Class', 'SwfMovie', ...), not a package, and index 4 is the
    signed outer package index resolved through the same tables.
    """
    print("IMPORTS=%d (28-byte records, ClassPackage.<index2>.Object)" % len(imports))
    for index, record in enumerate(imports):
        first, second, obj = (name_table[record[i]] for i in (0, 2, 5))
        outer = struct.unpack('<i', struct.pack('<I', record[4]))[0]
        print("import[%03d] %s.%s.%s  names=0x%x/0x%x/0x%x outer=%d(%s)" %
              (index, first, second, obj, record[0], record[2], record[5],
               outer, outer_name(outer, imports, exports, name_table)))

def report_exports(path):
    data = read_package(path)
    name_table = names(data)
    imports, exports = export_tables(data, name_table)
    package = os.path.basename(path).split('.')[0]

    def class_of(cls): return class_name(cls, imports, exports, name_table)

    rows = [(class_of(cls), name_table[index]) for cls, index, _size, _serial, _outer in exports]
    for cls, name in rows:
        if cls == 'Package': package = name
    rows = [(package, cls, name) for cls, name in rows]
    print("PACKAGE=%s exports=%d imports=%d" % (package, len(exports), len(imports)))
    print("CLASS DISTRIBUTION:")
    for cls, count in collections.Counter(row[1] for row in rows).most_common():
        print("  %-55s %d" % (cls, count))
    print("MOVIE-LIKE EXPORTS:")
    for package_name, cls, name in rows:
        if cls in ('SwfMovie', 'Texture', 'Texture2D', 'Object') or \
           any(needle in cls.lower() for needle in ('movie', 'swf', 'flash', 'gfx')) or \
           any(needle in name.lower() for needle in ('movie', 'swf', 'flash', 'gfx', 'menu', 'film')):
            print("  %s.%s  [%s]" % (package_name, name, cls))

def report_imports(path):
    data = read_package(path)
    name_table = names(data)
    imports, exports = export_tables(data, name_table)
    print("FILE=%s" % os.path.basename(path))
    print_imports(imports, name_table, exports)

def report_defaults(path):
    """Read-only menu export dump: imports, serial bytes, token/hex scan."""
    data = read_package(path)
    label = os.path.basename(path)
    name_table = names(data)
    imports, exports = export_tables(data, name_table)
    _, _, _, _, _, _, compression, chunks = summary(data)
    print("FILE=%s imports=%d exports=%d names=%d" %
          (label, len(imports), len(exports), len(name_table)))
    print_imports(imports, name_table, exports)

    menu = []
    for index, (cls, name_index, size, serial, outer) in enumerate(exports):
        name = name_table[name_index]
        clsname = class_name(cls, imports, exports, name_table)
        if any(token in name.lower() for token in ('mainmenu', 'xmainmenu')) or \
           'xmainmenu' in clsname.lower():
            menu.append((index, clsname, name, size, serial, outer))
    print("MENU EXPORTS=%d" % len(menu))
    for index, clsname, name, size, serial, outer in menu:
        print("export[%05d] class=%s name=%s outer=%d(%s) serial=0x%x size=%d path=%s.%s" %
              (index, clsname, name, outer,
               outer_name(outer, imports, exports, name_table),
               serial, size, outer_name(outer, imports, exports, name_table), name))

    tokens = (b'Movie', b'Swf', b'Menu', b'_Data', b'FrontEnd', b'None')
    for index, clsname, name, size, serial, outer in menu:
        source, _base = unpacked(data, serial, compression, chunks)
        raw = source[:size]
        print("SERIAL BYTES export[%05d] %s.%s (serial=0x%x, %d bytes):" %
              (index, clsname, name, serial, len(raw)))
        for start in range(0, min(0x80, len(raw)), 16):
            chunk = raw[start:start + 16]
            print("  %04x  %-47s  %s" % (start, chunk.hex(' '),
                  ''.join(chr(b) if 32 <= b < 127 else '.' for b in chunk)))
        for token in tokens:
            hits = [m.start() for m in re.finditer(re.escape(token), raw)]
            print("  TOKEN %-9s hits=%d" % (token.decode(), len(hits)))
            for pos in hits[:8]:
                lo, hi = max(0, pos - 16), min(len(raw), pos + len(token) + 16)
                window = raw[lo:hi]
                print("    @0x%04x  %s  |%s|" % (pos, window.hex(' '),
                      ''.join(chr(b) if 32 <= b < 127 else '.' for b in window)))
        runs = [(m.start(), m.group().decode('ascii'))
                for m in re.finditer(rb'[ -~]{4,}', raw)]
        print("  PRINTABLE RUNS=%d (showing first 12)" % len(runs))
        for pos, text in runs[:12]:
            lo, hi = max(0, pos - 8), min(len(raw), pos + len(text) + 8)
            window = raw[lo:hi]
            print("    @0x%04x  %s  |%s|" % (pos, window.hex(' '),
                  ''.join(chr(b) if 32 <= b < 127 else '.' for b in window)))

    print("MOVIE IMPORTS (SwfMovie-class entries):")
    movie_imports = 0
    for index, record in enumerate(imports):
        clsname = name_table[record[2]]
        obj = name_table[record[5]]
        if clsname == 'SwfMovie':
            movie_imports += 1
            outer = struct.unpack('<i', struct.pack('<I', record[4]))[0]
            print("  import[%03d] %s.%s.%s -> %s.%s" %
                  (index, name_table[record[0]], clsname, obj,
                   outer_name(outer, imports, exports, name_table), obj))
    if not movie_imports: print("  NONE")
    print("MOVIE OBJECT PATHS (SwfMovie exports with menu names):")
    for index, clsname, name, size, serial, outer in menu:
        if clsname == 'SwfMovie':
            print("  %s.%s  (export[%d], serial=0x%x, size=%d)" %
                  (outer_name(outer, imports, exports, name_table), name,
                   index, serial, size))
    mains = [item for item in menu if item[1] == 'SwfMovie' and 'mainmenu' in item[2].lower()]
    print("RESOLVED Package.Object: %s" %
          (", ".join("%s.%s" % (outer_name(item[5], imports, exports, name_table), item[2])
                     for item in mains) if mains else "NONE"))

def decode_object_ref(ref, imports, exports, name_table):
    """Signed UE3 object index -> Package.Object (negative = -(import index+1))."""
    if ref < 0:
        index = -ref - 1
        if index >= len(imports): return '<import %d>' % index
        record = imports[index]
        outer = struct.unpack('<i', struct.pack('<I', record[4]))[0]
        package = outer_name(outer, imports, exports, name_table) if outer \
                  else name_table[record[0]]
        return '%s.%s' % (package, name_table[record[5]])
    if ref and ref < len(exports):
        outer = exports[ref][4]
        name = name_table[exports[ref][1]]
        return ('%s.%s' % (outer_name(outer, imports, exports, name_table), name)
                if outer else name)
    return 'None' if ref == 0 else '<export %d>' % ref

def fname_at(raw, offset, name_table):
    """FName here = u32 name-table index + u32 instance number."""
    index, instance = struct.unpack_from('<II', raw, offset)
    text = name_table[index] if index < len(name_table) else '<%d>' % index
    return (text + (':%d' % instance if instance else '')), index

def tagged_properties(raw, offset, name_table, imports, exports, prefix='', depth=0):
    """Decode one DefaultProperties stream; return (rows, end offset).

    ponytail: only tags needed to reach movie names; unknown types skip by size.
    """
    rows = []
    none_index = name_table.index('None') if 'None' in name_table else -1
    while offset + 8 <= len(raw) and depth < 8:
        name, name_index = fname_at(raw, offset, name_table)
        if name_index == none_index or (none_index < 0 and name_index >= len(name_table)):
            rows.append((prefix + 'None', '<terminator>', 'FName', offset))
            return rows, offset + 8
        if offset + 24 > len(raw): break
        typ, _ = fname_at(raw, offset + 8, name_table)
        size, array_index = struct.unpack_from('<II', raw, offset + 16)
        value_offset = offset + 24
        end = value_offset + size
        if end > len(raw):
            rows.append((prefix + name, '<truncated %d bytes>' % size, typ, offset))
            return rows, len(raw)
        label = prefix + name + (('[%d]' % array_index) if array_index else '')
        detail = typ
        if typ == 'BoolProperty' and size == 0: end = value_offset + 1  # bool byte lives in the tag
        if typ == 'StrProperty':
            length = u32(raw, value_offset) if size >= 4 else 0
            text = raw[value_offset + 4:value_offset + 4 + max(0, length - 1)]
            value = text.decode('ascii', 'replace')
            detail += ' len=%d' % length
        elif typ == 'NameProperty':
            value, index = fname_at(raw, value_offset, name_table) if size >= 8 else ('<short>', -1)
            detail += ' FName[%d]' % index
        elif typ in ('ObjectProperty', 'ClassProperty'):
            ref = struct.unpack_from('<i', raw, value_offset)[0] if size >= 4 else 0
            value = '%s (ref %d)' % (decode_object_ref(ref, imports, exports, name_table), ref)
        elif typ == 'BoolProperty':
            flag = raw[value_offset] if size else 0
            value, detail = ('True' if flag else 'False'), 'BoolProperty 0x%02x' % flag
        elif typ == 'ArrayProperty':
            count = u32(raw, value_offset) if size >= 4 else 0
            detail += ' count=%d size=%d' % (count, size)
            if size == 4 + 8 * count:                      # plain FName array
                value = ', '.join(fname_at(raw, value_offset + 4 + 8 * i, name_table)[0]
                                  for i in range(count))
            else:                                          # struct array: nested tagged streams
                value = '%d entries' % count
                position = value_offset + 4
                for item in range(min(count, 64)):
                    nested, position = tagged_properties(
                        raw[:end], position, name_table, imports, exports,
                        '%s[%d].' % (label, item), depth + 1)
                    rows.extend(nested)
                    if position >= end: break
                if position != end:
                    rows.append((label + '.<unparsed>', raw[position:end].hex(' '),
                                 'SKIP %d bytes' % (end - position), position))
        elif typ in ('IntProperty', 'FloatProperty', 'ByteProperty', 'StructProperty'):
            block = raw[value_offset:min(end, value_offset + 4)]
            value = block.hex(' ')
            if typ == 'IntProperty' and len(block) == 4:
                value += ' int=%d' % struct.unpack('<i', block)[0]
            elif typ == 'FloatProperty' and len(block) == 4:
                value += ' float=%g' % struct.unpack('<f', block)[0]
            if end > value_offset + 4:
                detail += ' SKIP %d bytes' % (end - value_offset - 4)
        else:
            value = raw[value_offset:end].hex(' ') or '<empty>'
            detail += ' SKIP %d bytes' % size
        rows.append((label, value, detail, offset))
        offset = end
    return rows, offset

def report_props(path, selectors):
    """Print every decoded property of the selected export(s)."""
    data = read_package(path)
    name_table = names(data)
    imports, exports = export_tables(data, name_table)
    _, _, _, _, _, _, compression, chunks = summary(data)
    if not selectors: selectors = ['Default__XMainMenu']
    chosen = []
    for selector in selectors:
        if selector.isdigit():
            index = int(selector)
            if not 0 <= index < len(exports):
                print('ERROR export %s out of range' % selector, file=sys.stderr); return 2
            chosen.append(index)
        else:
            hits = [i for i, record in enumerate(exports)
                    if selector.lower() in name_table[record[1]].lower()]
            if not hits:
                print('ERROR no export matching %s' % selector, file=sys.stderr); return 2
            chosen.extend(hits)
    print('FILE=%s imports=%d exports=%d names=%d' %
          (os.path.basename(path), len(imports), len(exports), len(name_table)))
    for index in sorted(set(chosen)):
        cls, name_index, size, serial, outer = exports[index]
        source, _base = unpacked(data, serial, compression, chunks)
        rows, end = tagged_properties(source[:size], 4, name_table, imports, exports)
        lead = u32(source, 0)
        print('export[%05d] %s serial=0x%x size=%d lead_u32=%s' %
              (index, name_table[name_index], serial, size,
               name_table[lead] if lead < len(name_table) else '<%d>' % lead))
        for label, value, detail, offset in rows:
            print('  [0x%04x] %s = %s  (%s)' % (offset, label, value, detail))
        print('  DECODED %d/%d bytes' % (end, size))
    return 0

def selftest():
    checks = (("GFxFonts_CHT_SF.xxx", "CHTFonts_Data"),
              ("GFxMouseMovieInfos.xxx", "XMouseCursor_Oct22"))
    passed = True
    for filename, known in checks:
        path = os.path.join(GD, filename)
        if not os.path.exists(path): print("SKIP", filename, "not present"); continue
        found = known in names(read_package(path))
        print("PASS" if found else "FAIL", filename, known); passed &= found
    font = os.path.join(GD, "GFxFonts_CHT_SF.xxx")
    if os.path.exists(font):
        data = read_package(font)
        name_table = names(data)
        imports, found = export_tables(data, name_table)
        hit = any(cls < 0 and name_table[imports[-cls - 1][5]] == "SwfMovie" and
                  name_table[index] == "CHTFonts_Data"
                  for cls, index, _size, _serial, _outer in found)
        print("PASS" if hit else "FAIL", "GFxFonts_CHT_SF.xxx", "SwfMovie.CHTFonts_Data export")
        passed &= hit
    core = os.path.join(GD, "XCore.xxx")
    if os.path.exists(core):
        core_data = read_package(core)
        core_names = names(core_data)
        gate = all(needle in core_names for needle in ("XMainMenu", "Core", "Class", "Object"))
        print("PASS" if gate else "FAIL", "XCore.xxx fully compressed image", len(core_names), "names")
        passed &= gate
        core_imports, core_exports = export_tables(core_data, core_names)
        target = next((i for i, record in enumerate(core_exports)
                       if core_names[record[1]] == "Default__XMainMenu"), None)
        if target is None:
            print("FAIL XCore.xxx --props Default__XMainMenu export missing"); passed = False
        else:
            _, _, size, serial, _ = core_exports[target]
            _, _, _, _, _, _, compression, chunks = summary(core_data)
            source, _base = unpacked(core_data, serial, compression, chunks)
            rows, end = tagged_properties(source[:size], 4, core_names, core_imports, core_exports)
            gate = end == size and any(row[0] == "CreditsMovieName" and
                                       row[1] == "BioshockInfinite_Credits" for row in rows)
            print("PASS" if gate else "FAIL", "XCore.xxx --props CreditsMovieName=BioshockInfinite_Credits",
                  "decoded %d/%d bytes" % (end, size))
            passed &= gate
    else:
        print("FAIL XCore.xxx not present (fully compressed gate)"); passed = False
    if os.path.exists(core):
        hits = [text for _offset, text in scan_strings(read_package(core), 'Credits')]
        gate = 'BioshockInfinite_Credits' in hits
        print("PASS" if gate else "FAIL", "XCore.xxx --scan Credits -> BioshockInfinite_Credits",
              "%d hits" % len(hits))
        passed &= gate
    return 0 if passed else 1
def main(args):
    if "--self-test" in args: return selftest()
    if "--scan" in args:
        index = args.index("--scan")
        if index + 1 >= len(args) or not args[index + 1] or args[index + 1].startswith("--"):
            print("usage: dump_xxx_names.py --scan substr FILE...")
            return 2
        needle = args.pop(index + 1); args.pop(index)
        if not args:
            print("usage: dump_xxx_names.py --scan substr FILE...")
            return 2
        for path in args: report_scan(path, needle)
        return 0
    if "--props" in args:
        args.remove("--props")
        if not args:
            print("usage: dump_xxx_names.py --props FILE [EXPORT_INDEX|NAME_SUBSTR ...]")
            return 2
        return report_props(args[0], args[1:])
    for flag, handler in (("--exports", report_exports), ("--imports", report_imports),
                          ("--defaults", report_defaults)):
        if flag in args:
            args.remove(flag)
            if not args:
                print("usage: dump_xxx_names.py %s FILE..." % flag)
                return 2
            for path in args: handler(path)
            return 0
    needle = ""
    if "--filter" in args:
        index = args.index("--filter")
        needle = args.pop(index + 1).lower(); args.pop(index)
    if not args:
        print("usage: dump_xxx_names.py [--filter substr] FILE... | "
              "--exports|--imports|--defaults|--props FILE... | --scan substr FILE... | --self-test")
        return 2
    for path in args:
        for name in names(read_package(path)):
            if needle in name.lower(): print(name)
    return 0
if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
