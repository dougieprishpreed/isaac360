"""stress_rank: the stress test's scenarios (tools/stress_test.lua) ranked from a run's log.

    tools/perf/stress_rank.py <isaac360.log or a PC run's log> [--top N]

Each scenario's audit line (game work and GPU work a frame, average and worst, the frames shown a second and those
over 34 ms), how often a charged weapon's presses fired, and, from a PC run with
ISAAC360_COUNT_CALLS=mark ISAAC360_COUNT_SLOW_MS=0, its call count window: translated calls a frame on the main
thread, less the PC's frame limiter (F_aefe20, F_a266a0), and the console estimate from it (~2,000 calls a console
millisecond: console boots' Hush, 57.6k calls a frame, ran 28.6 ms). With --top N, each scenario's N hottest
functions (the count window's, or with ISAAC360_PROFILE=room its own samples, logged as "audit <name>: its samples")
and its GPU trace's N costliest programs and targets.
"""
import argparse
import re

LIMITER = ('F_aefe20', 'F_a266a0')
CALLS_PER_CONSOLE_MS = 2000.0

AUDIT = re.compile(r'audit (.+?): (\d+) frames; game work ([\d.]+) ms a frame, worst ([\d.]+) .*?the GPU\'s ([\d.]+), '
                   r'worst ([\d.]+)')
WINDOW = re.compile(r'calls: a marked window\'s (\d+) slow frames, totals:')
TOTAL = re.compile(r'calls: ([\d.]+) a frame on the main thread')
FUNC = re.compile(r'calls:\s+([\d.]+) a frame (F_[0-9a-f]+)')
SHOWN = re.compile(r'shown at ([\d.]+) fps, (\d+) frames over 17.5 ms, (\d+) over 34')
FIRED = re.compile(r'stress test: (s\d+) fired (\d+) of (\d+) presses')
SKIP = ('between', 'end')
SAMPLES = re.compile(r'audit (.+?): its samples')
TRACED = re.compile(r'audit (.+?): the next GPU trace is its')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('log')
    ap.add_argument('--top', type=int, default=0)
    args = ap.parse_args()
    audits, windows, fired, samples, traces = [], [], {}, {}, {}
    cur = None
    # a scenario's call counts: the last window dumped before its audit line (its "count: off" comes just before the
    # "audit: between" that logs it; the 600-frame summaries dump partial windows in between)
    last_window, owned = None, {}
    into, tracing = None, None          # the scenario whose samples, or whose GPU trace, the next lines are
    for raw in open(args.log, encoding='utf-8', errors='replace'):
        line = raw.split('> ', 1)[1] if raw.startswith(('printf> ', 'debug> ')) else raw
        line = line.rstrip()
        if into is not None:
            if line.startswith('profile '):
                samples[into].append(line)
                continue
            into = None
        if tracing is not None and line.startswith('gpu trace'):
            traces[tracing].append(line)
            if len(traces[tracing]) > 12:
                tracing = None
            continue
        m = SAMPLES.search(line)
        if m:
            into = m.group(1)
            samples[into] = []
            continue
        m = TRACED.search(line)
        if m:
            tracing = m.group(1)
            traces[tracing] = []
            continue
        m = FIRED.search(line)
        if m:
            fired[m.group(1)] = '%s/%s' % (m.group(2), m.group(3))
            continue
        m = AUDIT.search(line)
        if m:
            if m.group(1) in SKIP:
                continue
            s = SHOWN.search(line)
            audits.append((m.group(1), int(m.group(2)), float(m.group(3)), float(m.group(4)), float(m.group(5)),
                           float(m.group(6)), float(s.group(1)) if s else None, int(s.group(3)) if s else None))
            if last_window is not None:
                owned[len(audits) - 1] = last_window
                last_window = None
            continue
        m = WINDOW.search(line)
        if m:
            cur = {'frames': int(m.group(1)), 'total': 0.0, 'funcs': []}
            windows.append(cur)
            last_window = cur
            continue
        if cur is None:
            continue
        m = TOTAL.search(line)
        if m:
            cur['total'] = float(m.group(1))
            continue
        m = FUNC.search(line)
        if m:
            cur['funcs'].append((float(m.group(1)), m.group(2)))
    rows = []
    for i, a in enumerate(audits):
        name = a[0]
        w = owned.get(i)
        per = est = None
        if w and w['frames']:
            limiter = sum(n for n, f in w['funcs'] if f in LIMITER)
            per = (w['total'] - limiter) / w['frames']
            est = per / CALLS_PER_CONSOLE_MS
        rows.append((name, a, per, est, w))
    rows.sort(key=lambda r: -(r[3] if r[3] is not None else r[1][2]))
    print('%-80s %6s %6s %6s %5s %5s %6s %9s %8s' % ('scenario', 'game', 'worst', 'GPU', 'fps', '>34ms', 'fired',
                                                    'calls/fr', 'console~'))
    for name, a, per, est, w in rows:
        sid = name.split(' ', 1)[0]
        print('%-80s %6.2f %6.1f %6.2f %5s %5s %6s %9s %8s' % (
            name[:80], a[2], a[3], a[4], '%.1f' % a[6] if a[6] is not None else '-',
            a[7] if a[7] is not None else '-', fired.get(sid, ''), '%.0f' % per if per else '-',
            '%.1f ms' % est if est else '-'))
        if not args.top:
            continue
        if w:
            for n, f in [x for x in w['funcs'] if x[1] not in LIMITER][:args.top]:
                print('        %10.0f %s' % (n / w['frames'], f))
        main = [s for s in samples.get(name, []) if s.startswith('profile main:')]
        for s in main[:args.top + 1]:
            print('        ' + s)
        for s in traces.get(name, [])[:args.top + 1]:
            print('        ' + s)


if __name__ == '__main__':
    main()
