#!/usr/bin/env python3
"""What an owner learns about a shape of commands whose members differ in cost.

GET copies its value here (--zc-min 0), so a value of 2 MB is expensive and one of 10 bytes is cheap, and with
keys of one length both are one shape. ARCHITECTURE.md S10: two expensive services close together make a shape
suspect, then every service is timed, wherever it runs, and it is long if the expensive ones, without the
longest, take more time than the others. Before, a gather timed one service in 32 of a suspect shape, and 32
cheap ones in a row ended the examination: a shape in which one GET in 30 took nearly all of the time stayed
ordinary for as long as those came, and became long when they had stopped.

The counter-check: a server that is stopped for 3 ms fifty times a second makes cheap commands look expensive,
and their shapes must stay ordinary."""
import argparse
import os
from pathlib import Path
import signal
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server

ORDINARY, LONG = 1, 2


def frame(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args)


def pipeline(c, *commands):
    c.sock.sendall(b''.join(frame(*command) for command in commands))
    return [c.read() for _ in commands]


def keys_of(c, owner, letter, n):
    """n keys of 8 bytes on one worker."""
    found = []
    for at in range(0, 200000, 256):
        names = ['%s%07d' % (letter, i) for i in range(at, at + 256)]
        found += [k for k, row in zip(names, c.cmd('DEBUG', 'SHARDS', *names)) if row[1] == owner]
        if len(found) >= n: return found[:n]
    raise AssertionError('no keys on worker %d' % owner)


class Shape:
    """GET with an 8-byte key on worker 0, as DEBUG REORDER-LEARN TABLE shows it: state, samples, expensive
    ones among the last 32."""
    def __init__(self, c, command='GET', width=4):
        self.c, self.row = c, ('owner', '0', command, str(width))

    def __call__(self):
        for line in self.c.cmd('DEBUG', 'REORDER-LEARN', 'TABLE').decode().splitlines():
            parts = line.split()
            if tuple(parts[:4]) == self.row: return tuple(int(x) for x in parts[4:7])
        return 0, 0, 0


def units(c):
    return int(next(l for l in c.cmd('INFO').decode().split('\r\n') if l.startswith('fused_drain_batches:')).split(':')[1])


def mixed(run, server, label):
    with Resp(server.port) as c:
        shape = Shape(c)
        cheap, dear = keys_of(c, 0, 'c', 64), keys_of(c, 0, 'd', 4)
        pipeline(c, *[('SET', k, 'v' * 10) for k in cheap])
        for k in dear: c.cmd('SET', k, b'x' * (2 << 20))

        def gets(n, every=0):
            """n GETs in pipelines of 32, one in `every` for a large value."""
            before = units(c)
            for at in range(0, n, 32):
                pipeline(c, *[('GET', dear[i % 4] if every and i % every == every - 1 else cheap[i % 64])
                              for i in range(at, at + 32)])
            return n / (units(c) - before)

        def settle():
            """Ordinary, nothing expensive in its window, and no examination open: then one service in 32 is timed."""
            for _ in range(400):
                before = shape()[1]
                gets(64)
                state, samples, expensive = shape()
                if state == ORDINARY and not expensive and samples - before < 16: return True
            return False

        run.check(label + ': a cheap shape settles as ordinary', settle(), True)
        run.check(label + ': and runs in gathers', gets(3200), lambda n: n > 8)
        timed = []
        for _ in range(3):
            settle()
            for i in range(400):
                c.cmd('GET', dear[i % 4])
                if shape()[2] >= 2: break
            before = shape()[1]
            gets(32)
            timed.append(shape()[1] - before)
        # It can end within these 32: they are cheap and alike.
        run.check(label + ': every service of a suspect shape is timed in a gather', timed, lambda t: min(t) >= 30)
        settle()
        long_seen = 0
        for _ in range(100):
            gets(320, 30)
            long_seen += shape()[0] == LONG
        # The two that raise the suspicion have to be drawn, one service in 32 is. So the share varies: 30 to 91
        # looks of 100 (18 to 52 before). The rule itself is in tests/reorderlearn_unit.cc.
        run.check(label + ': one expensive member in 30 takes nearly all of the time: noticed while they come',
                  long_seen, lambda n: n >= 10)
        run.check(label + ': ordinary again when they have stopped', settle(), True)
        run.check(label + ': and back in gathers', gets(3200), lambda n: n > 8)


def stopped(run, server, label):
    with Resp(server.port) as c:
        keys = keys_of(c, 0, 'c', 64)
        pipeline(c, *[('SET', k, 'v' * 10) for k in keys])
        done, errors, sent = threading.Event(), [], [0]

        def load():
            try:
                with Resp(server.port) as l:
                    while not done.is_set():
                        pipeline(l, *[('SET', keys[i], 'w' * 10) if i % 4 == 3 else ('GET', keys[i]) for i in range(16)])
                        sent[0] += 16
            except Exception as error:
                errors.append(repr(error))

        threads = [threading.Thread(target=load) for _ in range(2)]
        for t in threads: t.start()
        time.sleep(.3)
        shapes = Shape(c), Shape(c, 'SET', 5)
        long_seen = looks = 0
        for i in range(200):
            os.kill(server.process.pid, signal.SIGSTOP)
            time.sleep(.003)
            os.kill(server.process.pid, signal.SIGCONT)
            time.sleep(.017)
            if i % 10 == 9:
                looks += 1
                long_seen += any(shape()[0] == LONG for shape in shapes)
        done.set()
        for t in threads: t.join()
        run.check(label + ': the load ran', (errors, sent[0] > 1000), ([], True))
        run.check(label + ': cheap shapes stay ordinary while the server is stopped again and again', long_seen,
                  lambda n: n <= looks // 10)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary, False)
    for leg in ((), ('--net-io', 'epoll'), ('--databases', '1'), ('--reorder', '1')):
        args.databases = 1 if '--databases' in leg else 16
        label = ' '.join(leg) or 'default'
        extra = ['--key-lb', '0', '--enable-debug-command', 'yes', '--zc-min', '0',
                 *(() if '--databases' in leg else leg)]
        for case in (mixed, stopped):
            try:
                with Server(run, f'{label}-{case.__name__}'.replace(' ', '-'), '1s', extra=extra) as server:
                    case(run, server, label)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
    failures = run.finish()
    print(f'cost_classes: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
