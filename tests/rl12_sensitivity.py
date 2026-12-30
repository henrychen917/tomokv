#!/usr/bin/env python3
"""Require the LIVE same-key cells to kill the combined seeded ordering defect.

All translation units in the negative-control build use the three existing
TOMO_RLKEY_NC_* definitions. A crash, empty window, or client error is not a kill.
Each retry boots fresh state. A cell must expose the defect in one configuration at
least: in some the window is too short to be hit in seconds.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
from rlhash_lane import boot

ROOT = Path(__file__).resolve().parents[1]
CELLS = ('same-owner-read', 'same-owner-second', 'same-mget', 'same-hash')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for flag in ('binary', 'output'):
        p.add_argument('--' + flag, required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', default='0-7')
    p.add_argument('--client-cores', default='8-15')
    p.add_argument('--build-cores', default='0-111')
    p.add_argument('--smoke', action='store_true')
    a = p.parse_args()
    out = Path(a.output).resolve(); out.mkdir(parents=True, exist_ok=True)
    build = ROOT / 'build/rl12tests/negative-control-key'
    defs = '-DTOMO_RLKEY_NC_PARSE -DTOMO_RLKEY_NC_PLAN -DTOMO_RLKEY_NC_DRAIN'
    cmd = ['taskset', '-c', a.build_cores, 'make', '-C', str(ROOT), '-j24',
           'BUILD_ROOT=' + str(build), 'CXX=g++ ' + defs, str(build / 'tomokv')]
    (out / 'negative-control-build.json').write_text(json.dumps(cmd, indent=2) + '\n')
    with (out / 'negative-control-build.log').open('w') as log:
        subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT,
                       env={**os.environ, 'LC_ALL': 'C'}, check=True)
    rows = []
    configs = [(net, at, ro) for net in ('epoll', 'uring') for at in (0, 1) for ro in (0, 1)]
    if a.smoke: configs = [('epoll', 1, 0)]
    for net, at, ro in configs:
        for cell in CELLS:
            for arm, binary in [('positive', a.binary), ('negative-control', str(build / 'tomokv'))]:
                for attempt, seconds in enumerate((2, 5, 10), 1):
                    trial = out / f'{net}-at{at}-ro{ro}-{cell}-{arm}-{attempt}'
                    trial.mkdir(exist_ok=True)
                    with boot(binary, a.port, a.cores, trial, mode='1s', read_local=1,
                              reorder=ro, atomic=at, engine=net, extra=['--strict-order', '0']):
                        cmd = ['taskset', '-c', a.client_cores, sys.executable,
                               str(ROOT / 'tests/rlorder_probe.py'),
                               '--port', str(a.port), '--cell', cell, '--seconds', str(seconds),
                               '--max-seconds', str(seconds + 8), '--require-read-local', '1',
                               '--wconns', '8', '--rconns', '8', '--groups', '16',
                               '--json', str(trial / 'probe.json')]
                        with (trial / 'probe.log').open('w') as log:
                            rc = subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT,
                                                timeout=seconds + 40).returncode
                    res = json.loads((trial / 'probe.json').read_text())
                    armed = (res['checked'] >= 10000 and res['mset'] > 0 and
                             res['read_local_hits'] > 0 and not res['errors'])
                    if cell == 'same-hash': armed &= res['read_local_hash_hits'] > 0
                    killed = rc == 1 and res['mixed'] > 0 and not res['torn_value']
                    passed = armed and (killed if arm == 'negative-control' else rc == 0)
                    row = dict(net=net, atomic=at, reorder=ro, cell=cell, arm=arm,
                               attempt=attempt, status='PASS' if passed else 'FAIL',
                               probe_status=rc, armed=armed,
                               checked=res['checked'], regressions=res['mixed'],
                               local_hits=res['read_local_hits'], hash_hits=res['read_local_hash_hits'],
                               log=str(trial / 'probe.log'))
                    rows.append(row); print(json.dumps(row), flush=True)
                    (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
                    if passed: break
                    # A positive correctness failure is retained immediately for review.
                    if res['errors'] or res['torn_value'] or (arm == 'positive' and res['mixed']): return 1
                    if arm == 'positive' and (armed or rc not in (0, 2)):
                        return 1  # Never retry a crash or an armed failing positive probe.
                    # Only a vacuous positive arm spends another bounded fresh boot;
                    # any real correctness failure above remains immediately fatal.
                else:
                    print(f'window not hit: {net} atomic {at} reorder {ro} {cell}', flush=True)
    blind = [cell for cell in CELLS if not any(row['cell'] == cell and row['arm'] == 'negative-control' and
                                               row['status'] == 'PASS' for row in rows)]
    if blind: print('FAIL: no configuration opened the required window:', *blind)
    return int(bool(blind))


if __name__ == '__main__': raise SystemExit(main())
