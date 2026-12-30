"""Offline F2 release inventory, including local clones, aliases and changed layouts."""
import argparse
from array import array
from bisect import bisect_left
from collections import Counter
import gzip
from pathlib import Path
import subprocess

from v13_f1_identity import inventory
import v13_r0_identity as elf


def instructions(path):
    # Use the actual linked code, including cold sections. Count instruction
    # starts within each ELF symbol range so aliases get their own receipt.
    addresses = array('Q')
    with subprocess.Popen(['objdump', '-dw', path], stdout=subprocess.PIPE) as dis:
        for line in dis.stdout:
            pc, separator, _ = line.partition(b':\t')
            if separator:
                addresses.append(int(pc, 16))
        elf.require(dis.wait() == 0, 'objdump failed')
    elf.require(addresses and all(a <= b for a, b in zip(addresses, addresses[1:])),
                'instruction address order')
    return addresses


def image(path):
    functions = inventory(path)
    owner = elf.translation_units(path)
    insns = instructions(path)
    for key, (pc, size, digest) in functions.items():
        count = bisect_left(insns, pc + size) - bisect_left(insns, pc)
        functions[key] = (pc, size, digest, count, pc % 64, pc % 4096, owner(pc)[1])
    return functions, elf.layout(path, 'ExLoop')


def compare_layout(pre, post):
    elf.require(pre.keys() == post.keys(), 'incomplete inventory')
    for name, old in pre.items():
        new = post[name]
        if old == new:
            continue
        ns, record = name.split('::')
        elf.require(old['alignment'] == new['alignment'], name)
        if record == 'Server' and 'strict' not in ns:
            prefix = old['members']
            tail = ['pressure_edges_', 'pressure_waiters_']
        elif record == 'IoLoop':
            prefix = old['members'][:-2]
            elf.require([m[2] for m in old['members'][-2:]] ==
                        ['capacity_waiters_', 'capacity_refused_'], name)
            tail = ['multi_wait_', 'multi_barrier_', 'capacity_waiters_', 'capacity_turn_',
                    'capacity_cancelled_', 'capacity_refused_']
        else:
            raise ValueError('unexpected layout change in ' + name)
        elf.require(new['members'][:len(prefix)] == prefix and
                    [m[2] for m in new['members'][len(prefix):]] == tail, name)
        print(name, old['size'], '->', new['size'], new['members'][len(prefix):])
    print('locked layouts identical', len(elf.IMAGES) * len(elf.LOCKS))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('pre', type=Path)
    parser.add_argument('post', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    before, old = image(args.pre)
    after, new = image(args.post)
    compare_layout(old, new)
    totals = Counter()
    fields = ['pc', 'bytes', 'sha256', 'instructions', 'line_offset', 'page_offset', 'source']
    with gzip.open(args.output, 'wt') as out:
        print('section', 'symbol', 'binding', 'visibility', 'instance', 'status',
              *(arm + '_' + f for arm in ['pre', 'post'] for f in fields), sep='\t', file=out)
        for key in sorted(before.keys() | after.keys()):
            a, b = before.get(key), after.get(key)
            status = ('added' if not a else 'removed' if not b else
                      'identical' if a[:3] == b[:3] else 'moved' if a[2] == b[2] else 'changed')
            totals[status] += 1
            def row(data):
                return (hex(data[0]), *data[1:]) if data else ('-',) * len(fields)
            print(*key, status, *row(a), *row(b), sep='\t', file=out)
    print('STT_FUNC', len(before), len(after), dict(totals))


if __name__ == '__main__':
    main()
