"""Report every non-identical layout and audit the exact Server reserve split."""
import sys
from pathlib import Path

from v13_r0_identity import IMAGES, layout, require


def verify(pre, post):
    before = layout(pre, 'ExLoop')
    after = layout(post, 'ExLoop')
    changed = {key for key in before if before[key] != after[key]}
    require(before.keys() == after.keys(), 'unmatched record')
    require(changed == {f'{ns}::Server' for ns in IMAGES}, sorted(changed))
    for key in sorted(changed):
        a, b = before[key], after[key]
        reserve, = [r for r in a['members'] if r[2] == 'reserved_control_']
        start, size, _ = reserve
        pointer, tail = [r for r in b['members'] if r[2] in ('dispatch_', 'reserved_control_')]
        print(key, 'before', reserve, 'after', pointer, tail)
        require(pointer[:2] == (start, 8) and tail[:2] == (start + 8, size - 8), key)
        pos = a['members'].index(reserve)
        expected = a['members'][:pos] + [pointer, tail] + a['members'][pos + 1:]
        require({**a, 'members': expected} == b, 'unexpected layout delta in ' + key)
    print(len(before), 'sizes and alignments unchanged,',
          len(before) - len(changed), 'identical records, all prior live offsets unchanged')


if __name__ == '__main__':
    verify(*map(Path, sys.argv[1:]))
