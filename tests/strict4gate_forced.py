#!/usr/bin/env python3
"""strict4gate forced owner schedules (no server boots).

Runs the strict4gate rows on the strict owner fixtures (release/ASAN/TSAN; the polling write
gate): the gate fast path (a quiet-owner read never loads its poisoned strict tail; an NB write
with a performed predecessor takes one strict-tail access), R6 followers on the slow path,
allocation-free steady-state deferral and release (G, R6 and M gates), a busy owner that neither
the IO backstop nor the completer rings (its poll runs the chain), a multi-owner group whose
fragments both owners' polls run (R1), the connection-to-chain table (growth, backward-shift
erase), and the F8 unclassified-write witness in its product form.
The retained L2a/L2b and strict3fix rows are run by tests/strict3mget_forced.py and
tests/strict3fix_forced.py.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CORE = [('strict4gate', 6), ('strict4gate-nc-unclassified', 1)]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='0-7'); p.add_argument('--build-cores', default='0-111')
    p.add_argument('--flavors', default='release,asan,tsan')
    p.add_argument('--skip-build', action='store_true')
    p.add_argument('--repeat', type=int, default=1)
    a = p.parse_args(); out = a.output.resolve(); out.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, 'LC_ALL': 'C', 'ASAN_OPTIONS': 'detect_leaks=1:abort_on_error=1',
           'UBSAN_OPTIONS': 'halt_on_error=1', 'TSAN_OPTIONS': 'halt_on_error=1'}
    rows = []
    for flavor in a.flavors.split(','):
        assert flavor in ('release', 'asan', 'tsan')
        if not a.skip_build:
            with (out / (flavor + '-build.log')).open('w') as log:
                subprocess.run(['taskset', '-c', a.build_cores, 'make', '-C', str(ROOT),
                    '-f', 'tests/strictplumb_fixture.mk', '-j32', 'FLAVOR=' + flavor,
                    'strictplumb-fixture', 'strictplumb-atomic'], stdout=log,
                    stderr=subprocess.STDOUT, check=True, env=env)
        binary = ROOT / 'build/strictplumb/fixtures' / flavor / 'unit'
        digest = hashlib.sha256(binary.read_bytes()).hexdigest()
        for rep in range(a.repeat):
            for case, armed in CORE:
                command = ['taskset', '-c', a.cores]
                if flavor == 'tsan': command += ['setarch', 'x86_64', '-R']
                command += [str(binary), case]
                path = out / f'{flavor}-{case}-{rep}.log'
                with path.open('w') as log:
                    try:
                        rc = subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT,
                                            timeout=300).returncode
                    except subprocess.TimeoutExpired:
                        rc = 124
                content = path.read_text()
                count = content.count('ARMED ' + case + ' ')
                ok = rc == 0 and count == armed
                row = dict(flavor=flavor, test=case, repeat=rep, status='PASS' if ok else 'FAIL',
                           returncode=rc, armed=count, expected_armed=armed, log=str(path),
                           command=command, binary=str(binary), sha256=digest)
                rows.append(row); print(json.dumps(row), flush=True)
                (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    return int(any(row['status'] != 'PASS' for row in rows))


if __name__ == '__main__':
    raise SystemExit(main())
