"""Compare both release images without running the server. Include clones and aliases."""
from collections import Counter
from pathlib import Path
import argparse
import gzip
import v13_r0_identity as elf
from v13_r0_absence import compare


def inventory(path):
    image = elf.sections(path)
    sizes = {name: size for name, _, size, _, _, _ in image.values()
             if name in ('.text', '.tomokv_strict.text')}
    print(path.name, elf.file_sha(path), sizes)
    records = {}
    repeated = Counter()
    for symbol, pc, size, index, binding, visibility in elf.functions(path):
        section, base, _, _, _, data = image[index]
        body = data[pc-base:pc-base+size]
        elf.require(len(body) == size, symbol)
        key = (section, symbol, binding, visibility)
        repeated[key] += 1
        records[key + (repeated[key],)] = (pc, size, elf.digest(body))
    return records


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('pre', type=Path)
    parser.add_argument('post', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    pre, post = inventory(args.pre), inventory(args.post)
    counts = Counter()
    with gzip.open(args.output, 'wt') as out:
        print('section', 'symbol', 'binding', 'visibility', 'instance', 'status',
              'pre_pc', 'pre_bytes', 'pre_sha256', 'post_pc', 'post_bytes', 'post_sha256',
              sep='\t', file=out)
        for key in sorted(pre.keys() | post.keys()):
            a, b = pre.get(key), post.get(key)
            result = ('added' if not a else 'removed' if not b else
                      'identical' if a == b else 'moved' if a[2] == b[2] else 'changed')
            counts[result] += 1
            def fields(record):
                return (hex(record[0]), *record[1:]) if record else ('-', '-', '-')
            print(*key, result, *fields(a), *fields(b), sep='\t', file=out)
    print('STT_FUNC', len(pre), len(post), dict(counts))
    before = elf.layout(args.pre, 'ExLoop')
    after = elf.layout(args.post, 'ExLoop')
    compare(before, after)
    print('unchanged DWARF records', len(before),
          'members', sum(len(row['members']) for row in before.values()))


if __name__ == '__main__':
    main()
