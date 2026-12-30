#!/usr/bin/env python3
"""List every linked function, alias and local copy across reference/control builds.

This is a diagnostic, never a waiver. Preserve the raw digest, separate verified
displacements from changed instructions, and expose target-only differences.
No executable under inspection runs.
"""
import argparse
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
from concurrent.futures import ProcessPoolExecutor
import csv
import gzip
from pathlib import Path
import re
import struct
import subprocess

from v13_r0_identity import (ROOT, digest, file_sha, functions, require, run,
                             sections, translation_units)

DOC = ROOT / 'tests/fixtures'
TARGET = re.compile(r'([0-9a-f]+) <([^>]+)>')
DIRECT = re.compile(r'(?:bnd )?(?:call|jmp|j[a-z]+)\s+[0-9a-f]+ <')


def references(path):
    """Locate *only* a recomputed displacement, leaving immediates in place."""
    refs = {}
    with subprocess.Popen(['objdump', '-dw', path], stdout=subprocess.PIPE) as proc:
        for line in proc.stdout:
            if b' <' not in line or b':\t' not in line:
                continue
            pc, raw, asm = line.decode().strip().split('\t')
            rip = '%rip' in asm
            if not rip and not DIRECT.match(asm):
                continue
            dest, label = TARGET.findall(asm)[0]
            pc, dest, data = int(pc[:-1], 16), int(dest, 16), bytes.fromhex(raw)
            width = 4 if rip or len(data) >= 5 else 1
            displacement = (dest - pc - len(data)).to_bytes(width, 'little', signed=True)
            at = data.find(displacement, 1) if rip else len(data) - width
            require(at > 0 and data[at:at + width] == displacement and
                    (not rip or data.find(displacement, at+1) < 0), asm)
            refs[pc] = (data, at, width, dest, label, asm.partition('#')[0].strip() if rip else '')
        require(proc.wait() == 0, 'objdump failed')
    return refs


def symbols(path):
    objects = {}
    for line in run('nm', '-S', '--defined-only', path).splitlines():
        cols = line.split(None, 3)
        if len(cols) == 4 and cols[2] in 'dDrRbBVvuG' and int(cols[1], 16):
            objects[int(cols[0], 16)] = (cols[3], int(cols[1], 16))
    return objects


def code_identity(rows, owner, elf):
    origins = {pc: owner(pc) for _, pc, *_ in rows}
    numbers = {}
    counts = Counter()
    for cu, source in sorted(set(origins.values()), key=lambda x: -1 if x[0] == '-' else int(x[0], 16)):
        counts[source] += 1
        numbers[cu] = counts[source]
    spans, labels = {}, defaultdict(list)
    for name, pc, size, idx, bind, vis in rows:
        cu, source = origins[pc]
        key = (elf[idx][0], source, numbers[cu], name)
        require(key not in spans, ('ambiguous function', key))
        spans[key] = (pc, size, idx, bind, vis)
        if size:
            labels[pc].append(key)
    return spans, labels, counts


def auxiliary(path, elf):
    """Use emit-relocs sidecars only after checking the relevant loaded bytes."""
    side = path.with_name('audit-relocs')
    data = {s[0]: s for s in sections(side).values()}
    for s in elf.values():
        if s[0] in ('.text', '.tomokv_strict.text', '.rlfence', '.rodata', '.tomokv_strict.rodata',
                    '.data.rel.ro', '.tomokv_strict.data.rel.ro'):
            require(s == data[s[0]], 'wrong relocation sidecar')
    arrays, literals, switches = {}, {}, set()
    section = None
    for line in run('readelf', '-Wr', side).splitlines():
        if line.startswith('Relocation section'):
            section = line.split("'")[1]
        if ' R_X86_64_PC32 ' not in line:
            continue
        cols = line.split()
        if section in ('.rela.rodata', '.rela.tomokv_strict.rodata'):
            if cols[4] in ('.text', '.tomokv_strict.text'):
                switches.add(int(cols[0], 16))
        elif section in ('.rela.text', '.rela.tomokv_strict.text') and cols[5:] == ['-', '4']:
            offset, dest = int(cols[0], 16), int(cols[3], 16)
            if cols[4].startswith('.LC'):
                literals[offset] = dest
            elif re.fullmatch(r'__tomokv_strict_(init|fini)_array_(start|end)', cols[4]):
                arrays[offset] = (dest, cols[4])
    require(arrays and literals and switches, 'missing static relocations')
    return arrays, literals, switches


