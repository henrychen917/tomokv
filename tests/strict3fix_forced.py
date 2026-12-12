#!/usr/bin/env python3
"""strict3fix forced owner schedules (no server boots).

Runs the audit-fix rows on the strict owner fixtures: the core strict3fix row
(linear 64-task service, read-slot reuse, wrapped IO backstop, LB-frozen
doorbell, R7 snapshot/LB), the finding-6 witness rows in their
positive (product) form, and the blocking rows 1(a), 1(b) and 4.
The retained L2a/L2b rows are run by tests/strict3mget_forced.py.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CORE = [('strict3fix', 4)] + [('strict3fix-nc-' + name, 1) for name in
                              ('reserve', 'plain', 'group', 'group-draw', 'retire', 'retire-x')]
ATOMIC = ['strict3fix-priority', 'strict3fix-stale-probe', 'strict3fix-rearm']


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='0-7'); p.add_argument('--build-cores', default='0-111')
    p.add_argument('--flavors', default='release,asan,tsan')
    p.add_argument('--skip-build', action='store_true')
    a = p.parse_args(); out = a.output.resolve(); out.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, 'LC_ALL': 'C', 'ASAN_OPTIONS': 'detect_leaks=1:abort_on_error=1',
           'UBSAN_OPTIONS': 'halt_on_error=1', 'TSAN_OPTIONS': 'halt_on_error=1'}
    rows = []
    for flavor in a.flavors.split(','):
        assert flavor in ('release', 'asan', 'tsan')
        if not a.skip_build:
            with (out / (flavor + '-build.log')).open('w') as log:
                subprocess.run(['taskset', '-c', a.build_cores, 'make', '-C', str(ROOT),
                    '-f', 'tests/strictplumb_fixture.mk', '-j48', 'FLAVOR=' + flavor,
                    'strictplumb-fixture', 'strictplumb-atomic'], stdout=log,
                    stderr=subprocess.STDOUT, check=True, env=env)
        root = ROOT / 'build/strictplumb/fixtures' / flavor
        binaries = {name: hashlib.sha256((root / name).read_bytes()).hexdigest()
                    for name in ('unit', 'atomic-unit')}
        cases = [('unit', name, [], count) for name, count in CORE]
        cases += [('atomic-unit', name, ['1s', '1'], 1) for name in ATOMIC]
        for binary, case, args, armed in cases:
            command = ['taskset', '-c', a.cores]
            if flavor == 'tsan': command += ['setarch', 'x86_64', '-R']
            command += [str(root / binary), case, *args]
            path = out / (flavor + '-' + case + '.log')
            with path.open('w') as log:
                try:
                    rc = subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT,
                                        timeout=180).returncode
                except subprocess.TimeoutExpired:
                    rc = 124
            content = path.read_text()
            count = content.count('ARMED ' + case + ' ')
            ok = rc == 0 and count == armed
            row = dict(flavor=flavor, test=case, status='PASS' if ok else 'FAIL',
                       returncode=rc, armed=count, expected_armed=armed, log=str(path),
                       command=command, binary=str(root / binary), sha256=binaries[binary])
            rows.append(row); print(json.dumps(row), flush=True)
            (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    return int(any(row['status'] != 'PASS' for row in rows))


if __name__ == '__main__':
    raise SystemExit(main())
