#!/usr/bin/env python3
"""Correctness-window write latency, PRE/POST/POST/PRE on three strict boots.

Run alone on the reserved box. This uses the delayed-commit correctness probe,
not the gate's performance instrument; keep raw quantiles and overlap counters.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
from rlhash_lane import boot
from strict_order_lane import config

ROOT = Path(__file__).resolve().parents[1]
CONFIGS = ('1s-rl1-ro0-at1-epoll', '1s-rl1-ro1-at1-uring', '2s-rl0-ro0-at1-epoll')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--pre', required=True, type=Path)
    p.add_argument('--post', required=True, type=Path)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--port', required=True, type=int)
    p.add_argument('--cores', default='0-7')
    p.add_argument('--client-cores', default='8-15')
    p.add_argument('--seconds', type=float, default=5)
    a = p.parse_args()
    out = a.output.resolve(); out.mkdir(parents=True, exist_ok=True)
    rows = []
    for name in CONFIGS:
        for index, arm in enumerate(('PRE', 'POST', 'POST', 'PRE'), 1):
            trial = out / f'{name}-{index}-{arm}'; trial.mkdir(exist_ok=True)
            binary = a.pre if arm == 'PRE' else a.post
            with boot(binary.resolve(), a.port, a.cores, trial, **config(name),
                      extra=['--strict-order', '1']):
                cmd = ['taskset', '-c', a.client_cores, sys.executable,
                       str(ROOT / 'tests/strict_order_probe.py'), '--port', str(a.port),
                       '--cell', 'watermark-ack', '--seconds', str(a.seconds), '--require-zero']
                with (trial / 'probe.log').open('w') as log:
                    rc = subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT,
                                        env={**os.environ, 'LC_ALL': 'C'},
                                        timeout=max(60, a.seconds * 3)).returncode
            results = [json.loads(line) for line in (trial / 'probe.log').read_text().splitlines()
                       if line.startswith('{')]
            result = results[-1] if results else {}
            row = dict(configuration=name, arm=arm, sequence=index, returncode=rc,
                       result=result, log=str(trial / 'probe.log'))
            rows.append(row); print(json.dumps(row), flush=True)
            (out / 'result.json').write_text(json.dumps(rows, indent=2) + '\n')
            assert rc == 0 and result['checks'] > 0 and result['counters']['atomic_commit_windows'] > 0, row
            if arm == 'POST':
                assert result['counters']['strict_order_waits_ack_watermark'] > 0, 'ack hold did not arm'
    summary = []
    for name in CONFIGS:
        before = [r['result']['ack_latency_us'] for r in rows
                  if r['configuration'] == name and r['arm'] == 'PRE']
        after = [r['result']['ack_latency_us'] for r in rows
                 if r['configuration'] == name and r['arm'] == 'POST']
        row = dict(configuration=name, PRE=before, POST=after)
        for quantile in ('p50', 'p99'):
            pre = sum(r[quantile] for r in before) / len(before)
            post = sum(r[quantile] for r in after) / len(after)
            row.update({f'mean_PRE_{quantile}_us': pre, f'mean_POST_{quantile}_us': post,
                        f'added_{quantile}_us': post - pre})
        summary.append(row)
    (out / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')


if __name__ == '__main__':
    main()
