"""hot_order: the console's hot code, from PC runs' call counts, for the link order and translate.py's inlining.

    tools/perf/hot_order.py <count file> [<count file> ...] [--map isaac360.map] [--budget-mb 16] \
        > tools/recomp/hot_funcs.txt

The count files come from PC runs with ISAAC360_COUNT_CALLS (=mark for the stress test) and ISAAC360_COUNT_FILE=<path>:
each translated function the main thread entered, its entries in the run and inside the marked windows. The hot code
is every function the stress test's windows entered, the most entered first, then the rest of the run's functions
entered at least --min-run times, while their code (the console map's section sizes, when given) fits --budget-mb.

The console build links these first, in this order, right before the runtime (tools/xsdk/recomp/CMakeLists.txt): a
frame's code then lies in a few megabytes instead of across the whole ~100 MB of translated code, so the core's
address translations (ERAT and TLB) and the L2 keep more of it, and the calls between these functions and from them
into the runtime (x86_call_site, x86_import) stay within a direct branch's 32 MB instead of going through the linker's
far-branch stubs (lis/addi/mtctr/bctr). translate.py inlines its hot small functions only into these callers.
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


def read_sizes(path):
    """the translated functions' code sizes (their F_x_f and F_x sections) from a GNU ld map"""
    sizes = {}
    pending = None
    for line in open(path, errors='replace'):
        if pending is not None:
            m = ADDR.match(line)
            if m:
                sizes[pending] = sizes.get(pending, 0) + int(m.group(2), 16)
            pending = None
            continue
        m = SECTION.match(line)
        if not m:
            continue
        a = int(m.group(1), 16)
        if m.group(4):
            sizes[a] = sizes.get(a, 0) + int(m.group(4), 16)
        else:
            pending = a
    return sizes


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('counts', nargs='+')
    ap.add_argument('--map', help="the console build's isaac360.map, for the code sizes")
    ap.add_argument('--budget-mb', type=float, default=16.0)
    ap.add_argument('--min-run', type=int, default=2000, help="entries in the run that make a function outside the "
                    "marked windows hot")
    args = ap.parse_args()
    run, marked = read_counts(args.counts)
    sizes = read_sizes(args.map) if args.map else {}
    first = sorted((a for a in marked if marked[a]), key=lambda a: (-marked[a], -run[a], a))
    rest = sorted((a for a in run if not marked.get(a) and run[a] >= args.min_run), key=lambda a: (-run[a], a))
    budget = int(args.budget_mb * (1 << 20))
    chosen, total, cut = [], 0, 0
    for a in first + rest:
        size = sizes.get(a, 0)
        if sizes and total + size > budget:
            cut += 1
            continue
        chosen.append(a)
        total += size
    print('# The console\'s hot code (tools/perf/hot_order.py over PC runs with ISAAC360_COUNT_CALLS and')
    print('# ISAAC360_COUNT_FILE): address, entries in the stress test\'s windows, entries in the whole run. Linked first,')
    print('# in this order (tools/xsdk/recomp/CMakeLists.txt); translate.py inlines its hot small functions only into')
    print('# these. %d functions%s.' % (len(chosen), ', %.1f MB of console code' % (total / 1048576.0) if sizes else ''))
    for a in chosen:
        print('%x %d %d' % (a, marked.get(a, 0), run[a]))
    print('hot_order: %d functions from the windows, %d more from the run; %d chosen%s%s' % (
        len(first), len(rest), len(chosen), ' (%.1f MB)' % (total / 1048576.0) if sizes else '',
        ', %d over the budget left out' % cut if cut else ''), file=sys.stderr)


if __name__ == '__main__':
    main()
