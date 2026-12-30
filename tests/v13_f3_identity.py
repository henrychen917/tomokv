"""Compare the shipping release pair offline. Reuse F2's disassembly and DWARF reader."""
import argparse
from collections import Counter
import gzip
from pathlib import Path

from v13_f2_identity import image
from v13_r0_identity import IMAGES, LOCKS, require


def compare_layout(pre, post):
    require(pre.keys() == post.keys(), 'incomplete inventory')
    for name, old in pre.items():
        new = post[name]
        if old == new:
            continue
        _, record = name.split('::')
        a, b = old['members'], new['members']
        require(old['alignment'] == new['alignment'], name)
        if record == 'Server':
            require(a == b[:-1] and b[-1][2] == 'scatter_memory_', name)
            detail = b[-1]
        elif record == 'IoLoop':
            i = next(i for i, m in enumerate(a) if m[2] == 'scatter_pool_')
            require(a[:i] == b[:i] and a[i][0] == b[i][0] and a[i][2] == b[i][2], name)
            require([m[1:] for m in a[i + 1:]] == [m[1:] for m in b[i + 1:]], name)
            drift = Counter(y[0] - x[0] for x, y in zip(a[i + 1:], b[i + 1:]))
            detail = ('pool', a[i], b[i], 'following offsets', dict(drift))
        else:
            raise ValueError('unexpected layout change in ' + name)
        print(name, old['size'], '->', new['size'], detail)
    print('locked layouts identical', len(IMAGES) * len(LOCKS))


def status(a, b):
    if a is None:
        return 'added'
    if b is None:
        return 'removed'
    if a[2] != b[2]:
        return 'changed'
    return 'identical' if a[:2] == b[:2] else 'moved'


def controls():
    original = (1, 1, b'\x90')
    require(status(original, (1, 1, b'\xcc')) == 'changed', 'lost instruction mutation')
    require(status(original, None) == 'removed', 'lost deletion')
    before = dict(size=8, alignment=8, members=[(0, 4, 'member')])
    try:
        compare_layout({'tomo::Client': before},
                       {'tomo::Client': dict(before, members=[(1, 4, 'member')])})
    except ValueError:
        return
    raise ValueError('missed displacement')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('pre', type=Path)
    parser.add_argument('post', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    controls()
    before, old = image(args.pre)
    after, new = image(args.post)
    totals = Counter()
    fields = ['pc', 'bytes', 'sha256', 'instructions', 'line_offset', 'page_offset', 'source']

    def row(data):
        return (hex(data[0]), *data[1:]) if data else ('-',) * len(fields)

    with gzip.open(args.output, 'wt') as out:
        print('section', 'symbol', 'binding', 'visibility', 'instance', 'status',
              *(arm + '_' + f for arm in ['pre', 'post'] for f in fields), sep='\t', file=out)
        for key in sorted(before.keys() | after.keys()):
            a, b = before.get(key), after.get(key)
            result = status(a, b)
            totals[result] += 1
            print(*key, result, *row(a), *row(b), sep='\t', file=out)
    print('STT_FUNC', len(before), len(after), dict(totals))
    compare_layout(old, new)


if __name__ == '__main__':
    main()
