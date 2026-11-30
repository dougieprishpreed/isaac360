"""Static audit of the analysis (build/recomp/program.json) for code the translation may be missing: the paths a
console run reaches only on some seed, which no test can be counted on to meet (console boot 47 stopped at a switch
case the analysis had cut off: a table of four entries bounded by an unrelated "cmp x, 0").
  1. jump tables: the entries a table holds past the ones taken (relocated code pointers that follow it) and not part
     of another known table, each with the instructions that bound its index;
  2. indirect jumps the analysis left unresolved, by form (a jmp through a register or a slot: a tail call, which the
     runtime dispatches to a function entry; any other form is listed);
  3. relocated code pointers into the middle of a function (an indirect call there would find no entry);
  4. functions whose decoding stopped at bytes that are not code.
    tools/.venv/Scripts/python tools/recomp/audit_paths.py [build/recomp/program.json] [game/isaac-ng.exe]
"""
import json
import os
import sys

import iced_x86 as ix
import pefile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
prog_path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'build', 'recomp', 'program.json')
exe_path = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, 'game', 'isaac-ng.exe')
prog = json.load(open(prog_path))
pe = pefile.PE(exe_path, fast_load=True)
pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_BASERELOC']])
base = pe.OPTIONAL_HEADER.ImageBase
relocs = set()
for block in getattr(pe, 'DIRECTORY_ENTRY_BASERELOC', []):
    for e in block.entries:
        if e.type == 3:
            relocs.add(e.rva + base)
text = next(s for s in pe.sections if s.Name.rstrip(b'\0') == b'.text')
text_lo, text_hi = base + text.VirtualAddress, base + text.VirtualAddress + text.Misc_VirtualSize
fmt = ix.Formatter(ix.FormatterSyntax.INTEL)


def u32(a):
    return int.from_bytes(pe.get_data(a - base, 4), 'little')


def in_text(a):
    return text_lo <= a < text_hi


def decode_back(va, count=8):
    """the instructions before va that decode to land exactly on it (best effort)"""
    for back in range(64, 0, -1):
        start = va - back
        dec = ix.Decoder(32, pe.get_data(start - base, back + 16), ip=start)
        out = []
        for ins in dec:
            out.append(ins)
            if ins.ip >= va:
                break
        if out and out[-1].ip == va:
            return out[-count - 1:]
    return []


tables = {int(k, 16): v for k, v in prog['jump_tables'].items()}
table_bases = {}
for jmp in tables:
    ins = ix.Decoder(32, pe.get_data(jmp - base, 16), ip=jmp).decode()
    table_bases[jmp] = ins.memory_displacement & 0xffffffff
base_set = set(table_bases.values())
block_owner = {}
for f, info in prog['functions'].items():
    for b in info['blocks']:
        block_owner[b] = int(f, 16)

print('== 1. jump tables: entries past the ones taken (%d tables)' % len(tables))
suspect = 0
for jmp in sorted(tables):
    used = tables[jmp]
    tbase = table_bases[jmp]
    a = tbase + 4 * len(used)
    extra = []
    while a in relocs and in_text(u32(a)) and a not in base_set and len(extra) < 64:
        extra.append(u32(a))
        a += 4
    if not extra:
        continue
    owner = block_owner.get(jmp)
    same = [t for t in extra if block_owner.get(t) == owner]
    suspect += 1
    print('%08x: %d taken, %d more relocated entries (%d of them blocks of the same function)' %
          (jmp, len(used), len(extra), len(same)))
    for ins in decode_back(jmp):
        print('      %08x  %s' % (ins.ip, fmt.format(ins)))
print('-> %d tables with entries past the ones taken' % suspect)

print('\n== 2. unresolved indirect jumps (%d)' % len(prog['unresolved_indirect_jumps']))
forms = {}
odd = []
for va in sorted(set(prog['unresolved_indirect_jumps'])):
    ins = ix.Decoder(32, pe.get_data(va - base, 16), ip=va).decode()
    if ins.op0_kind == ix.OpKind.REGISTER:
        form = 'jmp reg'
    elif ins.op0_kind == ix.OpKind.MEMORY and ins.memory_index == ix.Register.NONE and ins.memory_base != ix.Register.NONE:
        form = 'jmp [reg+disp] (a virtual tail call)'
    elif ins.op0_kind == ix.OpKind.MEMORY and ins.memory_base == ix.Register.NONE and ins.memory_index == ix.Register.NONE:
        form = 'jmp [slot]'
    else:
        form = 'other'
        odd.append(ins)
    forms[form] = forms.get(form, 0) + 1
for k, v in sorted(forms.items(), key=lambda kv: -kv[1]):
    print('  %6d %s' % (v, k))
for ins in odd[:40]:
    print('      %08x  %s' % (ins.ip, fmt.format(ins)))

print('\n== 3. relocated code pointers into a function\'s middle (%d)' % len(prog['pointers_into_code']))
for p in sorted(prog['pointers_into_code']):
    owner = block_owner.get(p)
    print('  %08x %s' % (p, ('a block of %08x' % owner) if owner else 'not a block of any function'))

print('\n== 4. functions whose decoding stopped at bytes that are not code')
nbad = 0
for f, info in sorted(prog['functions'].items()):
    if info['bad']:
        nbad += 1
        print('  %s (%s): %s' % (f, info['kind'], ' '.join('%08x' % b for b in info['bad'][:6])))
print('-> %d functions' % nbad)
