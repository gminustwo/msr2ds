"""The Japanese game's addresses for the North American game's: release_map_japan.inc, the table msr-native
(native/runtime/release.c) and build_module.py translate the port's addresses with.

The port names the game's code and data as the North American game (CTR-P-A9AE) has them; the European game's are the
same. The Japanese game (CTR-P-A9AJ) is another build of the same code: its text is 4260 bytes longer, and its
read-only data, data and bss sit about 0x1000 higher, by amounts that change along the way. This tool, for a
developer with both games' code (ctr.py's output from each dump), finds where each address went:

  1. functions: each one's instructions (the recompiler's analysis, analyze.py) with branch targets left out, in
     address order; the two lists lined up (difflib), so a function that is the same in both maps whole, its literal
     pools included;
  2. code the Japanese game changed: between two functions matched in step 1, the instructions of both games lined
     up the same way, one by one;
  3. data: the literal pools of the functions matched in step 1, word by word: where the North American one holds an
     address in its read-only data, data or bss, the Japanese one holds that address's counterpart;
  4. release_map_manual.txt: addresses found by hand, over the rest.

Consecutive addresses that moved by the same amount make one range. An address between two ranges that moved by
different amounts has no counterpart (the code or data there changed): msr_addr gives 0 for it. The table holds
addresses only, nothing of the game.

Usage:
  python release_map.py <usa dir> <japan dir> [--check FILE...]
      writes release_map_japan.inc beside this script; --check lists the hard-coded addresses in those files with
      how each one maps (the port's sources: whether every address it uses has a counterpart)
"""
import argparse
import bisect
import collections
import difflib
import hashlib
import json
import pathlib
import pickle
import re
import struct
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
OUT = HERE / 'release_map_japan.inc'
MANUAL = HERE / 'release_map_manual.txt'


class Game:
    def __init__(self, directory, north_american=True):
        d = pathlib.Path(directory)
        self.code = (d / 'code.bin').read_bytes()
        self.layout = json.loads((d / 'layout.json').read_text())
        lay = self.layout
        self.text = (lay['text']['address'], lay['text']['address'] + lay['text']['size'])
        self.data = (lay['rodata']['address'], lay['data']['address'] + lay['data']['size'] + lay['bss_size'])
        cache = d / 'release_map_analysis.pickle'   # (the analysis takes a minute; kept beside the code)
        if cache.exists():
            self.insns, self.entries = pickle.loads(cache.read_bytes())
        else:
            import analyze
            an = analyze.Analyzer(self.code, lay)
            an.extra_files = []
            if not north_american:   # (extra_entries.txt names the North American game's addresses: left out)
                an.translate = lambda address: None
            an.run()
            self.insns = {k: (v['size'], v['kind'], v['mnemonic'], v['op_str'],
                              [t[0] for t in v['targets']] + [c[0] for c in v['calls']]) for k, v in an.insns.items()}
            self.entries = sorted(an.entries)
            cache.write_bytes(pickle.dumps((self.insns, self.entries)))
        by_addr = {}
        for (a, thumb), rec in self.insns.items():
            by_addr.setdefault(a, (thumb, rec))
        self.addrs = sorted(by_addr)
        self.by_addr = by_addr

    def word(self, addr):
        off = addr - self.text[0]
        return struct.unpack_from('<I', self.code, off)[0] if 0 <= off <= len(self.code) - 4 else None

    def normalized(self, a):
        thumb, (size, kind, mnem, ops, targets) = self.by_addr[a]
        if kind in ('call', 'jump', 'cjump') and targets:
            return '%d %s <target>' % (thumb, mnem)
        return '%d %s %s' % (thumb, mnem, ops)

    def functions(self):
        """(start, end, fingerprint): each entry's instructions up to the next entry, in address order."""
        starts = sorted({a for a, t in self.entries})
        out = []
        for i, s in enumerate(starts):
            end = starts[i + 1] if i + 1 < len(starts) else self.text[1]
            lo, hi = bisect.bisect_left(self.addrs, s), bisect.bisect_left(self.addrs, end)
            h = hashlib.sha1()
            for a in self.addrs[lo:hi]:
                h.update(('%x %s;' % (a - s, self.normalized(a))).encode())
            out.append((s, end, h.hexdigest()))
        return out

    def instructions(self, lo, hi):
        i, j = bisect.bisect_left(self.addrs, lo), bisect.bisect_left(self.addrs, hi)
        return self.addrs[i:j]


