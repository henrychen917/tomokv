#!/usr/bin/env python3
"""Inspect real make recipes of the one executable (strict6single): no recipe is built, no server
started. -n prints recipes (recursive makes run in dry-run mode); -W treats an input as newer
without touching timestamps.

  - the strict engine's objects: TOMO_STRICT_BUILD=1 and TOMO_STRICT_ENGINE=1, the strict
    namespaces, compiler-default inline budgets, both database images, no Lua/entry/selector
    objects of its own, and its main renamed in the object;
  - every default object's compile command is the two-executable build's (base a6e0ed4802);
  - build/tomokv links the default objects, then the strict objects, with the generated layout
    script, after a default-only reference link, and checks the layout; nothing names tomokv-strict;
  - install installs only tomokv; other build roots link no engine unless asked; asan/tsan do;
  - the recursion guards hold, and a Lua edit refreshes the one executable.
"""
import argparse
import collections
import json
from pathlib import Path
import shlex
import subprocess

ROOT = Path(__file__).resolve().parents[1]
BASE = ROOT / 'build/strict6single/twobin/source'


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', required=True)
    p.add_argument('--cores', default='0-111')
    a = p.parse_args()
    out = Path(a.output).resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    rows = []

    def recipe(*args, root=ROOT):
        # Pin the cold INFO metadata: both trees then expand identical info_stats commands.
        return subprocess.run(['taskset', '-c', a.cores, 'make', '-C', str(root), '-n',
                               'TOMO_INFO_GIT_SHA1=00000000', 'TOMO_INFO_GIT_DIRTY=0', *args],
                              text=True, capture_output=True)

    def compiles(text):
        return [shlex.split(line) for line in text.splitlines() if line.startswith('g++ ') and ' -c ' in line]

    engine = recipe('-B', 'BUILD_ROOT=build/strict-engine', 'TOMO_STRICT_BUILD=1', 'TOMO_STRICT_ENGINE=1',
                    'TOMO_STRICT_RECURSION=1', 'strict-engine-objects')
    assert engine.returncode == 0, engine.stderr
    commands = compiles(engine.stdout)
    assert len(commands) > 100, 'both database images must be represented'
    assert all('-DTOMO_STRICT_BUILD=1' in c and '-DTOMO_STRICT_ENGINE=1' in c for c in commands)
    namespaces = collections.Counter(next((x for x in c if x.startswith('-Dtomo=')), None) for c in commands)
    assert set(namespaces) == {'-Dtomo=tomo_strict', '-Dtomo=tomo_strict_db0'}, namespaces
    assert not any('--param' in arg or arg.startswith(('-finline', '-fno-inline'))
                   for c in commands for arg in c), 'strict inherited an inline budget'
    sources = [c[c.index('-c') + 1] for c in commands]
    assert not any(s.startswith('third_party/lua/helpers/') or s in ('src/core/version.cc', 'src/core/strict_boot.cc')
                   for s in sources), 'the strict engine compiled an object the default engine owns'
    assert 'objcopy --redefine-sym main=tomokv_strict_main' in engine.stdout
    rows.append(dict(name='strict engine: strict build, own namespaces, compiler-default inline budgets', status='PASS',
                     compile_commands=len(commands), namespaces=dict(namespaces)))

    single = recipe('-B', 'build/tomokv')
    assert single.returncode == 0, single.stderr
    lines = single.stdout.splitlines()
    assert 'tomokv-strict' not in single.stdout and 'TOMOKV_STRICT_REEXEC' not in single.stdout
    default = [c for c in compiles(single.stdout) if not any(x.startswith('-DTOMO_STRICT') for x in c)]
    assert not any('tomo_strict' in ' '.join(c) for c in default)
    links = [l for l in lines if l.startswith('g++ ') and ' -c ' not in l and ' -o build/tomokv' in l]
    assert len(links) == 2 and '-o build/tomokv.default-layout ' in links[0] and ' -o build/tomokv ' in links[1], links
    assert 'build/strict-engine/' not in links[0] and '-Wl,--strip-debug' in links[0]
    final = shlex.split(links[1])
    first_strict = next(i for i, x in enumerate(final) if 'build/strict-engine/' in x)
    assert all('build/strict-engine/' not in x for x in final[:first_strict])
    assert not any(x.startswith('build/') and x.endswith('.o') and 'strict-engine/' not in x
                   for x in final[first_strict:]), 'a default object links after the strict engine'
    assert '-Wl,-T,build/strict_engine.ld' in final and 'build/tomokv.default-got.ld' in final
    assert 'python3 tools/strict_engine_layout.py check build/tomokv.default-layout build/tomokv' in single.stdout
    rows.append(dict(name='one executable: default objects first, strict engine after, layout script and check',
                     status='PASS', default_compiles=len(default)))

    # Every default compile command equals the two-executable build's.
    if BASE.exists():
        before = recipe('-B', 'build/tomokv', root=BASE)
        assert before.returncode == 0, before.stderr
        key = lambda c: c[c.index('-o') + 1]
        old = {key(c): c for c in compiles(before.stdout) if not any(x.startswith('-DTOMO_STRICT') for x in c)}
        new = {key(c): c for c in default}
        assert set(old) == set(new), sorted(set(old) ^ set(new))
        differing = sorted(k for k in old if old[k] != new[k])
        assert differing == [], differing
        rows.append(dict(name='default compile commands identical to the two-executable build', status='PASS',
                         compared=len(old), differing=differing,
                         note='includes the selector (its source changed; strict_boot_align.py no longer runs)'))

    install = recipe('-W', 'Makefile', 'install', 'DESTDIR=/nonexistent-destdir')
    assert install.returncode == 0, install.stderr
    inst = [l for l in install.stdout.splitlines() if l.startswith('install -m755')]
    assert inst == ['install -m755 build/tomokv /nonexistent-destdir/usr/local/bin/'], inst
    rows.append(dict(name='install installs only tomokv', status='PASS'))

    elsewhere = recipe('-B', 'BUILD_ROOT=build/strict6single/contract-root', 'build/strict6single/contract-root/tomokv')
    assert elsewhere.returncode == 0, elsewhere.stderr
    assert 'strict-engine' not in elsewhere.stdout and 'TOMO_STRICT_BUILD=1' not in elsewhere.stdout
    rows.append(dict(name='other build roots link only the default engine unless asked', status='PASS'))

    for target in ('asan', 'tsan'):
        dry = recipe(target)
        assert dry.returncode == 0, dry.stderr
        assert 'TOMO_STRICT_ENGINE_LINK=1' in dry.stdout, target + ' does not link the strict engine'
        rows.append(dict(name=target + ' builds one executable with both engines', status='PASS'))

    guard = recipe('TOMO_STRICT_RECURSION=1', 'all')
    assert guard.returncode != 0 and 'recursive strict build lost TOMO_STRICT_BUILD=1' in guard.stderr
    guard = recipe('TOMO_STRICT_ENGINE=1', 'all')
    assert guard.returncode != 0 and 'the strict engine requires TOMO_STRICT_BUILD=1' in guard.stderr
    rows.append(dict(name='strict recursion guards', status='PASS'))

    fresh = recipe('-W', 'third_party/lua/lstring.c', 'build/tomokv')
    assert fresh.returncode == 0, fresh.stderr
    assert any(' -o build/tomokv ' in l for l in fresh.stdout.splitlines()), 'Lua edit did not relink'
    assert 'TOMO_STRICT_ENGINE=1 TOMO_STRICT_RECURSION=1 strict-engine-objects' in fresh.stdout
    rows.append(dict(name='Lua edit refreshes the one executable', status='PASS'))
    out.write_text(json.dumps(rows, indent=2) + '\n')
    for row in rows:
        print('PASS', row['name'])


if __name__ == '__main__':
    main()
