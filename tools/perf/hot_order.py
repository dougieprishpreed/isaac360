"""hot_order: the console's hot code, from PC runs' call counts, for the link order and translate.py's inlining.

    tools/perf/hot_order.py <count file> [<count file> ...] [--map isaac360.map] [--budget-mb 16] \
        > tools/recomp/hot_funcs.txt

The count files come from PC runs with ISAAC360_COUNT_CALLS (=mark for the stress test) and ISAAC360_COUNT_FILE=<path>:
each translated function the main thread entered, its entries in the run and inside the marked windows. The hot code
is every function the stress test's windows entered, the most entered first, then the rest of the run's functions
entered at least --min-run times, while their code (the console map's section sizes, when given) fits --budget-mb.

The console build links these together, in this order, then the libraries and the runtime
(tools/xsdk/recomp/CMakeLists.txt): a frame's code then lies in a few megabytes instead of across the whole of the
translated code, so the core's address translations (ERAT and TLB) and the L2 keep more of it, and the calls between
these functions and from them into the runtime (x86_call_site, x86_import) stay within a direct branch's 32 MB instead
of going through the linker's far-branch stubs (lis/addi/mtctr/bctr). With the map, the "cold fNNN" lines name the
translated files whose other code goes ahead of them, so the hot code and the runtime sit near the middle of .text and
the cold code at either end reaches them directly too (Cuphead360's finding). translate.py puts each hot function in a
section of its own name (X86_HOT) and inlines its hot small functions only into these callers.
"""
import argparse
import re
import sys


def read_counts(paths):
    run, marked = {}, {}
    for p in paths:
        for line in open(p):
            f = line.split('#', 1)[0].split()
            if len(f) != 3:
                continue
            a = int(f[0], 16)
            run[a] = run.get(a, 0) + int(f[1])
            marked[a] = marked.get(a, 0) + int(f[2])
    return run, marked


SECTION = re.compile(r'^ \.text\.F_([0-9a-f]+)(_f)?(?:\s+0x([0-9a-f]+)\s+0x([0-9a-f]+))?')
ADDR = re.compile(r'^\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s')


SECTION_ANY = re.compile(r'^ (\.text\.?\S*)(?:\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S+))?\s*$')
ADDR_OBJ = re.compile(r'^\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+(\S+)\s*$')
FUNC = re.compile(r'^\.text\.(?:hot\.)?F_([0-9a-f]+)(?:_f)?$')


def read_map(path):
    """From a GNU ld map: each translated function's code size (its F_x_f and F_x sections), every .text input
    section's size by the object it came from, and .text's whole size."""
    sizes, objs, total = {}, {}, 0
    pending = None
    for line in open(path, errors='replace'):
        if not total:
            m = re.match(r'^\.text\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)', line)
            if m:
                total = int(m.group(2), 16)
        if pending is not None:
            m = ADDR_OBJ.match(line)
            if m:
                record(sizes, objs, pending, int(m.group(2), 16), m.group(3))
            pending = None
            continue
        m = SECTION_ANY.match(line)
        if not m:
            continue
        if m.group(2):
            record(sizes, objs, m.group(1), int(m.group(3), 16), m.group(4))
        else:
            pending = m.group(1)
    return sizes, objs, total


def record(sizes, objs, section, size, obj):
    m = FUNC.match(section)
    if m:
        a = int(m.group(1), 16)
        sizes[a] = sizes.get(a, 0) + size
        objs[obj] = objs.get(obj, 0)                # the file's own sections are counted below, by function
        objs.setdefault('functions', {}).setdefault(obj, []).append((a, size))
    else:
        objs[obj] = objs.get(obj, 0) + size


def read_sizes(path):
    return read_map(path)[0]


LIBS = ('libm.a(', 'libc.a(', 'libgcc.a(', 'libstdc++.a(', 'libxsdk.a(')


def cold_first(objs, total, hot, sizes):
    """The translated game's files whose code goes ahead of the hot block, in file order: as much as puts the
    runtime after the hot block and the libraries (CMakeLists.txt's order) at the middle of .text, so code at either
    end is ~half of .text from it and within a direct branch's 32 MB of the hot code."""
    per_file = {}
    for obj, fns in objs.get('functions', {}).items():
        if obj.startswith('libguest_out.a('):
            per_file[obj] = sum(n for a, n in fns if a not in hot) + objs.get(obj, 0)
    hot_bytes = sum(sizes.get(a, 0) for a in hot)
    libs = sum(n for o, n in objs.items() if o != 'functions' and o.startswith(LIBS))
    want = total / 2 - hot_bytes - libs
    chosen, have = [], 0
    for obj in sorted(per_file, key=lambda o: o):
        if have >= want:
            break
        chosen.append(obj[len('libguest_out.a('):-1])
        have += per_file[obj]
    return chosen, have


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('counts', nargs='+')
    ap.add_argument('--map', help="the console build's isaac360.map, for the code sizes")
    ap.add_argument('--budget-mb', type=float, default=16.0)
    ap.add_argument('--min-run', type=int, default=2000, help="entries in the run that make a function outside the "
                    "marked windows hot")
    args = ap.parse_args()
    sys.stdout.reconfigure(newline='\n')            # the list is committed with LF lines
    run, marked = read_counts(args.counts)
    sizes, objs, total = read_map(args.map) if args.map else ({}, {}, 0)
    first = sorted((a for a in marked if marked[a]), key=lambda a: (-marked[a], -run[a], a))
    rest = sorted((a for a in run if not marked.get(a) and run[a] >= args.min_run), key=lambda a: (-run[a], a))
    budget = int(args.budget_mb * (1 << 20))
    chosen, total_hot, cut = [], 0, 0
    for a in first + rest:
        size = sizes.get(a, 0)
        if sizes and total_hot + size > budget:
            cut += 1
            continue
        chosen.append(a)
        total_hot += size
    print('# The console\'s hot code (tools/perf/hot_order.py over PC runs with ISAAC360_COUNT_CALLS and')
    print('# ISAAC360_COUNT_FILE): address, entries in the stress test\'s windows, entries in the whole run. Linked in')
    print('# this order in the middle of .text (tools/xsdk/recomp/CMakeLists.txt; each in its own .text.hot. section,')
    print('# translate.py X86_HOT); translate.py inlines its hot small functions only into these. %d functions%s.' % (
        len(chosen), ', %.1f MB of console code' % (total_hot / 1048576.0) if sizes else ''))
    for a in chosen:
        print('%x %d %d' % (a, marked.get(a, 0), run[a]))
    print('hot_order: %d functions from the windows, %d more from the run; %d chosen%s%s' % (
        len(first), len(rest), len(chosen), ' (%.1f MB)' % (total_hot / 1048576.0) if sizes else '',
        ', %d over the budget left out' % cut if cut else ''), file=sys.stderr)
    if total:
        files, cold = cold_first(objs, total, set(chosen), sizes)
        print('# The translated files whose cold code is linked ahead of the hot code, so the hot code and the runtime')
        print('# lie near the middle of .text (%.1f MB of its %.1f):' % (cold / 1048576.0, total / 1048576.0))
        for f in files:
            print('cold %s' % f)
        print('hot_order: %d files (%.1f MB) ahead of the hot code' % (len(files), cold / 1048576.0), file=sys.stderr)


if __name__ == '__main__':
    main()
