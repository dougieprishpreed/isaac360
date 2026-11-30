"""Names the call sites of a console log's "alloc site:" lines (ISAAC360_ALLOC_SITES=1, src/recomp/big_alloc.c) and
other console addresses from the build's linker map (work/maps/<commit>.map, the -Map of tools/xsdk/build_recomp.sh).

    python tools/xsdk/alloc_sites.py <isaac360.log> <map> [address ...]

Each function is its section's line in the map (.text.<symbol>, its address and size), so static functions are named
too; names go through llvm-cxxfilt when it is installed.
"""
import bisect
import os
import re
import shutil
import subprocess
import sys

SECTION = re.compile(r'^ \.text\.(\S+)\s*$')
PLACE = re.compile(r'^\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)\s')
SYMBOL = re.compile(r'^\s+0x([0-9a-fA-F]+)\s+([A-Za-z_][\w.$]*)\s*$')


def read_map(path):
    spans = []                                      # (start, end, name)
    pending = None
    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            m = SECTION.match(line)
            if m:
                pending = m.group(1)
                continue
            if pending:
                p = PLACE.match(line)
                if p and int(p.group(1), 16):
                    a, n = int(p.group(1), 16), int(p.group(2), 16)
                    spans.append((a, a + n, pending))
                pending = None
                continue
            s = SYMBOL.match(line)
            if s and int(s.group(1), 16) >= 0x80000000:
                a = int(s.group(1), 16)
                spans.append((a, a, s.group(2)))
    spans.sort()
    return spans


def demangle(names):
    tool = shutil.which('llvm-cxxfilt') or (r'C:\Program Files\LLVM\bin\llvm-cxxfilt.exe'
                                            if os.path.isfile(r'C:\Program Files\LLVM\bin\llvm-cxxfilt.exe') else None)
    if not tool or not names:
        return {n: n for n in names}
    out = subprocess.run([tool], input='\n'.join(names), capture_output=True, text=True).stdout.splitlines()
    return dict(zip(names, out)) if len(out) == len(names) else {n: n for n in names}


def namer(spans):
    starts = [s[0] for s in spans]

    def name(addr):
        if not addr:
            return '-'
        i = bisect.bisect_right(starts, addr) - 1
        # the closest section that covers it, else the closest symbol before it
        j = i
        while j >= 0 and spans[j][0] > addr - 0x100000:
            if spans[j][0] <= addr < spans[j][1]:
                return '%s+0x%x' % (spans[j][2], addr - spans[j][0])
            j -= 1
        return '%s+0x%x?' % (spans[i][2], addr - spans[i][0]) if i >= 0 else '0x%08x' % addr
    return name


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    log, mapfile = sys.argv[1], sys.argv[2]
    name = namer(read_map(mapfile))
    rows = []
    if log != '-':
        with open(log, encoding='utf-8', errors='replace') as f:
            for line in f:
                if 'alloc site' not in line:
                    continue
                m = re.search(r'alloc site: (.*) ([0-9a-f]{8}) ([0-9a-f]{8}) ([0-9a-f]{8})\s*$', line)
                if not m:
                    rows.append((line.rstrip(), []))
                    continue
                rows.append((m.group(1), [name(int(m.group(k), 16)) for k in (2, 3, 4)]))
    for a in sys.argv[3:]:
        rows.append((a, [name(int(a, 16))]))
    raw = sorted({re.sub(r'\+0x[0-9a-f]+\??$', '', n) for _, ns in rows for n in ns})
    nice = demangle(raw)
    for head, ns in rows:
        print(head)
        for n in ns:
            base = re.sub(r'\+0x[0-9a-f]+\??$', '', n)
            print('    ' + nice.get(base, base) + n[len(base):])


if __name__ == '__main__':
    main()
