"""Resolve the R0 differ's nearest-label offsets and inventory the m47 path.

Use v13_r0_native.extract with --emit-relocs sidecars first. The only new
emitting unit on the facts edge must be the standalone boot reader.
"""
import argparse
import ast
from bisect import bisect_left
from collections import Counter
import csv
import gzip
from pathlib import Path
import re
import subprocess

import v13_r0_native as native
from v13_r0_identity import sections


def require(ok, message):
    if not ok:
        raise ValueError(message)


def compare(before, after, report):
    old, new = native.extract(before), native.extract(after)
    add, drop = new[1] - old[1], old[1] - new[1]
    print('emitting units added', add, 'removed', drop, flush=True)
    require(add == {'src/core/hw_facts.h': 1} and not drop, 'unreviewed emitting unit')
    # The parent differ requires matched counts. Subtract only the reviewed
    # extra TU from that census, retaining every emitted symbol on both sides.
    native.compare(report, old, (new[0], new[1] - add, new[2]))


class Data:
    def __init__(self, path):
        _, self.pc, *_, self.ro = next(v for v in sections(path).values() if v[0] == '.rodata')
        names = subprocess.check_output(['nm', '-n', path], text=True)
        self.labels = {r[-1]: int(r[0], 16) for line in names.splitlines()
                       if len(r := line.split()) == 3}

    def load(self, ref):
        label, offset = ref.split('+')
        dest = self.labels[label] + int(offset, 0)
        start = dest - self.pc
        require(0 <= start <= len(self.ro) - 64, ref)
        return dest, self.ro[start:start+64]


def literals(before, after, report):
    old, new = Data(before), Data(after)
    counts = Counter()
    destinations = set(), set()
    for line in report.with_suffix('.targets').read_text().splitlines():
        if not line.startswith(' '):
            symbol = line.split('\t')[-1]
            continue
        a, b = map(ast.literal_eval, line.split(' -> '))
        require(a[:2] == b[:2] and a[2][0] == b[2][0] == 'label', line)
        x, u = old.load(a[2][1])
        y, v = new.load(b[2][1])
        n = next((i for i in range(64) if u[i] != v[i]), 64)
        counts[n] += 1
        destinations[0].add(x)
        destinations[1].add(y)
        print('reference', symbol, a[0], hex(x), hex(y), 'equal bytes', n)
    print('anonymous references by matching byte count', counts)
    return destinations


def disassembly(path, destinations):
    pcs = []
    with subprocess.Popen(['objdump', '-dw', path], stdout=subprocess.PIPE) as proc:
        for line in proc.stdout:
            if b':\t' not in line:
                continue
            pc, _, asm = line.decode().strip().split('\t')
            pcs.append(int(pc[:-1], 16))
            if '%rip' in asm and (match := re.search(r'# ([0-9a-f]+) ', asm)):
                if int(match[1], 16) in destinations:
                    print('operand', path, hex(pcs[-1]), asm)
        require(not proc.wait(), 'objdump failed')
    return sorted(pcs)


def hot(before, after, report, destinations):
    # R0L2 addresses differ from the historical Listeners ledger. Join on
    # exact image, CU and symbol, including clones with the same spelling.
    historical = Path(__file__).resolve().parents[1]/'tests/fixtures/listener-symbols.tsv.gz'
    with gzip.open(historical, 'rt') as ledger:
        required = {(r['section'], r['source'], r['cu'], r['Listeners_symbol']): r['m47']
                    for r in csv.DictReader(ledger, delimiter='\t') if r['m47'] in ('selected', 'possible')}
    require(Counter(required.values()) == {'selected': 118, 'possible': 269}, 'm47 census')
    old, new = disassembly(before, destinations[0]), disassembly(after, destinations[1])
    counts = Counter()
    with report.with_suffix('.tsv').open() as source, report.with_suffix('.m47').open('w') as out:
        print('group', 'status', 'source', 'unit', 'symbol', 'pre_pc', 'pre_line', 'pre_page', 'pre_insns',
              'post_pc', 'post_line', 'post_page', 'post_insns', sep='\t', file=out)
        for row in csv.DictReader(source, delimiter='\t'):
            match = re.search('xshard_execute|xshard_prepare|r7_parse_and_dispatch|next_is_mset|'
                              'wait_for_mset_pair|read_local_command_is_precise_mset|'
                              'execute_mset|atomic_install|scatter_post', row['symbol'])
            key = tuple(row[k] for k in ('section', 'source', 'unit', 'symbol'))
            groups = [match[0]] if match else []
            if key in required:
                groups.append('Listeners-' + required.pop(key))
            if not groups:
                continue
            fields = []
            for side, pcs in [('pre', old), ('post', new)]:
                if row[side+'_pc'] == '-':
                    fields.extend(['-'] * 4)
                    continue
                pc, size = int(row[side+'_pc'], 16), int(row[side+'_size'])
                count = bisect_left(pcs, pc + size) - bisect_left(pcs, pc)
                fields.extend([hex(pc), pc % 64, pc % 4096, count])
            for label in groups:
                counts[label, row['status'], fields[3] == fields[7]] += 1
                print(label, row['status'], row['source'], row['unit'], row['symbol'],
                      *fields, sep='\t', file=out)
    require(not required, 'unmatched historical symbol')
    for (group, status, equal), count in sorted(counts.items()):
        print(group, status, 'equal static count', equal, count)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('before', 'after', 'report'):
        parser.add_argument(arg, type=Path)
    parser.add_argument('--reuse', action='store_true', help='use existing .tsv and .targets')
    args = parser.parse_args()
    if not args.reuse:
        compare(args.before, args.after, args.report)
    targets = literals(args.before, args.after, args.report)
    hot(args.before, args.after, args.report, targets)
