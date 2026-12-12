#!/usr/bin/env python3
"""STRICT5POLL forced owner schedules for the polling write gate (no server boots).

Runs tests/strict5poll_checks.inc on the strict owner fixtures (the polling write gate,
build/strictplumb/fixtures/<flavor>): the head-only poll, chain order, sorted insertion,
R6 under DEBUG holds, the sleep rule (completer, re-check and M wakes) and the two
negative-control witnesses in their product (passing) form.

--negative builds two seeded-defect release fixture trees (negative-controls) and requires
each witness to FAIL with its named message:
  TOMO_STRICT5POLL_NC_EARLY_RELEASE      the poll runs a deferred write before its predecessor
                                          is performed: MP and 2+2W witnesses must fail
  TOMO_STRICT5POLL_NC_NO_SLEEP_REGISTER  an owner sleeps without registering on its deferred
                                          connections or on M: the liveness witness (bounded
                                          1 s wait) must fail
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CORE = [('strict5poll', 8), ('strict5poll-nc-early', 1), ('strict5poll-nc-sleep', 1)]
FIX = ('-std=c++20 -O1 -g -Wall -Wextra -march=native -pthread -fno-omit-frame-pointer -no-pie '
       '-DTOMO_MDBQSBR_TEST -DTOMO_CORE_CONCURRENCY_TEST -I. -DTOMO_STRICT_BUILD=1 -Dtomo=tomo_strict -O2')
# (macro, witness selector, expected failure text)
CONTROLS = [
    ('EARLY_RELEASE', 'strict5poll-nc-early-mp',
     'MP: a deferred write MUST NOT run before its predecessor is performed'),
    ('EARLY_RELEASE', 'strict5poll-nc-early-22w', '2+2W: the final state x=1, y=1 is forbidden'),
    ('NO_SLEEP_REGISTER', 'strict5poll-nc-sleep',
     'liveness: a sleeping owner MUST be rung by its predecessor\'s completion within 1 s'),
]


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
    p.add_argument('--cores', default='0-7'); p.add_argument('--build-cores', default='0-111')
    p.add_argument('--flavors', default='release,asan,tsan')
    p.add_argument('--skip-build', action='store_true')
    p.add_argument('--repeat', type=int, default=1)
    p.add_argument('--negative', action='store_true')
    a = p.parse_args(); out = a.output.resolve(); out.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, 'LC_ALL': 'C', 'ASAN_OPTIONS': 'detect_leaks=1:abort_on_error=1',
           'UBSAN_OPTIONS': 'halt_on_error=1', 'TSAN_OPTIONS': 'halt_on_error=1'}
    rows = []

    def record(row):
        rows.append(row); print(json.dumps(row), flush=True)
        (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')

    if a.negative:
        for macro in sorted({c[0] for c in CONTROLS}):
            root = f'build/strict5poll/nc/{macro}'
            if not a.skip_build:
                with (out / f'negative-control-{macro}.build.log').open('w') as log:
                    subprocess.run(['taskset', '-c', a.build_cores, 'make', '-C', str(ROOT), '-f',
                                    'tests/strictplumb_fixture.mk', '-j16', 'FLAVOR=release',
                                    f'FIXROOT={root}', f'FIXFLAGS={FIX} -DTOMO_STRICT5POLL_NC_{macro}',
                                    'strictplumb-fixture'], stdout=log, stderr=subprocess.STDOUT,
                                   check=True, env=env)
        for macro, witness, expected in CONTROLS:
            binary = ROOT / f'build/strict5poll/nc/{macro}' / 'unit'
            command = ['taskset', '-c', a.cores, str(binary), witness]
            path = out / f'negative-control-{macro}-{witness}.log'
            rc, text = run(command, path, env)
            detected = rc != 0 and expected in text and 'ARMED witness' in text
            record(dict(test='negative-control-' + macro, witness=witness, expected_failure=expected,
                        status='PASS' if detected else 'FAIL', returncode=rc, log=str(path),
                        binary=str(binary), sha256=sha(binary), command=command,
                        executed_as='seeded-defect witness: must fail'))
        return int(any(row['status'] != 'PASS' for row in rows))
    for flavor in a.flavors.split(','):
        assert flavor in ('release', 'asan', 'tsan')
        if not a.skip_build:
            with (out / (flavor + '-build.log')).open('w') as log:
                subprocess.run(['taskset', '-c', a.build_cores, 'make', '-C', str(ROOT),
                    '-f', 'tests/strictplumb_fixture.mk', '-j16', 'FLAVOR=' + flavor,
                    'strictplumb-fixture'], stdout=log, stderr=subprocess.STDOUT, check=True, env=env)
        binary = ROOT / 'build/strictplumb/fixtures' / flavor / 'unit'
        digest = sha(binary)
        for rep in range(a.repeat):
            for case, armed in CORE:
                command = ['taskset', '-c', a.cores]
                if flavor == 'tsan': command += ['setarch', 'x86_64', '-R']
                command += [str(binary), case]
                path = out / f'{flavor}-{case}-{rep}.log'
                rc, content = run(command, path, env)
                count = content.count('ARMED ' + case + ' ')
                ok = rc == 0 and count == armed
                record(dict(flavor=flavor, test=case, repeat=rep, status='PASS' if ok else 'FAIL',
                            returncode=rc, armed=count, expected_armed=armed, log=str(path),
                            command=command, binary=str(binary), sha256=digest))
    return int(any(row['status'] != 'PASS' for row in rows))


if __name__ == '__main__':
    raise SystemExit(main())