def resolvers(path, elf, spans, labels, refs):
    arrays, literals, switches = auxiliary(path, elf)
    table_starts = {row[3] for row in refs.values() if row[3] in switches}
    starts = sorted(labels)
    objects = symbols(path)
    addresses = sorted(objects)
    text = [x for x in elf.values() if x[0].endswith('rodata')]
    got = [x for x in elf.values() if x[0].startswith('.got')]
    special = {}

    def code(pc):
        i = bisect_right(starts, pc) - 1
        if i >= 0:
            base = starts[i]
            valid = tuple(key for key in labels[base] if pc < base + spans[key][1])
            if valid:
                return ('function', valid, pc - base)
        return None

    _, base, size, _, _, fence = next(s for s in elf.values() if s[0] == '.rlfence')
    require(size % 28 == 0, 'bad fence extent')
    for offset in range(0, size, 28):
        chunk = fence[offset:offset+28]
        ret = code(base + offset + 28 + int.from_bytes(chunk[24:], 'little', signed=True))
        require(chunk[23] == 0xe9 and ret, 'bad fence return')
        special[base + offset] = ('fence', chunk[:24], ret)
    for line in run('readelf', '-rW', path).splitlines():
        tokens = line.split()
        if not tokens or not re.fullmatch('[0-9a-f]{16}', tokens[0]):
            continue
        address = int(tokens[0], 16)
        if not any(v[1] <= address < v[1] + v[2] for v in got):
            continue
        if tokens[2] == 'R_X86_64_RELATIVE':
            target = int(tokens[3], 16)
            special[address] = ('got', tokens[2], code(target) or ('address', target))
        else:
            special[address] = ('got', *tokens[2:])

    def target(pc, label, asm, at_reloc):
        if at_reloc in arrays:
            address, array = arrays[at_reloc]
            require(address == pc, 'unexpected array displacement')
            return ('linker-array', array)
        if pc in special:
            return special[pc]
        fn = code(pc)
        if fn:
            return fn
        i = bisect_right(addresses, pc) - 1
        if i >= 0:
            start = addresses[i]
            name, length = objects[start]
            if pc < start + length:
                for _, base, n, _, _, data in text:
                    if base <= start and start + length <= base+n:
                        raw = data[start-base:start-base+length]
                        if re.fullmatch(r'CSWTCH\.\d+', name):
                            return ('value-table', raw, pc-start)
                        return ('ro-object', name, pc-start, digest(raw))
                return ('object', name, pc-start)
        for _, base, n, _, _, data in text:
            at = pc - base
            if not 0 <= at < n:
                continue
            op = asm.split()[0]
            if op == 'lea' and pc in table_starts:
                # Follow consecutive PC32 entries up to the next referenced
                # base. Recover every signed displacement relative to this
                # table, including duplicates and jumps into cold tails.
                dests = []
                cell = pc
                while cell in switches and (cell == pc or cell not in table_starts):
                    dest = pc + struct.unpack_from('<i', data, cell-base)[0]
                    fn = code(dest)
                    require(fn, ('unowned switch entry', hex(pc), hex(dest)))
                    dests.append(fn)
                    cell += 4
                return ('switch', tuple(dests))
            if op == 'lea':
                end = data.find(b'\0', at)
                if end == at and literals.get(at_reloc) == pc:
                    return ('empty-LC', data[at:at+1])
                if end > at and all(c in (9, 10, 13) or 32 <= c < 127 for c in data[at:end]):
                    return ('cstring', data[at:end+1])
            width = 0
            if op in ('vmovdqa', 'vmovdqu', 'vmovaps', 'vmovups', 'vmovapd', 'vmovupd'):
                width = 32 if '%ymm' in asm else 16
            elif op in ('vmovsd', 'vmovq', 'movq', 'vucomisd', 'vcomisd', 'vaddsd',
                        'vsubsd', 'vmulsd', 'vdivsd', 'vmaxsd', 'vminsd', 'vfmadd132sd'):
                width = 8
            elif op in ('vmovss', 'vmovd', 'vsubss', 'vmulss', 'vdivss', 'vucomiss'):
                width = 4
            elif op == 'mov':
                reg = asm.split(',')[-1]
                if re.fullmatch(r'%r(ax|bx|cx|dx|di|si|bp|sp|[0-9]+)', reg):
                    width = 8
                elif re.fullmatch(r'%(e[a-z]{2}|r\d+d)', reg):
                    width = 4
            if width and at + width <= n:
                return ('literal', data[at:at+width])
        # Conserve a label that cannot be resolved. A changing label is
        # reported even if a human might recognize two equivalent constants.
        return ('label', label)
    return target


