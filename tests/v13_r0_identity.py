#!/usr/bin/env python3
"""Serverless c1 freeze and exact-input control. This check allows no product changes.

Use --probe for a *necessary* identity check on one proposed step-2 deletion.
A smaller surviving body is sufficient to reject it, even before resolving links.
"""
import argparse
import bisect
from collections import Counter
import gzip
import hashlib
import json
from pathlib import Path
import re
import subprocess

from splitout_layout import top_level

ROOT = Path(__file__).resolve().parents[1]
PIN = ROOT.parent / 'bins/tomokv-v1.2.3-c1-b17510f1/tomokv'
DIGEST = 'b17510f1a0ee4f652654616167f7466772ef92808d766fe5dc516d61a0216b97'
IMAGES = ('tomo_db0', 'tomo', 'tomo_strict_db0', 'tomo_strict')
LOCKS = {'Op': (384, 448), 'Client': (2048, 2112), 'ThreadCtx': (1408, 1408),
         'Shard': (1440, 1440), 'FlatStore': (944, 944), 'Rob<64>': (192, 192),
         'AtomicEntry': (144, 144), 'Config': (624, 624)}
PROBES = {'place': 'script_group_read', 'close': 'multi_close_entry'}


def run(*args):
    return subprocess.check_output(args, text=True)


