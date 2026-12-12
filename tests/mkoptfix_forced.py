#!/usr/bin/env python3
"""MKOPTFIX forced owner schedule of the prototype A deadlock (tests/mkoptfix_checks.inc).

No server boots. The row 'mkoptfix' runs on the lean strict owner fixtures (Strict3: production
owners, parser, write gate and deferred poll), built with
  make -f tests/strictplumb_fixture.mk FLAVOR=<flavor> strictplumb-fixture
and must PASS on every flavor. --negative runs the same row on a release fixture tree compiled with
TOMO_MKOPTFIX_NC_OWN_PARK (the unfixed own-undecided park for the claim fallback; --build-nc builds
it): the witness must reach the cycle (ARMED witness lines) and FAIL with the named text.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
ROW = 'mkoptfix'
EXPECTED_ARMED = 3  # 'ARMED mkoptfix ' lines of a passing run
NC_MACRO = 'OWN_PARK'
NC_ROOT = 'build/mkoptfix/nc/OWN_PARK'
NC_TEXT = 'the claim fallback and a younger MSET of its connection MUST NOT wait for each other'
NC_WITNESS = 'ARMED witness owner 1 atomic_deferred_: 2 fragment(s) of E, 1 of W'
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
    p.add_argument('--build-cores', default='0-55')
    p.add_argument('--flavors', default='release,asan,tsan')
    p.add_argument('--fixtures', default='build/strictplumb/fixtures',
                   help='root holding <flavor>/unit (lean fixtures)')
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
        for rep in range(a.repeat):
            command = ['taskset', '-c', a.cores]
            if flavor == 'tsan': command += ['setarch', 'x86_64', '-R']
            command += [str(binary), ROW]
            path = out / f'{flavor}-{ROW}-{rep}.log'
            rc, text = run(command, path, env)
            armed = text.count(f'ARMED {ROW} ')
            ok = rc == 0 and armed == EXPECTED_ARMED and 'ARMED mkoptfix PASS' in text
            record(dict(flavor=flavor, test=ROW, repeat=rep, status='PASS' if ok else 'FAIL',
                        returncode=rc, armed=armed, expected_armed=EXPECTED_ARMED, log=str(path),
                        command=command, binary=str(binary), sha256=digest))
    if a.negative:
        if a.build_nc:
            with (out / f'negative-control-{NC_MACRO}.build.log').open('w') as log:
                subprocess.run(['taskset', '-c', a.build_cores, 'make', '-C', str(ROOT), '-f',
                                'tests/strictplumb_fixture.mk', '-j56', 'FLAVOR=release',
                                f'FIXROOT={NC_ROOT}', f'FIXFLAGS={FIX} -DTOMO_MKOPTFIX_NC_{NC_MACRO}',
                                'strictplumb-fixture'], stdout=log, stderr=subprocess.STDOUT,
                               check=True, env=env)
        binary = ROOT / NC_ROOT / 'unit'
        command = ['taskset', '-c', a.cores, str(binary), ROW]
        path = out / f'negative-control-{NC_MACRO}.witness.log'
        rc, text = run(command, path, env)
        detected = rc != 0 and NC_TEXT in text and NC_WITNESS in text
        record(dict(test=f'negative-control {NC_MACRO}', witness=ROW, expected_failure=NC_TEXT,
                    expected_witness=NC_WITNESS, status='PASS' if detected else 'FAIL',
                    returncode=rc, log=str(path), binary=str(binary), sha256=sha(binary),
                    command=command, executed_as='seeded-defect witness: must fail'))
    status = 'PASS' if rows and all(r['status'] == 'PASS' for r in rows) else 'FAIL'
    print(json.dumps(dict(status=status, rows=len(rows))), flush=True)
    return 0 if status == 'PASS' else 1


if __name__ == '__main__':
    raise SystemExit(main())
