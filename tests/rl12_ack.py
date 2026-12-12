#!/usr/bin/env python3
"""IOP rule R: exact retirement schedules, NC3, and live third-party visibility.
The v1 reader-W bypass controls are retired: IOP has no global reader wait.
"""
import argparse
import json
from pathlib import Path
import subprocess
import sys
from rlhash_lane import boot
from strict_order_lane import STRICT_CONFIGS, config, run
from strict3gate_controls import cell

ROOT = Path(__file__).resolve().parents[1]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True); p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', default='0-7'); p.add_argument('--client-cores', default='128-135')
    p.add_argument('--build-cores', default='0-111'); p.add_argument('--port', type=int, required=True)
    p.add_argument('--seconds', type=float, default=3)
    p.add_argument('--no-build', action='store_true'); p.add_argument('--smoke', action='store_true')
    p.add_argument('--pre'); a = p.parse_args()
    out = a.output.resolve(); out.mkdir(parents=True, exist_ok=True)
    binary = ROOT/'build/strictplumb/fixtures/release/unit'
    with (out/'candidate-unit.log').open('w') as log:
        rc = subprocess.run(['taskset','-c',a.cores,str(binary),'strict3gate-ack'],
                            stdout=log,stderr=subprocess.STDOUT,timeout=90).returncode
    content = (out/'candidate-unit.log').read_text()
    assert rc == 0 and content.count('ARMED strict3gate ') == 5, content[-2000:]
    rows = [dict(kind='candidate',check='five exact-X retirement schedules',status='PASS')]
    a.output = out/'controls'
    if a.no_build:
        control = a.output/'negative-control-NC3'
        with (out/'negative-control.log').open('w') as log:
            rc = subprocess.run(['taskset','-c',a.cores,'stdbuf','-oL',str(control/'unit'),
                                 'strict3gate-ack'],stdout=log,stderr=subprocess.STDOUT,timeout=90).returncode
        content = (out/'negative-control.log').read_text()
        assert rc == 1 and 'ARMED witness ' in content and (
            'FAIL core concurrency: rule R blocks the acknowledged handoff witness' in content)
        rows.append(dict(kind='negative-control',control='NC3',status='PASS'))
    else:
        result = cell('NC3',a); assert result['status'] == 'PASS', result
        rows.append(result)
    names = ['1s-rl1-ro0-at1-epoll','1s-rl1-ro1-at1-uring'] if a.smoke else STRICT_CONFIGS
    for label,image in [('candidate',a.binary)] + ([('PRE',a.pre)] if a.pre else []):
        for name in names:
            trial = out/(label+'-'+name); trial.mkdir(exist_ok=True)
            with boot(image,a.port,a.cores,trial,**config(name),extra=('--strict-order','1','--databases','1')):
                row = run(trial,'watermark-ack','strict_order_probe.py',
                          ['--port',a.port,'--cell','watermark-ack','--seconds',a.seconds,'--require-zero'],
                          a.client_cores)
                rows.append(row)
    (out/'result.json').write_text(json.dumps(rows,indent=2)+'\n')
    return int(any(row['status'] != 'PASS' for row in rows))


if __name__ == '__main__': raise SystemExit(main())
