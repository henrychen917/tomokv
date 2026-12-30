#!/usr/bin/env python3
"""Gate adapter for deterministic publication and busy escape schedules."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
TARGETS = [('release', 'build/strictorder-unit'),
           ('asan', 'build/core-concurrency-mdbqsbr-asan'),
           ('tsan', 'build/core-concurrency-mdbqsbr-tsan')]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', required=True)
    p.add_argument('--cores', default='0-7')
    a = p.parse_args()
    out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    subprocess.run(['make', '-C', str(ROOT), '-q', *[target for _, target in TARGETS]], check=True)
    expected = 12 * 2 * 2 * 2  # cases, parser, read-local, atomic
    rows = []
    for flavor, target in TARGETS:
        command = (['setarch', 'x86_64', '-R'] if flavor == 'tsan' else []) + [
            'taskset', '-c', a.cores, str(ROOT / target), 'rl12pub']
        env = {**os.environ, 'LC_ALL': 'C', 'ASAN_OPTIONS': 'detect_leaks=1:abort_on_error=1',
               'UBSAN_OPTIONS': 'halt_on_error=1', 'TSAN_OPTIONS': 'halt_on_error=1:exitcode=66'}
        logfile = out / (flavor + '.log')
        with logfile.open('w') as log:
            rc = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, env=env, timeout=120).returncode
        armed = logfile.read_text().count('ARMED rl12pub ')
        row = dict(flavor=flavor, status='PASS' if rc == 0 and armed == expected else 'FAIL',
                   returncode=rc, armed=armed, expected=expected, log=str(logfile), argv=command,
                   sha256=hashlib.sha256((ROOT / target).read_bytes()).hexdigest())
        rows.append(row); print(json.dumps(row), flush=True)
        (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    return int(any(row['status'] != 'PASS' for row in rows))


if __name__ == '__main__':
    raise SystemExit(main())
