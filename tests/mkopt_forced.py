#!/usr/bin/env python3
"""MKOPT forced owner schedules (tests/mkopt_checks.inc) and seeded-defect negative-controls.

No server boots. The positive checks run on the lean strictplumb fixtures (build them with
`make -f tests/strictplumb_fixture.mk FLAVOR=<flavor> strictplumb-atomic`).
Each negative-control image is a complete release fixture tree compiled with one
TOMO_MKOPT_NC_* macro (--build-nc builds it); its witness check must FAIL with the named text.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CHECKS = ['mkopt-false', 'mkopt-true', 'mkopt-round2', 'mkopt-hold']
# (macro, witness check, expected failure text)
CONTROLS = [
    ('SKIP_ROUND2', 'mkopt-round2', 'a detected change MUST retry the whole wave'),
    ('LATE_MARK', 'mkopt-true-overwrite', 'overwrite MUST invalidate the lean attempt'),
    ('HOLD_IGNORES_KEYS', 'mkopt-hold', 'MUST be held'),
    # MKOPT3: a decided version above the cut now takes the remote check (bounded by its horizon),
    # so the control's witness is the undecided version, which must keep the owner wave.
    ('VERSIONED_REMOTE', 'mkopt-true-versioned-undecided',
     'an undecided version MUST route its group to owner validation'),
    # STRICT10EFF: the 1024-bit hold filter drops a key; the older-frame memo forgets a frame's keys.
    ('STRICT10_FILTER', 'mkopt-hold', 'MUST be held'),
    ('STRICT10_MEMO', 'mkopt-hold', 'the memo path MUST find the older unfinished write'),
]
FIX = ('-std=c++20 -O1 -g -Wall -Wextra -march=native -pthread -fno-omit-frame-pointer -no-pie '
       '-DTOMO_MDBQSBR_TEST -DTOMO_CORE_CONCURRENCY_TEST -I. -DTOMO_STRICT_BUILD=1 '
       '-Dtomo=tomo_strict -O2')


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(command, env, log, timeout):
    with log.open('w') as handle:
        try:
            return subprocess.run(command, env=env, stdout=handle, stderr=subprocess.STDOUT,
                                  timeout=timeout).returncode
        except subprocess.TimeoutExpired:
            return 124


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='0-7'); p.add_argument('--build-cores', default='0-55')
    p.add_argument('--flavors', default='release')
    p.add_argument('--fixtures', default='build/strictplumb/fixtures',
                   help='root holding <flavor>/atomic-unit (lean fixtures)')
    p.add_argument('--negative', action='store_true'); p.add_argument('--build-nc', action='store_true')
    p.add_argument('--nc', default='', help='comma list of negative-control macros (default: all)')
    p.add_argument('--nc-root', default='build/mkopt/nc')
    a = p.parse_args(); out = a.output.resolve(); out.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, 'LC_ALL': 'C', 'ASAN_OPTIONS': 'detect_leaks=1:abort_on_error=1',
           'UBSAN_OPTIONS': 'halt_on_error=1', 'TSAN_OPTIONS': 'halt_on_error=1'}
    rows = []
    for flavor in [f for f in a.flavors.split(',') if f]:
        binary = ROOT / a.fixtures / flavor / 'atomic-unit'
        digest = sha(binary)
        for check in CHECKS:
            command = ['taskset', '-c', a.cores]
            if flavor == 'tsan': command += ['setarch', 'x86_64', '-R']
            command += [str(binary), check, '1s', '1']
            log = out / f'{flavor}-{check}.log'
            rc = run(command, env, log, 300)
            text = log.read_text()
            ok = rc == 0 and f'ARMED {check}' in text and ' PASS' in text
            row = dict(flavor=flavor, test=check, status='PASS' if ok else 'FAIL', returncode=rc,
                       armed=text.count('ARMED '), log=str(log), binary=str(binary), sha256=digest)
            rows.append(row); print(json.dumps(row), flush=True)
            (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    if a.negative:
        wanted = [m for m in a.nc.split(',') if m]
        for macro, witness, expected in CONTROLS:
            if wanted and macro not in wanted: continue
            root = ROOT / a.nc_root / macro
            if a.build_nc:
                with (out / f'negative-control-{macro}.build.log').open('w') as log:
                    subprocess.run(['taskset', '-c', a.build_cores, 'make', '-C', str(ROOT), '-f',
                                    'tests/strictplumb_fixture.mk', '-j56', 'FLAVOR=release',
                                    f'FIXROOT={a.nc_root}/{macro}',
                                    f'FIXFLAGS={FIX} -DTOMO_MKOPT_NC_{macro}', 'strictplumb-atomic'],
                                   stdout=log, stderr=subprocess.STDOUT, check=True, env=env)
            binary = root / 'atomic-unit'
            log = out / f'negative-control-{macro}.witness.log'
            rc = run(['taskset', '-c', a.cores, str(binary), witness, '1s', '1'], env, log, 300)
            text = log.read_text()
            caught = rc != 0 and expected in text
            row = dict(test=f'negative-control {macro}', witness=witness, status='PASS' if caught else 'FAIL',
                       expected_failure=expected, witness_returncode=rc, log=str(log),
                       binary=str(binary), sha256=sha(binary))
            rows.append(row); print(json.dumps(row), flush=True)
            (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    status = 'PASS' if rows and all(r['status'] == 'PASS' for r in rows) else 'FAIL'
    (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
    print(json.dumps(dict(status=status, rows=len(rows))), flush=True)
    return 0 if status == 'PASS' else 1


if __name__ == '__main__':
    raise SystemExit(main())