def require(ok, message):
    if not ok:
        raise ValueError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def file_sha(path):
    with open(path, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def sections(path):
    """Keep every allocated section's geometry and bytes, including pools, PLT and relocs."""
    result = {}
    with open(path, 'rb') as f:
        for line in run('readelf', '-WS', path).splitlines():
            match = re.fullmatch(r'\s*\[\s*(\d+)]\s+(\.\S+)\s+(.+)', line)
            if not match:
                continue
            typ, address, offset, size, _, flags, *tail = match[3].split()
            if 'A' not in flags:
                continue
            address, offset, size = (int(n, 16) for n in (address, offset, size))
            f.seek(offset)
            data = f.read(size) if typ != 'NOBITS' else b''
            require(typ == 'NOBITS' or len(data) == size, 'short ELF read')
            result[match[1]] = (match[2], address, size, flags, int(tail[-1]), data)
    require({'.text', '.tomokv_strict.text'} <= {s[0] for s in result.values()}, 'missing text')
    return result


def functions(path):
    """All STT_FUNC records. Keep aliases, zero-length entries and repeated local names."""
    table = run('readelf', '-Ws', path).split("Symbol table '.symtab'")[1]
    rows = []
    for line in table.splitlines():
        fields = line.split()
        if len(fields) == 8 and fields[3] == 'FUNC' and fields[6].isdigit():
            _, address, length, _, binding, visibility, sec, name = fields
            rows.append((name, int(address, 16), int(length, 0), sec, binding, visibility))
    require(rows, 'missing function symbols')
    return sorted(rows)


def layout(path, executor='ExLoopT<true>'):
    """Use the inherited DWARF parser for all four namespaces in one GDB invocation."""
    commands = ['gdb', '-nx', '-batch', '-ex', 'set max-value-size unlimited']
    for ns in IMAGES:
        for name in (*LOCKS, 'Server', 'IoLoop', executor):
            t = ns + '::' + name
            commands.extend(['-ex', 'echo @@' + t + '\\n', '-ex', 'ptype /o ' + t,
                             '-ex', 'p alignof(' + t + ')'])
    data = run(*commands, path)
    result = {}
    for part in data.split('@@')[1:]:
        t, raw = part.split('\n', 1)
        members, size = top_level(raw)
        alignment = re.findall(r'^\$\d+ = (\d+)$', raw, re.M)
        ns, name = t.split('::')
        require(size and members and len(alignment) == 1, 'missing DWARF for ' + t)
        if name in LOCKS:
            require(size == LOCKS[name]['strict' in ns], (t, size))
        result[t] = dict(size=size, alignment=int(alignment[0]), members=members)
    require(len(result) == len(IMAGES) * (len(LOCKS) + 3), 'incomplete layout inventory')
    return result


def translation_units(path):
    info = run('readelf', '--debug-dump=info', '--dwarf-depth=1', path)
    names = {}
    for text in info.split('Compilation Unit @ offset ')[1:]:
        offset = int(text.split(':', 1)[0], 0)
        name = next(line for line in text.splitlines() if 'DW_AT_name ' in line)
        names[offset] = name.split(': ')[-1]
    spans = []
    for line in run('readelf', '--debug-dump=aranges', path).splitlines():
        if 'Offset into .debug_info:' in line:
            cu = int(line.split()[-1], 0)
        if re.fullmatch(r'\s+[0-9a-f]{16} [0-9a-f]{16}', line):
            pc, length = (int(n, 16) for n in line.split())
            if pc and length:
                spans.append((pc, pc + length, cu))
    spans.sort()
    starts = [s[0] for s in spans]

    def owner(pc):
        i = bisect.bisect_right(starts, pc) - 1
        if i < 0 or spans[i][1] <= pc:
            return '-', '-'
        offset = spans[i][2]
        return hex(offset), names[offset]
    return owner


def inventory(path, sections, rows, out):
    owner = translation_units(path)
    missing = []
    with gzip.open(out / 'functions.tsv.gz', 'wt') as dst:
        print('pc\tsize\tline_offset\tpage_offset\tsection\tcu\tsource\tsha256\tsymbol', file=dst)
        for name, pc, size, index, *_ in sorted(rows, key=lambda r: r[1]):
            section, base, _, _, _, data = sections[index]
            body = data[pc - base:pc - base + size]
            require(len(body) == size, name)
            cu, source = owner(pc)
            if source == '-' and size:
                missing.append(name)
            print(hex(pc), size, pc % 64, pc % 4096, section, cu, source, digest(body), name,
                  sep='\t', file=dst)
    require(missing == ['_start'], ('missing translation unit attribution', missing))
    print('Sized symbols outside DWARF ranges', missing)
    with gzip.open(out / 'disassembly.txt.gz', 'wb', compresslevel=1) as dst:
        with subprocess.Popen(['objdump', '-dwr', path], stdout=subprocess.PIPE) as proc:
            while block := proc.stdout.read(1 << 20):
                dst.write(block)
            require(proc.wait() == 0, 'objdump failed')


def summary(loaded):
    return {name: (base, size, flags, align, digest(data))
            for name, base, size, flags, align, data in loaded.values()}


def check_exact(reference, actual):
    old, new = (summary(image[0]) for image in (reference, actual))
    # The linker hashes the path-dependent debug sections into this note.
    old.pop('.note.gnu.build-id')
    new.pop('.note.gnu.build-id')
    errors = ['section ' + name for name in sorted(old.keys() | new.keys())
              if old.get(name) != new.get(name)]
    if reference[1] != actual[1]:
        errors.append('function inventory')
    if reference[2] != actual[2]:
        errors.append('member layout')
    return errors


def controls(reference):
    loaded, rows, fields = reference
    hot = next(r for r in rows if r[0] == '_ZN8tomo_db023command_lookup_registryENS_5SliceE')
    _, pc, _, sec, *_ = hot
    changed = loaded.copy()
    *attrs, body = loaded[sec]
    at = pc - attrs[1]
    require(body[at:at+4] == bytes.fromhex('f30f1efa'), 'unexpected command lookup entry')
    changed[sec] = (*attrs, body[:at] + b'\x90' * 4 + body[at+4:])
    removed = rows.copy()
    removed.remove(hot)
    displaced = fields.copy()
    op = 'tomo_db0::Op'
    members = fields[op]['members'].copy()
    offset, size, name = members[0]
    members[0] = (offset + 1, size, name)
    displaced[op] = dict(fields[op], members=members)
    for label, trial, expected in (
            ('hot instruction', (changed, rows, fields), 'section .text'),
            ('missing symbol', (loaded, removed, fields), 'function inventory'),
            ('displaced ' + op + '::' + name, (loaded, rows, displaced), 'member layout')):
        require(check_exact(reference, trial) == [expected], 'survived: ' + label)
        print('REJECT', label, 'via', expected)


def probe(path, arm, out):
    """Identify the flag read inside each live caller and record its actual bytes and edges."""
    rows = functions(path)
    records = {}
    for ns in IMAGES:
        name = PROBES[arm]
        prefix = '_ZN' + str(len(ns)) + ns
        [(symbol, address, size, *rest)] = [r for r in rows if r[0].startswith(prefix)
                                           and name in r[0] and '.' not in r[0]]
        asm = run('objdump', '-dwC', '--start-address=' + hex(address),
                  '--stop-address=' + hex(address + size), path)
        (out / (ns + '.asm')).write_text(asm)
        lines = asm.splitlines()
        hits = [i for i, line in enumerate(lines) if re.search(r'testb\s+\$0x10,0xad\(', line)]
        records[ns] = dict(symbol=symbol, address=hex(address), size=size,
                           instructions=sum(bool(re.match(r'\s*[0-9a-f]+:', x)) for x in lines),
                           flag_and_branch=[lines[i:i+2] for i in hits],
                           flag_bytes=[[ins.split('\t')[1].strip() for ins in lines[i:i+2]]
                                       for i in hits])
    return records


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('post', type=Path)
    p.add_argument('out', type=Path)
    p.add_argument('--probe', choices=PROBES)
    p.add_argument('--inventory', action='store_true')
    a = p.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    require(file_sha(PIN) == DIGEST, 'unrecognized c1')
    print('c1', DIGEST, 'candidate', file_sha(a.post))
    if a.probe:
        arms = {}
        for label, path in [('c1', PIN), ('candidate', a.post)]:
            d = a.out / label
            d.mkdir(exist_ok=True)
            arms[label] = probe(path, a.probe, d)
        (a.out / 'probe.json').write_text(json.dumps(arms, indent=2) + '\n')
        changes = []
        for ns in IMAGES:
            old, new = (x[ns] for x in arms.values())
            require(len(old['flag_and_branch']) == 1, 'no unique c1 flag read in ' + ns)
            print(ns, PROBES[a.probe], 'bytes', old['size'], new['size'], 'instructions',
                  old['instructions'], new['instructions'], 'flag checks',
                  len(old['flag_and_branch']), len(new['flag_and_branch']))
            if any(old[k] != new[k] for k in ('symbol', 'size', 'instructions', 'flag_bytes')):
                changes.append(ns)
        print('FAIL' if changes else 'shape matches (only a necessary check)', changes)
        return int(bool(changes))

    left = sections(PIN), functions(PIN), layout(PIN)
    right = sections(a.post), functions(a.post), layout(a.post)
    for side, (loaded, rows, fields) in [('c1', left), ('candidate', right)]:
        result = dict(sections=summary(loaded), functions=len(rows), by_section=Counter(
            loaded[r[3]][0] for r in rows), layouts=fields)
        (a.out / (side + '.json')).write_text(json.dumps(result, indent=2) + '\n')
    if a.inventory:
        inventory(PIN, *left[:2], a.out)
    controls(left)
    errors = check_exact(left, right)
    print('sections', len(left[0]), 'functions', len(left[1]), 'layouts', len(left[2]),
          'members', sum(len(v['members']) for v in left[2].values()))
    print('FAIL' if errors else 'PASS', errors)
    return int(bool(errors))


if __name__ == '__main__':
    raise SystemExit(main())