def build_map(usa, jpn):
    fu, fj = usa.functions(), jpn.functions()
    sm = difflib.SequenceMatcher(None, [f[2] for f in fu], [f[2] for f in fj], autojunk=False)
    pairs = []
    for blk in sm.get_matching_blocks():
        pairs += [(fu[blk.a + k], fj[blk.b + k]) for k in range(blk.size)]
    print('functions: %d and %d, %d the same (%.1f%%)' % (len(fu), len(fj), len(pairs), 100.0 * len(pairs) / len(fu)))
    segments = []   # (usa start, usa end, delta): code that has a counterpart
    exact_bytes = 0
    for (su, eu, _), (sj, ej, _) in pairs:
        if eu - su == ej - sj:
            segments.append((su, eu, sj - su))
            exact_bytes += eu - su
    # step 2: between consecutive matched pairs, instruction by instruction
    fuzzy = 0
    prev_u, prev_j = usa.text[0], jpn.text[0]
    for (su, eu, _), (sj, ej, _) in pairs + [((usa.text[1], usa.text[1], ''), (jpn.text[1], jpn.text[1], ''))]:
        if su > prev_u and sj >= prev_j:
            au, aj = usa.instructions(prev_u, su), jpn.instructions(prev_j, sj)
            if au and aj and len(au) * len(aj) < 4e8:
                m = difflib.SequenceMatcher(None, [usa.normalized(a) for a in au], [jpn.normalized(a) for a in aj],
                                            autojunk=False)
                for blk in m.get_matching_blocks():
                    for k in range(blk.size):
                        a, b = au[blk.a + k], aj[blk.b + k]
                        size = usa.by_addr[a][1][0]
                        segments.append((a, a + size, b - a))
                        fuzzy += size
        prev_u, prev_j = max(prev_u, eu), max(prev_j, ej)
    print('code: %d of %d bytes in the same functions, %d more instruction by instruction' % (
        exact_bytes, usa.text[1] - usa.text[0], fuzzy))
    # step 3: data, from the literal pools of the same functions
    votes = collections.defaultdict(collections.Counter)
    for (su, eu, _), (sj, ej, _) in pairs:
        if eu - su != ej - sj:
            continue
        for a in range(su, eu, 4):
            if a in usa.by_addr or a + 2 in usa.by_addr:
                continue
            wu, wj = usa.word(a), jpn.word(a - su + sj)
            if wu is None or wj is None or wu == wj:
                continue
            if usa.data[0] <= wu < usa.data[1] and jpn.data[0] <= wj < jpn.data[1]:
                votes[wu][wj - wu] += 1
    data = {}
    for wu, c in votes.items():
        (delta, n), = c.most_common(1)
        if n * 2 > sum(c.values()):
            data[wu] = delta
    print('data: %d addresses seen' % len(data))
    return segments, [(a, a + 1, d) for a, d in data.items()]


def ranges(segments, join):
    """(lo, hi, delta) over segments: consecutive ones that moved alike, joined across a gap up to `join` bytes when
    the ones on both sides moved alike."""
    out = []
    for lo, hi, d in sorted(segments):
        if out and out[-1][2] == d and lo - out[-1][1] <= join:
            out[-1][1] = max(out[-1][1], hi)
        elif out and lo < out[-1][1]:
            continue   # (overlapping another delta: the first one found stays)
        else:
            out.append([lo, hi, d])
    return out


def manual():
    entries = []
    if MANUAL.exists():
        for line in MANUAL.read_text().splitlines():
            line = line.split('#')[0].split()
            if len(line) >= 2:
                usa, jpn = int(line[0], 16), int(line[1], 16)
                size = int(line[2], 16) if len(line) > 2 else 4
                entries.append((usa, usa + size, jpn - usa))
    return entries


def table(code, data):
    text = ranges(code, 0x800)
    dat = ranges(data, 0x10000)
    over = manual()
    rows = []
    for lo, hi, d in text + dat:
        for mlo, mhi, _ in over:   # the manual entries win: cut what they cover out of the others
            if mlo < hi and lo < mhi:
                if lo < mlo:
                    rows.append((lo, mlo, d))
                lo = max(lo, mhi)
        if lo < hi:
            rows.append((lo, hi, d))
    rows += over
    return sorted(rows)


def lookup(rows, a):
    i = bisect.bisect_right([r[0] for r in rows], a) - 1
    if i >= 0 and rows[i][0] <= a < rows[i][1]:
        return a + rows[i][2]
    return None


def write(rows):
    lines = ['/* Generated by tools/msr/recomp/release_map.py from the North American and Japanese games\' code (and',
             '   release_map_manual.txt): the Japanese game\'s address for each North American one, as ranges {start, end,',
             '   the difference}. msr-native (native/runtime/release.c) and build_module.py read it. Addresses only. */']
    lines += ['{0x%08Xu, 0x%08Xu, %d},' % r for r in rows]
    OUT.write_text('\n'.join(lines) + '\n')
    print('%s: %d ranges' % (OUT.name, len(rows)))


def read_table(path=OUT):
    return [(int(a, 16), int(b, 16), int(c)) for a, b, c in
            re.findall(r'\{0x([0-9A-F]+)u, 0x([0-9A-F]+)u, (-?\d+)\}', pathlib.Path(path).read_text())]


def check(rows, files, usa, jpn):
    """The hard-coded game addresses in the port's sources, and their counterparts: for an instruction, whether the
    Japanese game has the same one there (branch targets left out)."""
    pattern = re.compile(r'0x([1-7][0-9A-Fa-f]{5})\b')
    missing = differ = 0
    for path in files:
        for n, line in enumerate(open(path, encoding='utf-8', errors='replace'), 1):
            code = line.split('//')[0]
            for m in pattern.finditer(code):
                a = int(m.group(1), 16)
                b = lookup(rows, a)
                where = '%s:%d: 0x%06X' % (pathlib.Path(path).name, n, a)
                if b is None:
                    missing += 1
                    print(where + ' has no counterpart')
                elif a in usa.by_addr and (b not in jpn.by_addr or usa.normalized(a) != jpn.normalized(b)):
                    differ += 1
                    print(where + ' -> 0x%06X, another instruction there' % b)
    print('%d without a counterpart, %d with another instruction' % (missing, differ))


def main():
    p = argparse.ArgumentParser()
    p.add_argument('usa')
    p.add_argument('japan')
    p.add_argument('--check', nargs='*', default=[])
    args = p.parse_args()
    usa, jpn = Game(args.usa), Game(args.japan, north_american=False)
    if usa.layout.get('program_id', '00040000001BB200') != '00040000001BB200' or \
            jpn.layout.get('program_id', '00040000001BFC00') != '00040000001BFC00':
        sys.exit('The first folder must hold the North American game\'s code, the second the Japanese game\'s.')
    rows = table(*build_map(usa, jpn))
    write(rows)
    if args.check:
        check(rows, args.check, usa, jpn)


if __name__ == '__main__':
    main()
