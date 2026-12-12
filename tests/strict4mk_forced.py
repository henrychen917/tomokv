#!/usr/bin/env python3
"""STRICT4MK forced owner schedules and seeded-defect negative-controls; no server boots.

Run after the strictplumb fixtures (release/asan/tsan) are built. Negative-control
images are complete release fixture trees compiled with one TOMO_STRICT4MK_NC_*
macro (FlatStore marks are inline in every object, so only a whole tree is a
faithful seeded defect); build them with --build-nc or pass them prebuilt.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CHECKS = ['strict4mk-false', 'strict4mk-true', 'strict4mk-f5', 'strict4mk-broad-ttl', 'strict4mk-ticket-join',
          'strict4mk-ticket-fallback', 'strict4mk-f4', 'strict4mk-f3', 'strict4mk-f6',
          'strict4mk-swapdb', 'strict4mk-swapdb-fallback']
# (macro, witness selector, expected failure text)
CONTROLS = [
    ('OLD_SERIAL', 'strict4mk-f5', 'F5: the broad reader MUST NOT validate across the reap'),
    ('NO_TICKET', 'strict4mk-true-versioned-null-ticket', 'versioned-null-ticket MUST invalidate'),
    ('NO_INPLACE_MARK', 'strict4mk-true-inplace', 'inplace MUST invalidate'),
    ('LOADER_READONLY', 'strict4mk-f3', 'F3: DEBUG RELOAD/LOADAOF MUST NOT take the certified read-only path'),
    ('NO_MAP_EPOCH', 'strict4mk-swapdb', 'a database map published after routing MUST fail the read'),
]
FIX = ('-std=c++20 -O1 -g -Wall -Wextra -march=native -pthread -fno-omit-frame-pointer -no-pie '
       '-DTOMO_MDBQSBR_TEST -DTOMO_CORE_CONCURRENCY_TEST -I. -DTOMO_STRICT_BUILD=1 -Dtomo=tomo_strict -O2')


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='0-7'); p.add_argument('--build-cores', default='0-55')
    p.add_argument('--flavors', default='release,asan,tsan')
    p.add_argument('--negative', action='store_true'); p.add_argument('--build-nc', action='store_true')
    a = p.parse_args(); out = a.output.resolve(); out.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, 'LC_ALL': 'C', 'ASAN_OPTIONS': 'detect_leaks=1:abort_on_error=1',
           'UBSAN_OPTIONS': 'halt_on_error=1', 'TSAN_OPTIONS': 'halt_on_error=1'}
    rows = []
    for flavor in [f for f in a.flavors.split(',') if f]:
        binary = ROOT / 'build/strictplumb/fixtures' / flavor / 'atomic-unit'
        digest = sha(binary)
        for check in CHECKS:
            command = ['taskset', '-c', a.cores]
            if flavor == 'tsan': command += ['setarch', 'x86_64', '-R']
            command += [str(binary), check, '1s', '1']
            log = out / f'{flavor}-{check}.log'
            with log.open('w') as handle:
                try:
                    rc = subprocess.run(command, env=env, stdout=handle, stderr=subprocess.STDOUT,
                                        timeout=300).returncode
                except subprocess.TimeoutExpired:
                    rc = 124
            text = log.read_text()
            ok = rc == 0 and f'ARMED {check}' in text and ' PASS' in text
            row = dict(flavor=flavor, test=check, status='PASS' if ok else 'FAIL', returncode=rc,
                       armed=text.count('ARMED '), log=str(log), binary=str(binary), sha256=digest)
            rows.append(row); print(json.dumps(row), flush=True)
            (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    if a.negative:
        for macro, witness, expected in CONTROLS:
            root = ROOT / 'build/strict4mk/nc' / macro
            if a.build_nc:
                with (out / f'negative-control-{macro}.build.log').open('w') as log:
                    subprocess.run(['taskset', '-c', a.build_cores, 'make', '-C', str(ROOT), '-f',
                                    'tests/strictplumb_fixture.mk', '-j14', 'FLAVOR=release',
                                    f'FIXROOT=build/strict4mk/nc/{macro}',
                                    f'FIXFLAGS={FIX} -DTOMO_STRICT4MK_NC_{macro}', 'strictplumb-atomic'],
                                   stdout=log, stderr=subprocess.STDOUT, check=True, env=env)
            binary = root / 'atomic-unit'
            run = subprocess.run(['taskset', '-c', a.cores, str(binary), witness, '1s', '1'],
                                 env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                 timeout=120)
            (out / f'negative-control-{macro}.witness.log').write_text(run.stdout)
            detected = run.returncode != 0 and expected in run.stdout
            row = dict(test='negative-control-' + macro, witness=witness, expected_failure=expected,
                       status='PASS' if detected else 'FAIL', returncode=run.returncode,
                       binary=str(binary), sha256=sha(binary), executed_as='defect witness only')
            rows.append(row); print(json.dumps(row), flush=True)
            (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    return int(any(row['status'] != 'PASS' for row in rows))


if __name__ == '__main__':
    raise SystemExit(main())
