#!/usr/bin/env python3
# Resolve a Mach-O i386 address to its symbol via the indirect symbol table.
# Read-only. For an address inside an S_NON_LAZY_SYMBOL_POINTERS (0x6) or
# S_LAZY_SYMBOL_POINTERS (0x7) section -- __nl_symbol_ptr / __la_symbol_ptr --
# the slot index selects an entry in the indirect symbol table, which selects an
# nlist entry. Prints name, n_type, n_sect, n_value for each address.
import struct
import sys

S_NON_LAZY = 0x6
S_LAZY = 0x7
INDIRECT_SYMBOL_LOCAL = 0x80000000
INDIRECT_SYMBOL_ABS = 0x40000000


class MachO32:
    def __init__(self, path):
        self.data = open(path, 'rb').read()
        magic, = struct.unpack('<I', self.data[:4])
        if magic != 0xFEEDFACE:
            raise SystemExit('not a 32-bit LE Mach-O')
        (_m, _c, _s, _f, ncmds, _sz, _fl) = struct.unpack('<7I', self.data[:28])
        self.segments = []
        self.sections = []
        self.dysymtab = None
        self.symtab = None
        off = 28
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack('<2I', self.data[off:off + 8])
            if cmd == 0x1:
                raw = self.data[off:off + cmdsize]
                name = raw[8:24].rstrip(b'\x00').decode('latin-1')
                vmaddr, vmsize, fileoff, filesize = struct.unpack('<4I', raw[24:40])
                # __PAGEZERO has no sections: its cmdsize is 56, so nsects is absent.
                # This image's LC_SEGMENT puts maxprot/initprot at 40/44 (4 bytes each),
                # so nsects is at 48 and the first section starts at 56 -- measured, not
                # assumed: __DATA reports nsects=10 and raw[56:72] == b'__nl_symbol_ptr'.
                nsects = struct.unpack('<I', raw[48:52])[0] if cmdsize >= 56 else 0
                self.segments.append((name, vmaddr, vmsize, fileoff, filesize))
                soff = 56
                for _i in range(nsects):
                    sec = raw[soff:soff + 68]
                    sname = sec[0:16].rstrip(b'\x00').decode('latin-1')
                    segname = sec[16:32].rstrip(b'\x00').decode('latin-1')
                    # section_32: sectname[16] segname[16] addr size offset align reloff nreloc flags reserved1 reserved2
                    addr, size, offset, align, reloff, nreloc, flags, res1, res2 = struct.unpack('<9I', sec[32:68]) if len(sec) >= 68 else (0,)*9
                    self.sections.append({'sect': sname, 'seg': segname, 'addr': addr,
                                          'size': size, 'offset': offset, 'flags': flags,
                                          'reserved1': res1, 'reserved2': res2})
                    soff += 68
            elif cmd == 0xB:
                raw = self.data[off:off + cmdsize]
                fields = struct.unpack('<18I', raw[8:8 + 72])
                self.dysymtab = {'indirectoff': fields[12], 'nindirectsyms': fields[13]}
            elif cmd == 0x2:
                raw = self.data[off:off + cmdsize]
                symoff, nsyms, stroff, strsize = struct.unpack('<4I', raw[8:24])
                self.symtab = {'symoff': symoff, 'nsyms': nsyms, 'stroff': stroff, 'strsize': strsize}
            off += cmdsize

    def section_for(self, addr):
        for s in self.sections:
            if s['addr'] <= addr < s['addr'] + s['size']:
                return s
        return None

    def nlist(self, idx):
        st = self.symtab
        at = st['symoff'] + idx * 12
        strx, n_type, n_sect, n_desc, n_value = struct.unpack('<IBBHI', self.data[at:at + 12])
        name_at = st['stroff'] + strx
        end = self.data.find(b'\x00', name_at)
        name = self.data[name_at:end].decode('latin-1') if end > 0 else ''
        return {'strx': strx, 'name': name, 'n_type': n_type, 'n_sect': n_sect,
                'n_desc': n_desc, 'n_value': n_value}

    def resolve(self, addr):
        s = self.section_for(addr)
        if s is None:
            return {'addr': addr, 'status': 'not-in-any-section'}
        out = {'addr': addr, 'sect': s['sect'], 'seg': s['seg'], 'flags': s['flags'],
               'sec_addr': s['addr'], 'sec_size': s['size'], 'reserved1': s['reserved1']}
        if s['flags'] & 0xFF not in (S_NON_LAZY, S_LAZY):
            out['status'] = 'section-type-%d-not-indirect' % (s['flags'] & 0xFF)
            return out
        dt = self.dysymtab
        slot_idx = (addr - s['addr']) // 4
        indirect_idx = s['reserved1'] + slot_idx
        at = dt['indirectoff'] + indirect_idx * 4
        sym_idx, = struct.unpack('<I', self.data[at:at + 4])
        out.update({'slot_idx': slot_idx, 'indirect_idx': indirect_idx, 'sym_idx': sym_idx})
        if sym_idx in (INDIRECT_SYMBOL_LOCAL, INDIRECT_SYMBOL_ABS):
            out['status'] = 'indirect-sentinel-0x%08x' % sym_idx
            return out
        nl = self.nlist(sym_idx)
        out.update(nl)
        binding = nl['n_type'] & 0x0e
        out['binding'] = ('N_SECT(in-image)' if binding == 0x0e
                          else 'N_UNDF(imported)' if binding == 0x00
                          else 'N_OTHER(0x%02x)' % binding)
        out['status'] = 'ok'
        return out


def main(argv):
    if len(argv) < 3:
        raise SystemExit('usage: nlsym.py <macho> <addr> [addr ...]')
    img = MachO32(argv[1])
    for a in argv[2:]:
        addr = int(a, 16)
        r = img.resolve(addr)
        if r['status'] == 'ok':
            print('addr=0x%08x sect=%s,%s slot_idx=%d indirect_idx=%d sym_idx=%d name=%s n_type=0x%02x n_sect=%d n_value=0x%08x binding=%s' % (r['addr'], r['seg'], r['sect'], r['slot_idx'], r['indirect_idx'], r['sym_idx'], r['name'] or '(none)', r['n_type'], r['n_sect'], r['n_value'], r['binding']))
        else:
            print('addr=0x%08x status=%s sect=%s' % (r['addr'], r['status'], r.get('sect', '(none)')))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))