def extract(path):
    rows, elf = functions(path), sections(path)
    spans, labels, counts = code_identity(rows, translation_units(path), elf)
    refs = references(path)
    target = resolvers(path, elf, spans, labels, refs)
    pcs = sorted(refs)
    result, bodies = {}, {}
    for key, (pc, size, idx, bind, vis) in spans.items():
        if (pc, size) not in bodies:
            _, base, _, _, _, data = elf[idx]
            raw = data[pc-base:pc-base+size]
            require(len(raw) == size, 'truncated function')
            body = bytearray(raw)
            links = []
            for addr in pcs[bisect_left(pcs, pc):bisect_left(pcs, pc + size)]:
                op, off, width, dest, label, asm = refs[addr]
                require(raw[addr-pc:addr-pc+len(op)] == op, key)
                if pc <= dest < pc + size:
                    continue
                pos = addr - pc + off
                body[pos:pos+width] = bytes(width)
                links.append((pos, width, target(dest, label, asm, addr+off)))
            bodies[pc, size] = (digest(raw), digest(body), links)
        result[key] = (hex(pc), size, bind, vis, *bodies[pc, size])
    return file_sha(path), counts, result


def compare(output, first, second):
    oldsha, oldcus, old = first
    newsha, newcus, new = second
    require(oldcus == newcus, 'emitting unit counts differ')
    print(output.name, oldsha, '->', newsha, flush=True)
    counts = defaultdict(Counter)
    with output.with_suffix('.tsv').open('w') as f, output.with_suffix('.targets').open('w') as t:
        writer = csv.writer(f, delimiter='\t', lineterminator='\n')
        attrs = ('pc', 'size', 'binding', 'visibility', 'sha256', 'operand_sha256', 'target_sha256')
        writer.writerow(['status', 'section', 'source', 'unit', 'symbol'] +
                        [side+'_'+k for side in ('pre', 'post') for k in attrs])
        for key in sorted(old.keys() | new.keys()):
            a, b = old.get(key), new.get(key)
            if a is None or b is None:
                status = 'added' if b else 'removed'
            elif a[1:4] != b[1:4] or a[5] != b[5]:
                status = 'body'
            elif a[6] != b[6]:
                status = 'target'
                print(*key, sep='\t', file=t)
                for u, v in zip(a[6], b[6], strict=True):
                    if u != v:
                        print(' ', u, '->', v, file=t)
            else:
                status = 'identical' if a[4] == b[4] else 'displacements'
            counts[key[0]][status] += 1
            items = []
            for row in (a, b):
                if row:
                    items.extend([*row[:6], digest(repr(row[6]).encode())])
                else:
                    items.extend(['-']*len(attrs))
            writer.writerow([status, *key, *items])
    rows = output.with_suffix('.tsv').read_bytes().splitlines(keepends=True)
    changed = [rows[0], *(r for r in rows[1:] if r.split(b'\t', 1)[0] not in
                          (b'identical', b'displacements'))]
    report = output.with_suffix('.changes.tsv.gz')
    report.write_bytes(gzip.compress(b''.join(changed), mtime=0))
    if output.name == 'specialization':
        # Keep a compact address map of the entire inventory. The complete
        # raw, displacement and target digests are kept for every difference.
        projected = []
        for row in rows:
            cells = row.split(b'\t')
            projected.append(b'\t'.join(cells[:7] + cells[12:14]) + b'\n')
        output.with_suffix('.map.tsv.gz').write_bytes(gzip.compress(b''.join(projected), mtime=0))
    print('full TSV SHA-256', file_sha(output.with_suffix('.tsv')), flush=True)
    for section, values in counts.items():
        print(section, *(k+'='+str(values[k]) for k in
              ('identical', 'displacements', 'body', 'target', 'removed', 'added')), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('out', type=Path)
    args = parser.parse_args()
    args.out.mkdir(exist_ok=True)
    arms = ['c1', 's1ref', 's1retain', 's1close']
    with ProcessPoolExecutor(max_workers=len(arms)) as pool:
        old, ref, live, deleted = pool.map(extract, [ROOT / 'build/r0' / arm / 'build/tomokv'
                                                    for arm in arms])
    sha, published = (DOC / 'reference-image.sha256').read_text().splitlines()[0].split()
    require(sha == file_sha(ROOT / published) == ref[0], 'unexpected reference')
    compare(args.out / 'specialization', old, ref)
    compare(args.out / 'retain', ref, live)
    compare(args.out / 'delete', ref, deleted)


if __name__ == '__main__':
    main()
