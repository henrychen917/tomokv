#!/usr/bin/env python3
"""strict4fix forced schedules (no server boots).

strict4fix-mset / strict4fix-mget drive the reply-stall interleaving of the strictv merge
with real parse/dispatch/retire steps on one IO of the strict owner fixture: a frame held by
the STRICT4MK key-scoped hold is released when its keyed reader retires, while a connection
visited earlier in the IO's active order refills the IO's cut pool every pass. The fixed
re-admission re-parses the released frame at once (an MSET needs no cut; an MGET joins the
cut FIFO and is admitted ahead of the earlier connection's next reader). --negative builds
the negative-control TOMO_STRICT4FIX_NC_CUT_GATE (the merged code's re-admission, gated on
cut room) and requires both rows to fail with the starvation witness.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CORE = [('strict4fix-mset', 4), ('strict4fix-mget', 4)]
NC = 'CUT_GATE'
NC_WITNESS = ('a frame released by its keyed reader is re-parsed although connections ahead of it '
              'refill the cut pool every pass')
FIX = ('-std=c++20 -O1 -g -Wall -Wextra -march=native -pthread -fno-omit-frame-pointer -no-pie '
       '-DTOMO_MDBQSBR_TEST -DTOMO_CORE_CONCURRENCY_TEST -I. -DTOMO_STRICT_BUILD=1 -Dtomo=tomo_strict -O2')


def run_case(command, path, env):
    with path.open('w') as log:
        try:
            rc = subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT,
                                timeout=300).returncode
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
    if a.negative:
        root = 'build/strict4fix/nc/' + NC
        if not a.skip_build:
            with (out / 'nc-build.log').open('w') as log:
                subprocess.run(['taskset', '-c', a.build_cores, 'make', '-C', str(ROOT), '-f',
                                'tests/strictplumb_fixture.mk', '-j32', 'FLAVOR=release',
                                'FIXROOT=' + root, 'FIXFLAGS=' + FIX + ' -DTOMO_STRICT4FIX_NC_' + NC,
                                'strictplumb-fixture'], stdout=log, stderr=subprocess.STDOUT,
                               check=True, env=env)
        binary = ROOT / root / 'unit'
        digest = hashlib.sha256(binary.read_bytes()).hexdigest()
        for case, _ in CORE:
            command = ['taskset', '-c', a.cores, str(binary), case]
            path = out / f'negative-control-{NC}-{case}.log'
            rc, content = run_case(command, path, env)
            armed = content.count('ARMED ' + case + ' ')
            ok = rc != 0 and NC_WITNESS in content and armed == 2
            row = dict(flavor='release', test=case, negative_control='TOMO_STRICT4FIX_NC_' + NC,
                       status='PASS' if ok else 'FAIL', expected='fails with the starvation witness',
                       returncode=rc, armed=armed, log=str(path), command=command,
                       binary=str(binary), sha256=digest)
            rows.append(row); print(json.dumps(row), flush=True)
            (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
        return int(any(row['status'] != 'PASS' for row in rows))
    for flavor in a.flavors.split(','):
        assert flavor in ('release', 'asan', 'tsan')
        if not a.skip_build:
            with (out / (flavor + '-build.log')).open('w') as log:
                subprocess.run(['taskset', '-c', a.build_cores, 'make', '-C', str(ROOT),
                    '-f', 'tests/strictplumb_fixture.mk', '-j32', 'FLAVOR=' + flavor,
                    'strictplumb-fixture'], stdout=log, stderr=subprocess.STDOUT, check=True, env=env)
        binary = ROOT / 'build/strictplumb/fixtures' / flavor / 'unit'
        digest = hashlib.sha256(binary.read_bytes()).hexdigest()
        for rep in range(a.repeat):
            for case, armed in CORE:
                command = ['taskset', '-c', a.cores]
                if flavor == 'tsan': command += ['setarch', 'x86_64', '-R']
                command += [str(binary), case]
                path = out / f'{flavor}-{case}-{rep}.log'
                rc, content = run_case(command, path, env)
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
