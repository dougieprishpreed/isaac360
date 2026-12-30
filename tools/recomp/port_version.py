"""Carries the port from one isaac-ng.exe to the next (a game update): pairs the functions of two versions, votes
on where each data address went, and reports which of the functions the port depends on really changed.

Each function is taken whole (analyze.py's blocks), its instructions with the operands that move between builds
masked: relocated words, and the targets of calls and of jumps out of the function. Functions whose masked code is
the same pair up, first where that code is unique, then through what paired functions name at the same places (calls,
pointers, and the pointer tables behind them: vtables), then by their order between paired neighbours. A changed
function pairs by its place and by how much of its code is left, and its unchanged stretches vote too.

    tools/.venv/Scripts/python tools/recomp/port_version.py --old work/v1_9_7_17/isaac-ng.exe \
        --old-program build/recomp/v17/program.json            writes build/recomp/port_map.json
    ... --addresses FILE        a line for each address in FILE: old, new, how, votes, whether the code is the same
    ... --diff ADDR             the old and new instructions of one function side by side where they differ
"""
import argparse
import bisect
import collections
import difflib
import hashlib
import json
import os
import pickle
import re
from concurrent.futures import ProcessPoolExecutor

import iced_x86 as ix

from port_addresses import Image

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
FC = ix.FlowControl
ENDS = (FC.RETURN, FC.UNCONDITIONAL_BRANCH, FC.INDIRECT_BRANCH, FC.INTERRUPT, FC.EXCEPTION)
BRANCHES = (FC.CALL, FC.UNCONDITIONAL_BRANCH, FC.CONDITIONAL_BRANCH)


def read_functions(args):
    """{start: (hash of the masked code, [masked instruction], [(index, 'c' or 'r', value)])}"""
    path, program = args
    cache = program + '.port.pickle'
    if os.path.exists(cache) and os.path.getmtime(cache) > max(os.path.getmtime(program), os.path.getmtime(__file__)):
        return pickle.load(open(cache, 'rb'))
    img = Image(path)
    prog = json.load(open(program))
    out = {}
    for key, f in prog['functions'].items():
        start = int(key, 16)
        blocks = sorted(set(f['blocks']))
        inside = set(blocks)
        seen = {}
        for b in blocks:
            for ins in ix.Decoder(32, img.code(b, 0x4000), ip=b):
                if ins.ip in seen or (ins.ip != b and ins.ip in inside):
                    break
                seen[ins.ip] = ins
                if ins.flow_control in ENDS or ins.code == ix.Code.INVALID:
                    break
        order = sorted(seen)
        index = {ip: i for i, ip in enumerate(order)}
        masked, names = [], []
        for i, ip in enumerate(order):
            ins = seen[ip]
            raw = bytearray(img.code(ip, ins.len))
            tail = b''
            near = ins.flow_control in BRANCHES and ins.op0_kind == ix.OpKind.NEAR_BRANCH32
            if near:
                target = ins.near_branch_target
                raw = bytearray(str(ins.mnemonic).encode())   # short and near forms of a jump are one
                if target in index and ins.flow_control != FC.CALL:
                    tail = b'>%d' % (index[target] - i)
                else:
                    tail = b'>f'
                    names.append((i, 'c', target))
            else:
                k = 0
                while k < ins.len:
                    if ip + k in img.relocs:
                        names.append((i, 'r', img.u32(ip + k)))
                        raw[k:k + 4] = b'\0\0\0\0'
                        k += 4
                    else:
                        k += 1
            masked.append(bytes(raw) + tail)
        out[start] = (hashlib.sha1(b'|'.join(masked)).hexdigest(), masked, names)
    pickle.dump(out, open(cache, 'wb'), -1)
    return out


