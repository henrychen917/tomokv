#!/usr/bin/env python3
"""L2b forced owner schedules and retained L2a regressions; no server boots."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
CORE = [('strict3mget', 9), ('strict3gate', 53), ('strictplumb', 8), ('rl12strictfix', 44)]
ATOMIC = ['strict3mget-' + name for name in (
    'current', 'bundle', 'visible', 'fallback', 'expiry', 'expiry-pause',
    'expiry-snapshot', 'expiry-retirement', 'expiry-versioned', 'instant', 'hot', 'script-gc',
    'validate-expiry')]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='0-7'); p.add_argument('--build-cores', default='0-111')
    p.add_argument('--flavors', default='release,asan,tsan')
    p.add_argument('--skip-build', action='store_true')
    p.add_argument('--negative', action='store_true'); p.add_argument('--model', action='store_true')
    a = p.parse_args(); out = a.output.resolve(); out.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, 'LC_ALL': 'C', 'ASAN_OPTIONS': 'detect_leaks=1:abort_on_error=1',
           'UBSAN_OPTIONS': 'halt_on_error=1', 'TSAN_OPTIONS': 'halt_on_error=1'}
    rows = []
    for flavor in a.flavors.split(','):
        assert flavor in ('release', 'asan', 'tsan')
        if not a.skip_build:
            with (out / (flavor + '-build.log')).open('w') as log:
                subprocess.run(['taskset', '-c', a.build_cores, 'make', '-C', str(ROOT),
                    '-f', 'tests/strictplumb_fixture.mk', '-j12', 'FLAVOR=' + flavor,
                    'strictplumb-fixture', 'strictplumb-atomic'], stdout=log,
                    stderr=subprocess.STDOUT, check=True, env=env)
        root = ROOT / 'build/strictplumb/fixtures' / flavor
        binaries = {name: hashlib.sha256((root / name).read_bytes()).hexdigest()
                    for name in ('unit', 'atomic-unit')}
        cases = [('unit', name, [], count) for name, count in CORE]
        cases += [('atomic-unit', name, ['1s', '1'], None) for name in ATOMIC + ['plain_blocking_1']]
        for binary, case, args, armed in cases:
            command = ['taskset', '-c', a.cores]
            if flavor == 'tsan': command += ['setarch', 'x86_64', '-R']
            command += [str(root / binary), case, *args]
            path = out / (flavor + '-' + case + '.log')
            with path.open('w') as log:
                try:
                    rc = subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT,
                                        timeout=120).returncode
                except subprocess.TimeoutExpired:
                    rc = 124
            content = path.read_text()
            count = content.count('ARMED ' + case + ' ')
            ok = rc == 0 and (armed is None or count == armed)
            row = dict(flavor=flavor, test=case, status='PASS' if ok else 'FAIL',
                       returncode=rc, log=str(path), binary=str(root / binary),
                       sha256=binaries[binary])
            if armed is not None: row.update(armed=count, expected_armed=armed)
            rows.append(row); print(json.dumps(row), flush=True)
            (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    if a.negative:
        subprocess.run([sys.executable, str(ROOT / 'tests/strict3mget_negative.py'),
                        '--output', str(out / 'negative-controls'), '--cores', a.build_cores], check=True)
    if a.model:
        with (out / 'model.log').open('w') as log:
            subprocess.run(['taskset', '-c', a.build_cores, sys.executable,
                str(ROOT / 'tools/strictorder3_model.py'), '--mechanisms', 'IOP',
                '--multi', 'STRICT-READ', '--cut-policy', 'sample', '--jobs', '8',
                '--output', str(out / 'model.json')], stdout=log, stderr=subprocess.STDOUT, check=True)
    return int(any(row['status'] != 'PASS' for row in rows))


if __name__ == '__main__':
    raise SystemExit(main())
