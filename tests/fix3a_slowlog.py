#!/usr/bin/env python3
"""D4 candidate: a woken BLPOP's original command survives its waker's SLOWLOG RESET.

The stall11 r3_repro.py schedule, with a mandatory blocked-client witness and exact checks.
No timing tolerance or optional arm: every fresh key must park and every log must match Redis.
"""
import argparse
import collections
import json
from pathlib import Path
import time

from _lib import Conn
from frontrun11 import Boot


def leg(args, mode, atomic, oracle):
    tag = 'redis' if oracle else '%s-a%d' % (mode, atomic)
    counts = collections.Counter()
    with Boot(args, Path(args.output) / tag, mode, 'uring', atomic, oracle) as server:
        c = server.c
        c.must('CONFIG', 'SET', 'slowlog-log-slower-than', 0)
        for trial in range(args.trials):
            key = 'fix3a:slowlog:%d' % trial
            waiter = Conn('127.0.0.1', server.port, timeout=10)
            try:
                waiter.send('BLPOP', key, 0)
                deadline = time.monotonic() + 5
                while True:
                    info = c.must('INFO', 'clients').decode().splitlines()
                    if 'blocked_clients:1' in info:
                        break
                    assert time.monotonic() < deadline, 'BLPOP never parked on the fresh key'
                    time.sleep(.005)
                assert c.must('MULTI') == b'OK'
                assert c.must('LPUSH', key, 'foo') == b'QUEUED'
                assert c.must('SLOWLOG', 'RESET') == b'QUEUED'
                assert c.must('EXEC') == [1, b'OK']
                assert waiter.read() == [key.encode(), b'foo']
                log = c.must('SLOWLOG', 'GET')
                commands = [' '.join(arg.decode() for arg in entry[3]).replace(key, 'l')
                            for entry in log[:3]]
                counts[' | '.join(commands)] += 1
            finally:
                waiter.close()
    result = dict(counts)
    print('%s: %s' % (tag, result), flush=True)
    (Path(args.output) / (tag + '.json')).write_text(json.dumps(result, indent=2) + '\n')
    assert counts['BLPOP l 0 | SLOWLOG RESET'] == args.trials, (tag, result)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--oracle', type=Path)
    p.add_argument('--cores', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--trials', type=int, default=40)
    p.add_argument('--modes', nargs='+', default=['2s', '1s'])
    p.add_argument('--atomics', nargs='+', type=int, default=[0, 1])
    args = p.parse_args()
    args.stall = 10
    assert args.trials > 0
    args.output.mkdir(parents=True, exist_ok=True)
    failures = []
    for mode, atomic, oracle in [('2s', 1, True)] * bool(args.oracle) + [
            (m, a, False) for m in args.modes for a in args.atomics]:
        try:
            leg(args, mode, atomic, oracle)
        except Exception as error:
            failures.append((mode, atomic, oracle, str(error)))
            print('FAIL', failures[-1], flush=True)
    return bool(failures)


if __name__ == '__main__':
    raise SystemExit(main())