class Port:
    def __init__(self, old, new, olds, news):
        self.old, self.new, self.olds, self.news = old, new, olds, news
        self.pairs, self.back, self.how = {}, {}, {}
        self.votes = collections.defaultdict(collections.Counter)       # old address -> {new address: votes}
        self.visited = set()
        self.queue = collections.deque()

    def pair(self, a, b, how):
        if a in self.pairs or b in self.back or a not in self.olds or b not in self.news:
            return False
        self.pairs[a], self.back[b], self.how[a] = b, a, how
        self.queue.append(a)
        return True

    def tables(self, a, b):
        """Two data addresses named at the same place: a run of code pointers at both (a vtable) pairs in order."""
        k = 0
        while k < 1024 and a + k in self.old.relocs and b + k in self.new.relocs:
            x, y = self.old.u32(a + k), self.new.u32(b + k)
            if x not in self.olds or y not in self.news:
                break
            self.suggest[x][y] += 1
            k += 4

    def names_of(self, a):
        """[(old value, new value, kind)] at the same places of a pair, through its unchanged stretches."""
        (ha, ma, na), (hb, mb, nb) = self.olds[a], self.news[self.pairs[a]]
        if ha == hb:
            return [(x[2], y[2], x[1]) for x, y in zip(na, nb)]
        da = collections.defaultdict(list)
        db = collections.defaultdict(list)
        for i, kind, v in na:
            da[i].append((kind, v))
        for i, kind, v in nb:
            db[i].append((kind, v))
        out = []
        for tag, i0, i1, j0, j1 in difflib.SequenceMatcher(None, ma, mb, autojunk=False).get_opcodes():
            if tag != 'equal' or i1 - i0 < 4:
                continue
            for k in range(i1 - i0):
                out += [(x[1], y[1], x[0]) for x, y in zip(da.get(i0 + k, []), db.get(j0 + k, []))]
        return out

    def flow(self):
        """Votes from every pair not read yet; new pairs where the votes for a function agree."""
        while True:
            self.suggest = collections.defaultdict(collections.Counter)
            while self.queue:
                a = self.queue.popleft()
                if a in self.visited:
                    continue
                self.visited.add(a)
                same = self.olds[a][0] == self.news[self.pairs[a]][0]
                for x, y, kind in self.names_of(a):
                    self.votes[x][y] += 2 if same else 1
                    if x in self.olds and y in self.news:
                        self.suggest[x][y] += 1
                    elif kind == 'r' and x in self.old.relocs and y in self.new.relocs:
                        if (x, y) not in self.seen_tables:
                            self.seen_tables.add((x, y))
                            self.tables(x, y)
            added = 0
            for x, c in self.suggest.items():
                if x in self.pairs:
                    continue
                y, n = c.most_common(1)[0]
                if n * 2 > sum(c.values()):
                    same = self.olds[x][0] == self.news[y][0]
                    if same or self.likeness(x, y) > 0.5 or n >= 3:
                        added += self.pair(x, y, 'named, same code' if same else 'named')
            if not added:
                return

    seen_tables = set()

    def likeness(self, a, b):
        ma, mb = self.olds[a][1], self.news[b][1]
        if max(len(ma), len(mb)) > 3 * min(len(ma), len(mb)) + 8:
            return 0.0
        ca, cb = collections.Counter(ma), collections.Counter(mb)
        return 2.0 * sum((ca & cb).values()) / (len(ma) + len(mb))

    def neighbours(self):
        """Between two paired neighbours, functions pair in order: the same code, or the closest."""
        so, sn = sorted(self.olds), sorted(self.news)
        anchors = sorted(self.pairs.items())
        # the anchors that keep their order (the longest increasing run), so a stray pair can't bound a gap
        tails, prev, at = [], {}, []
        for o, n in anchors:
            k = bisect.bisect_left(tails, n)
            prev[(o, n)] = at[k - 1] if k else None
            if k == len(tails):
                tails.append(n)
                at.append((o, n))
            else:
                tails[k] = n
                at[k] = (o, n)
        run, x = [], at[-1] if at else None
        while x:
            run.append(x)
            x = prev[x]
        run.reverse()
        added = 0
        for (oa, na), (ob, nb) in zip(run, run[1:]):
            mo = [x for x in so[bisect.bisect_right(so, oa):bisect.bisect_left(so, ob)] if x not in self.pairs]
            mn = [x for x in sn[bisect.bisect_right(sn, na):bisect.bisect_left(sn, nb)] if x not in self.back]
            if not mo or not mn or len(mo) * len(mn) > 40000:
                continue
            sm = difflib.SequenceMatcher(None, [self.olds[x][0] for x in mo], [self.news[x][0] for x in mn], autojunk=False)
            for tag, i0, i1, j0, j1 in sm.get_opcodes():
                if tag == 'equal':
                    for k in range(i1 - i0):
                        added += self.pair(mo[i0 + k], mn[j0 + k], 'neighbours, same code')
                elif tag == 'replace':
                    j = j0
                    for i in range(i0, i1):
                        best = max(((self.likeness(mo[i], mn[q]), -q) for q in range(j, j1)), default=(0, 0))
                        if best[0] > 0.6:
                            added += self.pair(mo[i], mn[-best[1]], 'neighbours, %d%% alike' % (best[0] * 100))
                            j = -best[1] + 1
        return added

    def run(self):
        by_old, by_new = collections.defaultdict(list), collections.defaultdict(list)
        for a, f in self.olds.items():
            by_old[f[0]].append(a)
        for b, f in self.news.items():
            by_new[f[0]].append(b)
        for h, xs in by_old.items():
            if len(xs) == 1 and len(by_new.get(h, [])) == 1 and len(self.olds[xs[0]][1]) >= 6:
                self.pair(xs[0], by_new[h][0], 'same code')
        print('%d of %d functions: the same code, found once' % (len(self.pairs), len(self.olds)))
        for _ in range(8):
            self.flow()
            n = len(self.pairs)
            if not self.neighbours():
                break
            print('%d after what they name, %d after their neighbours' % (n, len(self.pairs)))
        self.flow()

    def data(self, va):
        """(new address, votes for it, votes against, how) of a data address, or None."""
        if self.votes.get(va):
            c = self.votes[va]
            y, n = c.most_common(1)[0]
            return y, n, sum(c.values()) - n, 'named'
        # not named itself: the nearest named addresses on both sides, moved by the same amount
        keys = self.keys
        k = bisect.bisect_left(keys, va)
        lo, hi = keys[k - 1] if k else None, keys[k] if k < len(keys) else None
        moves = [(self.votes[x].most_common(1)[0][0] - x, abs(va - x)) for x in (lo, hi) if x is not None]
        if len(moves) == 2 and moves[0][0] == moves[1][0]:
            return va + moves[0][0], 0, 0, 'between neighbours %d and %d bytes away' % (moves[0][1], moves[1][1])
        return None


