"""inline_hot: the translated functions a stress run calls most, for translate.py's inlining of small hot functions.

    tools/perf/inline_hot.py <PC stress log with ISAAC360_COUNT_CALLS=mark> [--per 60] > tools/recomp/inline_hot.txt

Each scenario's call-count window (stress_rank.py's pairing: the last window before its audit line) gives its top
--per functions by calls a frame; the union, with each function's highest rate, is written most called first.
translate.py inlines those that are small, not hooked and make no tail jumps (their calls stay calls) into the hot
callers of tools/recomp/hot_funcs.txt; the rest it ignores.
"""
import argparse
import re
import sys

AUDIT = re.compile(r'audit (.+?): (\d+) frames; game work')
WINDOW = re.compile(r"calls: a marked window's (\d+) slow frames, totals:")
FUNC = re.compile(r'calls:\s+([\d.]+) a frame (F_[0-9a-f]+)')
LIMITER = ('F_aefe20', 'F_a266a0')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('log')
    ap.add_argument('--per', type=int, default=60)
    args = ap.parse_args()
    sys.stdout.reconfigure(newline='\n')            # the list is committed with LF lines
    best = {}
    cur, last = None, None
    for raw in open(args.log, encoding='utf-8', errors='replace'):
        line = raw.split('> ', 1)[1] if raw.startswith(('printf> ', 'debug> ')) else raw
        m = WINDOW.search(line)
        if m:
            cur = {'frames': int(m.group(1)), 'funcs': []}
            last = cur
            continue
        m = AUDIT.search(line)
        if m:
            if last is not None and m.group(1) not in ('between', 'end') and last['frames']:
                top = sorted(last['funcs'], reverse=True)[:args.per]
                for n, f in top:
                    if f in LIMITER:
                        continue
                    rate = n / last['frames']
                    if rate > best.get(f, (0, ''))[0]:
                        best[f] = (rate, m.group(1).split(' ', 1)[0])
            last = None
            continue
        m = FUNC.search(line)
        if m and cur is not None:
            cur['funcs'].append((float(m.group(1)), m.group(2)))
    print('# The stress test\'s most called translated functions (tools/perf/inline_hot.py over a PC run with')
    print('# ISAAC360_COUNT_CALLS=mark ISAAC360_COUNT_SLOW_MS=0): address, calls a frame at most, in which scenario.')
    print('# translate.py inlines the small ones among them into the hot callers of hot_funcs.txt')
    print('# (ISAAC360_INLINE_LEAVES=0: none).')
    for f, (rate, sid) in sorted(best.items(), key=lambda kv: -kv[1][0]):
        print('%s %8.0f %s' % (f[2:], rate, sid))


if __name__ == '__main__':
    main()
