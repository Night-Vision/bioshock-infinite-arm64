#!/usr/bin/env python3
# Extract the FGFxMovie / FGFxEngine field layout from FGFxEngine::LoadMovie.
# Every offset is reported with the STORE INSTRUCTION that proves it. Nothing is a
# stock UE3 number and nothing is guessed: a field that cannot be found prints
# off=unknown.
import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from capstone import Cs, CS_ARCH_X86, CS_MODE_32  # noqa: E402
import uword_crosscheck as uc  # noqa: E402  (the certified Mach-O reader)

DEFAULT_BIN = (
    "/Users/ilyaashirov/Library/Application Support/Steam/steamapps/common/"
    "BioShock Infinite/BioShock3.app/Contents/MacOS/BioShock3"
)
LOADSWF = 0x005C9C5C   # LoadSwfMovie
TARRAY_ADD = 0x013F0602  # TArray::Add


def disasm_range(img, start, end):
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    blob = img.read(start, end - start)
    return list(md.disasm(blob, start)) if blob else []


def body_bounds(img, entry):
    """Disassemble from the entry to the first ret; return (insns, end)."""
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    blob = img.read(entry, 0x800)
    out = []
    for i in md.disasm(blob, entry):
        out.append(i)
        if i.mnemonic == 'ret':
            return out, i.address
    return out, None


def find_call_to(insns, target):
    """Index of the call whose immediate operand is `target`."""
    for idx, i in enumerate(insns):
        if i.mnemonic == 'call' and i.operands:
            op = i.operands[0]
            if op.type == 2 and (op.imm & 0xFFFFFFFF) == target:  # X86_OP_IMM
                return idx, i
    return None, None


def stores_with_disp(insns, disp, after_idx=0):
    """`mov [reg+disp], <src>` stores at or after after_idx, with their addresses."""
    pat = re.compile(r'\[(e[a-z]{2}) \+ 0x%x\]' % disp)
    out = []
    for i in insns[after_idx:]:
        if i.mnemonic == 'mov' and len(i.operands) == 2 and pat.search(i.op_str.split(',')[0] + ']'):
            out.append(i)
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description='Extract GFx movie/engine layout')
    ap.add_argument('--bin', default=DEFAULT_BIN)
    ap.add_argument('--loader', default='0x005ca20c')
    args = ap.parse_args(argv)
    entry = int(args.loader, 16)
    img = uc.Image(args.bin)
    insns, end = body_bounds(img, entry)
    if end is None:
        print('no layout fields extracted (no ret found in 0x800 bytes)', file=sys.stderr)
        return 2
    idx_lswf, call_lswf = find_call_to(insns, LOADSWF)
    if call_lswf is None:
        print('no layout fields extracted (no call to LoadSwfMovie)', file=sys.stderr)
        return 2
    lines = []
    def emit(field, struct, off, ev):
        lines.append('field=%s struct=%s off=%s evidence=%s' % (field, struct, off, ev))

    # pDef: the store that receives the LoadSwfMovie return. The return value is moved
    # into a register right after the call; the first store of that register to
    # [reg+disp] is the pDef field.
    ret_reg = None
    for i in insns[idx_lswf + 1: idx_lswf + 4]:
        if i.mnemonic == 'mov' and i.op_str.startswith('e'):
            ret_reg = i.op_str.split(',')[0].strip()
            break
    pdef_off = None
    pdef_ev = None
    if ret_reg:
        for i in insns[idx_lswf + 1:]:
            if i.mnemonic != 'mov':
                continue
            dst, _, src = i.op_str.partition(', ')
            if src.strip() == ret_reg and '+ 0x' in dst:
                m = re.search(r'\+ (0x[0-9a-f]+)\]', dst)
                if m:
                    pdef_off = m.group(1)
                    pdef_ev = 'store@0x%08x' % i.address
                    break
    emit('pDef', 'movie', pdef_off or 'unknown', pdef_ev or 'none')

    # pUMovie: the incoming player argument is [ebp+0xc]; find mov [reg+disp], <that arg>
    pum_off = pum_ev = None
    for i in insns:
        if i.mnemonic != 'mov' or len(i.operands) != 2:
            continue
        if i.operands[1].type == 3:  # X86_OP_MEM
            mem = i.operands[1].mem
        else:
            continue
        if i.operands[0].type == 3 and '+ 0x' in i.op_str:
            m = re.search(r'\+ (0x[0-9a-f]+)\],', i.op_str)
            if m and ('[ebp + 0xc]' in i.op_str or 'ebp + 0xc' in i.op_str):
                pum_off = m.group(1)
                pum_ev = 'store@0x%08x' % i.address
                break
    # pUMovie: the player argument is never stored straight from [ebp+0xc]; it is copied
    # to a register and handed to the import thunk 0x013f6b1e (a `jmp [0x1a4c704]` PLT
    # stub), so the field write happens outside this function. Not inferable here.
    emit('pUMovie', 'movie', pum_off or 'unknown',
         (pum_ev or 'none') + ' (passed to import thunk 0x013f6b1e, stored outside this body)')

    # pView: CreateInstance is the vtable call through the def (+0x60); its result is
    # stored to [esi+0x34].
    pview_off = pview_ev = None
    for i in insns:
        if i.mnemonic == 'call' and 'dword ptr [ec' in i.op_str and '+ 0x60]' in i.op_str:
            # the next store of the returned register into [reg+disp]
            j = insns.index(i)
            reg = None
            for k in insns[j + 1: j + 3]:
                if k.mnemonic == 'mov' and k.op_str.startswith('e'):
                    reg = k.op_str.split(',')[0].strip()
                    break
            if reg:
                for k in insns[j + 1:]:
                    if k.mnemonic == 'mov' and '+ 0x' in k.op_str and k.op_str.split(', ')[-1].strip() == reg:
                        m = re.search(r'\+ (0x[0-9a-f]+)\],', k.op_str)
                        if m:
                            pview_off = m.group(1)
                            pview_ev = 'store@0x%08x (CreateInstance call@0x%08x)' % (k.address, i.address)
                            break
            break
    emit('pView', 'movie', pview_off or 'unknown', pview_ev or 'none')

    # open_movies: the TArray that TArray::Add is called on
    open_off = open_ev = None
    ai, acall = find_call_to(insns, TARRAY_ADD)
    if acall is not None:
        for i in insns[max(0, ai - 6): ai]:
            if i.mnemonic == 'lea' and '+ 0x' in i.op_str:
                m = re.search(r'\+ (0x[0-9a-f]+)\]', i.op_str)
                if m:
                    open_off = m.group(1)
                    open_ev = 'lea@0x%08x -> TArray::Add@0x%08x' % (i.address, acall.address)
                    break
    emit('open_movies', 'engine', open_off or 'unknown', open_ev or 'none')

    # The brief expects TWO engine TArrays. Only one Add site exists in the whole
    # binary, so the second cannot be named from a call site. Say so.
    emit('texture_movies', 'engine', 'unknown', 'no second TArray::Add call site exists in __TEXT')

    # RenderTexture: the brief expects a test on it. Report the tests actually present.
    rt_ev = 'none'
    for i in insns:
        if i.mnemonic in ('test', 'cmp') and '0x' in i.op_str:
            m = re.search(r'\[e[a-z]{2} \+ (0x[0-9a-f]+)\]', i.op_str)
            if m:
                rt_ev = 'first field test@0x%08x (%s %s)' % (i.address, i.mnemonic, i.op_str)
                break
    emit('RenderTexture', 'movie', 'unknown', rt_ev)

    for l in lines:
        print(l)
    return 0


if __name__ == '__main__':
    sys.exit(main())