def show_diff(port, a, context=3):
    b = port.pairs.get(a)
    if b is None:
        print('%08x: no pair' % a)
        return
    fmt = ix.Formatter(ix.FormatterSyntax.INTEL)

    def lines(img, prog_blocks, start):
        inside = set(prog_blocks)
        seen = {}
        for blk in sorted(inside):
            for ins in ix.Decoder(32, img.code(blk, 0x4000), ip=blk):
                if ins.ip in seen or (ins.ip != blk and ins.ip in inside):
                    break
                seen[ins.ip] = '%08x %s' % (ins.ip, fmt.format(ins))
                if ins.flow_control in ENDS or ins.code == ix.Code.INVALID:
                    break
        return [seen[k] for k in sorted(seen)]
    la = lines(port.old, port.old_blocks['%08x' % a]['blocks'], a)
    lb = lines(port.new, port.new_blocks['%08x' % b]['blocks'], b)
    print('=== %08x -> %08x (%s): %d and %d instructions' % (a, b, port.how[a], len(la), len(lb)))
    sm = difflib.SequenceMatcher(None, port.olds[a][1], port.news[b][1], autojunk=False)
    for tag, i0, i1, j0, j1 in sm.get_opcodes():
        if tag == 'equal':
            continue
        print('  --- %s' % tag)
        for x in la[max(0, i0 - context):i0]:
            print('      ' + x)
        for x in la[i0:i1]:
            print('    - ' + x)
        for x in lb[j0:j1]:
            print('    + ' + x)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--old', required=True)
    ap.add_argument('--old-program', required=True)
    ap.add_argument('--new', default=os.path.join(ROOT, 'game', 'isaac-ng.exe'))
    ap.add_argument('--new-program', default=os.path.join(ROOT, 'build', 'recomp', 'program.json'))
    ap.add_argument('--out', default=os.path.join(ROOT, 'build', 'recomp', 'port_map.json'))
    ap.add_argument('--addresses')
    ap.add_argument('--diff', action='append', default=[])
    args = ap.parse_args()
    with ProcessPoolExecutor(2) as pool:
        olds, news = pool.map(read_functions, [(args.old, args.old_program), (args.new, args.new_program)])
    port = Port(Image(args.old), Image(args.new), olds, news)
    port.run()
    port.keys = sorted(k for k in port.votes if k not in olds)
    same = sum(olds[a][0] == news[b][0] for a, b in port.pairs.items())
    print('%d of %d functions paired, %d with the same code; %d new functions left' % (
        len(port.pairs), len(olds), same, len(news) - len(port.pairs)))
    json.dump({'functions': {'%08x' % a: ['%08x' % b, port.how[a], olds[a][0] == news[b][0]]
                             for a, b in sorted(port.pairs.items())},
               'data': {'%08x' % k: ['%08x' % port.data(k)[0], port.data(k)[1], port.data(k)[2]] for k in port.keys}},
              open(args.out, 'w'))
    if args.addresses:
        for tok in re.findall(r'0x([0-9a-fA-F]+)', open(args.addresses).read()):
            va = int(tok, 16)
            if va in port.pairs:
                b = port.pairs[va]
                print('%08x -> %08x  function  %-10s %s' % (
                    va, b, 'same' if olds[va][0] == news[b][0] else 'CHANGED %d%%' % (port.likeness(va, b) * 100), port.how[va]))
            elif va in olds:
                print('%08x -> ?         function  NOT PAIRED' % va)
            else:
                d = port.data(va)
                print('%08x -> %s  data  %s' % (va, '%08x' % d[0] if d else '?       ', '%d for, %d against, %s' % d[1:] if d else ''))
    if args.diff:
        port.old_blocks = json.load(open(args.old_program))['functions']
        port.new_blocks = json.load(open(args.new_program))['functions']
        for x in args.diff:
            show_diff(port, int(x, 16))


if __name__ == '__main__':
    main()
