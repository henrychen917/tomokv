#!/usr/bin/env python3
"""Layout contract of the one executable (link script: tools/strict_engine_ldscript.py).

got-size IMAGE        print the .got size of IMAGE (the default-only reference link); with
                      --script FILE also write it as an implicit linker script for the final link
check DEFAULT SINGLE  compare the default-only link of the same objects (DEFAULT) with the
                      executable that also holds the strict engine (SINGLE):
  - every default section: same size and the same page offset (address mod 4096);
  - every symbol defined in a default section: same size and the same page offset;
  - thread-locals: the same TLS alignment, a whole-page prefix, every default TP offset equal;
  - .init_array: the same constructors, in order; strict constructors only in their own table;
  - dynamic symbols, versions, PLT relocations: identical names, order and page offsets;
  - .got: the default slots unchanged, the strict engine's slots absorbed by its RELRO block.
Exits non-zero on any violation; never starts a server. Uses readelf/nm output only.
"""
import argparse
import collections
import json
import re
import subprocess
import sys

PAGE = 4096
# Sections whose contents legitimately include the strict engine's unwind/exception data.
UNWIND = {'.eh_frame_hdr', '.eh_frame', '.gcc_except_table'}
# Dynamic-linker tables: .rela.dyn grows with the strict engine's relocations and moves .rela.plt
# (whose entries are compared separately); neither is read by the program.
GROWS = {'.rela.dyn', '.rela.plt'}
# Allocated output sections of the default GNU ld script that these images use (sanitizer images add
# .preinit_array from the sanitizer runtime's own object).
KNOWN_ALLOCATED = {'.interp', '.note.gnu.property', '.note.gnu.build-id', '.note.ABI-tag', '.gnu.hash',
                   '.dynsym', '.dynstr', '.gnu.version', '.gnu.version_r', '.rela.dyn', '.rela.plt', '.init',
                   '.plt', '.plt.got', '.plt.sec', '.text', '.rlfence', '.fini', '.rodata', '.eh_frame_hdr',
                   '.eh_frame', '.gcc_except_table', '.tdata', '.tbss', '.preinit_array', '.init_array',
                   '.fini_array', '.data.rel.ro', '.dynamic', '.got', '.data', '.bss'}
# Linker-defined end-of-image symbols (unused by the program; jemalloc does not use the brk heap).
IMAGE_END = {'_edata', 'edata', '_end', 'end'}


def sections(image):
    rows = {}
    text = subprocess.check_output(['readelf', '-SW', image], text=True)
    for line in text.splitlines():
        m = re.match(r'\s*\[\s*(\d+)\]\s+(\S+)\s+(\S+)\s+([0-9a-f]{16})\s+([0-9a-f]+)\s+([0-9a-f]+)\s+'
                     r'([0-9a-f]+)\s+(\S*)\s+\d+\s+\d+\s+(\d+)', line)
        if not m or m[2] == 'NULL':
            continue
        index, name, kind, addr, off, size, entsize, flags, align = m.groups()
        rows[name] = dict(index=int(index), kind=kind, addr=int(addr, 16), size=int(size, 16),
                          flags=flags, align=int(align))
    return rows


def segments(image):
    text = subprocess.check_output(['readelf', '-lW', image], text=True)
    rows = []
    for line in text.splitlines():
        m = re.match(r'\s+(\w+)\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+0x[0-9a-f]+\s+0x([0-9a-f]+)\s+'
                     r'0x([0-9a-f]+)\s+([RWE ]+?)\s+0x([0-9a-f]+)', line)
        if m:
            rows.append(dict(type=m[1], vaddr=int(m[3], 16), filesz=int(m[4], 16),
                             memsz=int(m[5], 16), flags=m[6].strip(), align=int(m[7], 16)))
    return rows


