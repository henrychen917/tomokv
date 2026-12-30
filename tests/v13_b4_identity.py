"""Report linked machine code in both engines without executing either image.

A relocation label is diagnostic. In particular, objdump may name an
anonymous string by its nearest symbol. Preserve those differences.
"""
from bisect import bisect_left
from collections import Counter
import gzip
import os
from pathlib import Path
import subprocess
import sys

from v13_r0_identity import digest, file_sha, functions, require, sections
from v13_r0_native import references


def inventory(image):
    elf = sections(image)
    refs = references(image)
    addresses = sorted(refs)
    entries = {}
    names = Counter()
    for name, start, size, sec, bind, vis in functions(image):
        section, base, _, _, _, data = elf[sec]
        ident = section, name
        names[ident] += 1
        key = (*ident, names[ident])
        raw = data[start-base:start-base+size]
        require(len(raw) == size, key)
        body = bytearray(raw)
        links = []
        for addr in addresses[bisect_left(addresses, start):bisect_left(addresses, start+size)]:
            op, at, width, dest, label, _ = refs[addr]
            pos = addr-start
            require(raw[pos:pos+len(op)] == op, key)
            if start <= dest < start+size:
                continue
            body[pos+at:pos+at+width] = bytes(width)
            links.append((pos+at, width, label))
        entries[key] = start, size, bind, vis, digest(raw), digest(body), digest(repr(links).encode())
    print(image, file_sha(image), len(entries), 'functions')
    for section, addr, size, flags, _, data in elf.values():
        if 'X' in flags:
            print(section, hex(addr), size, digest(data))
    return entries


def compare(a, b, dest):
    counts = Counter()
    line = int(subprocess.check_output(['getconf', 'LEVEL1_DCACHE_LINESIZE']))
    page = os.sysconf('SC_PAGESIZE')
    print('line', line, 'page', page)
    with gzip.GzipFile(str(dest), 'wb', mtime=0) as out:
        def write(*fields):
            out.write(('\t'.join(str(x) for x in fields)+'\n').encode())
        labels = ['pc', 'size', 'line', 'page', 'binding', 'visibility', 'raw', 'body', 'targets']
        write('effect', 'section', 'symbol', 'ordinal',
              *(f'{arm}_{field}' for arm in ('pre', 'post') for field in labels))
        for key in sorted(a.keys() | b.keys()):
            x, y = a.get(key), b.get(key)
            if x is None or y is None:
                effect = 'added' if y else 'removed'
            elif x[1:4] != y[1:4] or x[5] != y[5]:
                effect = 'body'
            elif x[6] != y[6]:
                effect = 'label'
            elif x[4] != y[4]:
                effect = 'displacement'
            else:
                effect = 'moved' if x[0] != y[0] else 'identical'
            counts[effect] += 1
            fields = []
            for row in (x, y):
                if row:
                    pc = row[0]
                    fields.extend((hex(pc), row[1], pc % line, pc % page, *row[2:]))
                else:
                    fields.extend(['-'] * len(labels))
            write(effect, *key, *fields)
    print(counts, dest, file_sha(dest))
    # Retain a small map of every alias and the three full digests on
    # structural differences. The full comparison stays beside the images.
    compact = dest.with_suffix('.map.gz')
    with gzip.open(dest, 'rt') as source, gzip.GzipFile(str(compact), 'wb', mtime=0) as target:
        for line in source:
            row = line.rstrip('\n').split('\t')
            if row[0] in {'moved', 'identical', 'displacement', 'label'}:
                for offset in (4, 4+len(labels)):
                    row[offset+6:offset+9] = ['-'] * 3
            target.write(('\t'.join(row)+'\n').encode())
    print('compact map', compact, file_sha(compact))


if __name__ == '__main__':
    previous = inventory(Path(sys.argv[1]))
    for path, out in zip(sys.argv[2::2], sys.argv[3::2], strict=True):
        current = inventory(Path(path))
        compare(previous, current, Path(out))
        previous = current
