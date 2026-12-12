#!/usr/bin/env python3
"""MKOPTFIX2 forced owner schedules of the prototype A claim-fallback stalls (tests/mkoptfix2_checks.inc).

No server boots. The rows run on the lean strict owner fixtures (Strict3: production owners, parser,
write gate, retry lanes), built with
  make -f tests/strictplumb_fixture.mk FLAVOR=<flavor> strictplumb-fixture
and must PASS on every flavor:
  mkoptfix2-slow-lane  a claim fallback participant waiting before placement is polled every pass
  mkoptfix2-older      the claim fallback waits until every older op of its connection is Done
--negative runs each row on a release fixture tree compiled with its negative-control macro
(--build-nc builds them): TOMO_MKOPTFIX2_NC_SLOW_ARRIVAL (the slow lane, as before the fix) and
TOMO_MKOPTFIX2_NC_NO_WAIT (the fallback dispatches with older ops in flight). Each witness must
reach its schedule (ARMED witness line) and FAIL with the named text.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
ROWS = [  # row, ARMED prefix, expected count, PASS line
    ('mkoptfix2-slow-lane', 'ARMED mkoptfix2 ', 3, 'ARMED mkoptfix2 PASS'),
    ('mkoptfix2-older', 'ARMED mkoptfix2-older ', 2, 'ARMED mkoptfix2-older PASS'),
]
NCS = [  # macro, row, expected failure text, expected witness line
    ('SLOW_ARRIVAL', 'mkoptfix2-slow-lane',
     'a claim fallback participant waiting before placement MUST be polled every owner pass',
     "ARMED witness E_A waits for arrival in owner 1's slow lane (24 parked fragment(s) in the slow lane)"),
    ('NO_WAIT', 'mkoptfix2-older',
     'a younger frame of the connection MUST NOT queue behind the claim fallback while the fallback '
     'waits for an older op',
     'ARMED witness claim fallback dispatched with W0 and W1 in flight: 1 (fragment on A deferred: 1)'),
]
FIX = ('-std=c++20 -O1 -g -Wall -Wextra -march=native -pthread -fno-omit-frame-pointer -no-pie '
       '-DTOMO_MDBQSBR_TEST -DTOMO_CORE_CONCURRENCY_TEST -I. -DTOMO_STRICT_BUILD=1 '
       '-Dtomo=tomo_strict -O2')


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(command, path, env, timeout=300):
    with path.open('w') as log:
        try:
            rc = subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT,
                                timeout=timeout).returncode
        except subprocess.TimeoutExpired:
            rc = 124
    return rc, path.read_text()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='0-7', help='eight CPUs (the fixture requires eight)')
    p.add_argument('--build-cores', default='16-63')
    p.add_argument('--flavors', default='release,asan,tsan')
    p.add_argument('--fixtures', default='build/strictplumb/fixtures',
                   help='root holding <flavor>/unit (lean fixtures)')
    p.add_argument('--nc-root', default='build/mkoptfix2/nc')
    p.add_argument('--repeat', type=int, default=1)
    p.add_argument('--negative', action='store_true')
    p.add_argument('--build-nc', action='store_true')
    a = p.parse_args(); out = a.output.resolve(); out.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, 'LC_ALL': 'C', 'ASAN_OPTIONS': 'detect_leaks=1:abort_on_error=1',
           'UBSAN_OPTIONS': 'halt_on_error=1', 'TSAN_OPTIONS': 'halt_on_error=1'}
    rows = []

    def record(row):
        rows.append(row); print(json.dumps(row), flush=True)
        (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')

    for flavor in [f for f in a.flavors.split(',') if f]:
        assert flavor in ('release', 'asan', 'tsan')
        binary = ROOT / a.fixtures / flavor / 'unit'
        digest = sha(binary)
        for row, prefix, expected, passed in ROWS:
            for rep in range(a.repeat):
                command = ['taskset', '-c', a.cores]
                if flavor == 'tsan': command += ['setarch', 'x86_64', '-R']
                command += [str(binary), row]
                path = out / f'{flavor}-{row}-{rep}.log'
                rc, text = run(command, path, env)
                armed = text.count(prefix)
                ok = rc == 0 and armed == expected and passed in text
                record(dict(flavor=flavor, test=row, repeat=rep, status='PASS' if ok else 'FAIL',
                            returncode=rc, armed=armed, expected_armed=expected, log=str(path),
                            command=command, binary=str(binary), sha256=digest))
    if a.negative:
        for macro, row, text_expected, witness in NCS:
            nc_root = f'{a.nc_root}/{macro}'
            if a.build_nc:
                with (out / f'negative-control-{macro}.build.log').open('w') as log:
                    subprocess.run(['taskset', '-c', a.build_cores, 'make', '-C', str(ROOT), '-f',
                                    'tests/strictplumb_fixture.mk', '-j48', 'FLAVOR=release',
                                    f'FIXROOT={nc_root}', f'FIXFLAGS={FIX} -DTOMO_MKOPTFIX2_NC_{macro}',
                                    'strictplumb-fixture'], stdout=log, stderr=subprocess.STDOUT,
                                   check=True, env=env)
            binary = ROOT / nc_root / 'unit'
            command = ['taskset', '-c', a.cores, str(binary), row]
            path = out / f'negative-control-{macro}.witness.log'
            rc, text = run(command, path, env)
            detected = rc != 0 and text_expected in text and witness in text
            record(dict(test=f'negative-control {macro}', witness=row, expected_failure=text_expected,
                        expected_witness=witness, status='PASS' if detected else 'FAIL',
                        returncode=rc, log=str(path), binary=str(binary), sha256=sha(binary),
                        command=command, executed_as='seeded-defect witness: must fail'))
    status = 'PASS' if rows and all(r['status'] == 'PASS' for r in rows) else 'FAIL'
    print(json.dumps(dict(status=status, rows=len(rows))), flush=True)
    return 0 if status == 'PASS' else 1


if __name__ == '__main__':
    raise SystemExit(main())