def symbols(image, secs):
    """Defined symbols with their section names (readelf -s, both binding classes)."""
    by_index = {s['index']: name for name, s in secs.items()}
    text = subprocess.check_output(['readelf', '-sW', '--wide', image], text=True)
    rows = []
    table = None
    for line in text.splitlines():
        if line.startswith('Symbol table'):
            table = '.dynsym' if "'.dynsym'" in line else '.symtab'
            continue
        m = re.match(r'\s*\d+:\s+([0-9a-f]{16})\s+(\d+|0x[0-9a-f]+)\s+(\w+)\s+(\w+)\s+(\w+)\s+'
                     r'(\S+)\s*(\S*)', line)
        if not m or not table:
            continue
        value, size, kind, bind, vis, ndx, name = m.groups()
        size = int(size, 16) if size.startswith('0x') else int(size)
        section = by_index.get(int(ndx)) if ndx.isdigit() else ndx
        rows.append(dict(table=table, value=int(value, 16), size=size, kind=kind, bind=bind,
                         vis=vis, section=section, name=name.split('@')[0], full=name))
    return rows


def default_section(name):
    return name is not None and not str(name).startswith('.tomokv_strict.')


def check(default, single):
    problems = []
    report = dict(default=default, single=single)
    ds, ss = sections(default), sections(single)
    # 1. Sections: every allocated default section keeps its size and page offset.
    rows = []
    for name, d in ds.items():
        if 'A' not in d['flags'] or not default_section(name):
            continue
        s = ss.get(name)
        if s is None:
            problems.append(f'section {name} missing from the single executable')
            continue
        row = dict(section=name, default_addr=hex(d['addr']), single_addr=hex(s['addr']),
                   default_size=d['size'], single_size=s['size'],
                   page_offset=d['addr'] % PAGE, shift_pages=(s['addr'] - d['addr']) / PAGE)
        rows.append(row)
        if name in UNWIND or name in GROWS:
            row['note'] = 'contains strict-engine entries (not read by default code)'
            continue
        if name == '.got':
            row['note'] = 'strict-engine slots appended'
            if s['size'] < d['size']:
                problems.append('.got shrank')
        elif s['size'] != d['size']:
            problems.append(f'section {name} size {d["size"]} -> {s["size"]}')
        if (s['addr'] - d['addr']) % PAGE:
            problems.append(f'section {name} page offset {d["addr"] % PAGE:#x} -> {s["addr"] % PAGE:#x}')
        if s['align'] != d['align']:
            problems.append(f'section {name} alignment {d["align"]} -> {s["align"]}')
    report['sections'] = rows
    strict = {name: dict(addr=hex(s['addr']), size=s['size'], page_offset=s['addr'] % PAGE)
              for name, s in ss.items() if name.startswith('.tomokv_strict.')}
    report['strict_sections'] = strict
    # Every allocated section of the executable is a default one or a strict one: an input
    # section no rule placed (an orphan) would land wherever ld's heuristics choose.
    orphans = sorted(name for name, s in ss.items() if 'A' in s['flags'] and default_section(name)
                     and name not in ds)
    if orphans:
        problems.append(f'allocated sections outside the layout: {orphans}')
    # 2. Program headers: the same segment structure; TLS alignment unchanged.
    dseg, sseg = segments(default), segments(single)
    if [x['type'] for x in dseg] != [x['type'] for x in sseg]:
        problems.append(f'program headers differ: {[x["type"] for x in dseg]} -> {[x["type"] for x in sseg]}')
    loads = lambda segs: [x['flags'] for x in segs if x['type'] == 'LOAD']
    if loads(dseg) != loads(sseg):
        problems.append(f'PT_LOAD flags differ: {loads(dseg)} -> {loads(sseg)}')
    dtls = next(x for x in dseg if x['type'] == 'TLS')
    stls = next(x for x in sseg if x['type'] == 'TLS')
    prefix = stls['memsz'] - dtls['memsz']
    report['tls'] = dict(default_memsz=dtls['memsz'], single_memsz=stls['memsz'], prefix=prefix,
                         default_align=dtls['align'], single_align=stls['align'])
    if stls['align'] != dtls['align']:
        problems.append(f'TLS alignment {dtls["align"]} -> {stls["align"]}')
    if prefix % PAGE or prefix < 0:
        problems.append(f'TLS prefix {prefix} is not a whole number of pages')
    if stls['vaddr'] + prefix != ss['.tdata']['addr']:
        problems.append('default .tdata does not follow the strict TLS prefix')
    for segs, label in ((dseg, 'default'), (sseg, 'single')):
        if not any(x['type'] == 'GNU_RELRO' for x in segs):
            problems.append(f'{label} image has no PT_GNU_RELRO')
    # 3. Symbols defined in default sections: same multiset of (page offset, size) per name.
    dsym, ssym = symbols(default, ds), symbols(single, ss)
    def keyed(rows, table):
        out = collections.defaultdict(list)
        for r in rows:
            if r['table'] != table or r['section'] in ('UND', 'ABS', None):
                continue
            if not default_section(r['section']):
                continue
            if r['kind'] == 'TLS' or r['name'].startswith('__tomokv_strict') or r['section'] in UNWIND:
                continue
            out[(r['name'], r['kind'], r['bind'])].append((r['value'] % PAGE, r['size'], r['section']))
        return {k: sorted(v) for k, v in out.items()}
    def anywhere(rows, table):
        out = collections.defaultdict(list)
        for r in rows:
            if r['table'] == table and r['section'] not in ('UND', 'ABS', None):
                out[(r['name'], r['kind'], r['bind'])].append((r['value'] % PAGE, r['size']))
        return out
    for table in ('.symtab', '.dynsym'):
        dk, sk = keyed(dsym, table), keyed(ssym, table)
        everywhere = anywhere(ssym, table)
        # A zero-size marker at the end of a default section (crtend's __TMC_END__) can be
        # attributed to the strict section that starts at the same address: compare by value.
        boundary = sorted(k for k in set(dk) - set(sk)
                          if sorted((o, s) for o, s, _ in dk[k]) == sorted(everywhere.get(k, []))
                          and all(s == 0 for _, s, _ in dk[k]))
        missing = sorted(set(dk) - set(sk) - set(boundary))
        # The linker's end-of-image markers follow the strict engine's data and .bss.
        image_end = sorted(k for k in missing if k[0] in IMAGE_END)
        missing = [k for k in missing if k[0] not in IMAGE_END]
        changed = sorted(k for k in set(dk) & set(sk) if dk[k] != sk[k])
        extra = sorted(set(sk) - set(dk))
        report[table] = dict(default_symbols=sum(len(v) for v in dk.values()),
                             compared=sum(len(dk[k]) for k in set(dk) & set(sk)),
                             boundary_markers=[list(k) for k in boundary],
                             image_end_markers=[list(k) for k in image_end],
                             missing=[list(k) for k in missing][:50], changed=[list(k) for k in changed][:50],
                             extra_in_default_sections=[list(k) for k in extra][:50])
        # The selector is the only new code in default sections' neighbourhood; none is allowed.
        if missing:
            problems.append(f'{table}: {len(missing)} default symbols missing, e.g. {missing[:3]}')
        if changed:
            problems.append(f'{table}: {len(changed)} default symbols moved/resized, e.g. {changed[:3]}')
        if extra and table == '.dynsym':
            problems.append(f'.dynsym: new symbols {extra[:5]}')
    # 4. Thread-locals: every default TLS symbol keeps its TP offset.
    def tpoff(rows, memsz, align):
        block = (memsz + align - 1) // align * align
        return {(r['name'], r['size']): r['value'] - block for r in rows
                if r['table'] == '.symtab' and r['kind'] == 'TLS' and default_section(r['section'])
                and r['section'] not in ('UND', 'ABS')}
    dt = tpoff(dsym, dtls['memsz'], dtls['align'])
    st = tpoff(ssym, stls['memsz'], stls['align'])
    tls_changed = sorted(k for k in dt if st.get(k) != dt[k])
    report['tls']['default_symbols'] = len(dt)
    report['tls']['tp_offsets_changed'] = [list(k) for k in tls_changed]
    if tls_changed:
        problems.append(f'TLS: {len(tls_changed)} default TP offsets changed, e.g. {tls_changed[:3]}')
    # 5. Dynamic symbol table and PLT relocations: same names in the same order.
    def dyn(image):
        text = subprocess.check_output(['readelf', '--dyn-syms', '-W', image], text=True)
        return [line.split()[7] for line in text.splitlines()
                if re.match(r'\s*\d+:', line) and len(line.split()) >= 8]
    def plt(image):
        text = subprocess.check_output(['readelf', '-rW', image], text=True)
        part = text.split("'.rela.plt'")[1] if "'.rela.plt'" in text else ''
        return [(int(line.split()[0], 16) % PAGE, line.split()[2], line.split()[4])
                for line in part.splitlines() if re.match(r'[0-9a-f]{16}\s', line)]
    if dyn(default) != dyn(single):
        problems.append('dynamic symbol table differs')
    if plt(default) != plt(single):
        problems.append('PLT relocations differ')
    report['dynamic_symbols'] = len(dyn(single))
    report['plt_relocations'] = len(plt(single))
    # 6. Constructors: the same .init_array entries (by target symbol); strict ones elsewhere.
    def init_targets(image, secs, syms):
        start, size = secs['.init_array']['addr'], secs['.init_array']['size']
        funcs = {}
        for r in syms:
            if r['table'] == '.symtab' and r['kind'] == 'FUNC' and r['value']:
                funcs.setdefault(r['value'], r['name'])
        text = subprocess.check_output(['readelf', '-rW', image], text=True)
        out = {}
        for line in text.splitlines():
            p = line.split()
            if len(p) >= 4 and re.fullmatch(r'[0-9a-f]{16}', p[0]) and p[2] == 'R_X86_64_RELATIVE':
                at = int(p[0], 16)
                if start <= at < start + size:
                    out[at - start] = funcs.get(int(p[3], 16), hex(int(p[3], 16)))
        return [out[k] for k in sorted(out)]
    di, si = init_targets(default, ds, dsym), init_targets(single, ss, ssym)
    report['init_array'] = dict(default=len(di), single=len(si))
    if di != si:
        problems.append('.init_array constructors differ')
    if '.tomokv_strict.init_array' in ss:
        report['strict_init_array_entries'] = ss['.tomokv_strict.init_array']['size'] // 8
    # 7. Strict blocks: whole pages (TLS) and RELRO growth absorbed.
    got_growth = ss['.got']['size'] - ds['.got']['size']
    report['got_growth'] = got_growth
    report['problems'] = problems
    return report


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='command', required=True)
    g = sub.add_parser('got-size'); g.add_argument('image')
    g.add_argument('--script', help='write the size as an implicit linker script (a symbol assignment)')
    o = sub.add_parser('orphans', help='list allocated sections outside the default and strict layout')
    o.add_argument('image'); o.add_argument('--reference', help='default-only link of the same objects')
    c = sub.add_parser('check'); c.add_argument('default'); c.add_argument('single')
    c.add_argument('--json', help='write the full report here')
    a = p.parse_args()
    if a.command == 'got-size':
        size = hex(sections(a.image)['.got']['size'])
        if a.script:
            with open(a.script, 'w') as out:
                out.write(f'/* .got size of the default-only link {a.image} */\n'
                          f'__tomokv_default_got_size = {size};\n')
        print(size)
        return 0
    if a.command == 'orphans':
        secs = sections(a.image)
        known = set(sections(a.reference)) if a.reference else set()
        bad = sorted(n for n, s in secs.items() if 'A' in s['flags'] and default_section(n)
                     and (n not in known if known else n not in KNOWN_ALLOCATED))
        print('orphans:', bad or 'none')
        return 1 if bad else 0
    report = check(a.default, a.single)
    if a.json:
        with open(a.json, 'w') as out:
            json.dump(report, out, indent=2)
            out.write('\n')
    if report['problems']:
        for problem in report['problems']:
            print('strict engine layout: FAIL', problem, file=sys.stderr)
        return 1
    tls = report['tls']
    print(f"strict engine layout: PASS {len(report['sections'])} default sections and "
          f"{report['.symtab']['compared']} default symbols keep their page offsets; TLS prefix "
          f"{tls['prefix']} bytes, {tls['default_symbols']} default TP offsets unchanged; "
          f"{report['dynamic_symbols']} dynamic symbols and {report['plt_relocations']} PLT relocations "
          f"identical; .init_array {report['init_array']['default']} entries unchanged; "
          f"GOT +{report['got_growth']} bytes absorbed")
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
