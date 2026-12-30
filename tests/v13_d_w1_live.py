#!/usr/bin/env python3
"""Run only the notification batteries with the existing correctness suite fixtures."""
import argparse
import os
from pathlib import Path

from notifycompat import CASES
from rlhash_lane import boot
from strict_order_lane import oracle, run


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--scheduled', type=Path, help='tools/notifycompat_schedule.py image')
    parser.add_argument('--oracle', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--engine', choices=('epoll', 'uring'), required=True)
    parser.add_argument('--only', nargs='+', choices=[*CASES, 'order', 'redirect'])
    args = parser.parse_args()
    selected = set(args.only or [*CASES, 'order', 'redirect'])
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    os.environ['STRICTORDER_REDIS'] = str(args.oracle.resolve())
    common = ['127.0.0.1', args.port, '--oracle', '127.0.0.1', args.port + 1,
              '--mode', '1s', '--engine', args.engine, '--atomic', 1]
    results = []
    with oracle(args.port + 1, args.cores, out):
        for strict in (0, 1):
            for databases in (16, 1):
                for rl in (0, 1):
                    proof = out / f'strict{strict}-db{databases}-rl{rl}'
                    options = ('--bind', '127.0.0.1', '--databases', str(databases),
                               '--strict-order', str(strict))
                    cli = [*common, '--read-local', rl]
                    if selected - {'flush', 'redirect'}:
                        with boot(args.binary, args.port, args.cores, proof, engine=args.engine,
                                  read_local=rl, extra=options):
                            if 'order' in selected:
                                results.append(run(proof, 'order', 'notify_order.py',
                                                   [*cli, '--connect-cores', args.cores], args.cores))
                            for case in CASES:
                                if case in selected and case != 'flush':
                                    results.append(run(proof, case, 'notifycompat.py',
                                                       [*cli, '--databases', databases, '--case', case],
                                                       args.cores))
                    if 'flush' in selected:
                        durable = proof / 'aof'
                        with boot(args.binary, args.port, args.cores, durable, engine=args.engine,
                                  read_local=rl, extra=(*options, '--dir', str(durable),
                                                       '--appendonly', 'yes',
                                                       '--appendfsync', 'always')):
                            results.append(run(durable, 'flush', 'notifycompat.py',
                                               [*cli, '--databases', databases, '--case', 'flush'],
                                               args.cores))
                    if not strict and args.scheduled and 'redirect' in selected:
                        schedule = proof / 'schedule'
                        schedule.mkdir(parents=True)
                        os.environ['TOMO_NOTIFYCOMPAT_SCHEDULE_DIR'] = str(schedule)
                        with boot(args.scheduled, args.port, args.cores, schedule,
                                  engine=args.engine, read_local=rl, extra=options):
                            results.append(run(schedule, 'redirect', 'v13_d_w1_connect.py',
                                               [*cli, '--schedule', schedule], args.cores))
                        del os.environ['TOMO_NOTIFYCOMPAT_SCHEDULE_DIR']
    failed = [r['log'] for r in results if r['returncode']]
    print(f'{len(results) - len(failed)}/{len(results)} passed', *failed, sep='\n')
    return int(bool(failed))


if __name__ == '__main__':
    raise SystemExit(main())
