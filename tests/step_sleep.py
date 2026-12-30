#!/usr/bin/env python3
"""A worker that only waits for another worker sleeps (src/core/step_wait.h, ATOMICS.6).

One worker runs a long script. A multi-key command then waits for it at every other worker that
takes part: for its arrival, its claim or its decision. Those workers used to look at the waiting
task in every pass, at 100% CPU for as long as the script ran. The first part takes every kind of
wait. It measures the CPU time of all threads while the script runs, and how long the waiting command
takes once the script is through. A step that nobody announces would be noticed at the next return of
the park net only, 25 ms later on average. The second part is many short waits at once. INFO must not
count a timer there that found work nobody had announced (docs/design/sleep-and-wakeup.md)."""
import argparse
import os
from pathlib import Path
import random
import sys
import threading
import time
import traceback

from authfix import Run, Server
from versions_kept import frame, stat, wait

SPIN = 'local i=0 while i<tonumber(ARGV[1]) do i=i+1 end return i'


def thread_cpu(pid):
    """Seconds of CPU per thread."""
    out, tick = {}, os.sysconf('SC_CLK_TCK')
    for tid in os.listdir(f'/proc/{pid}/task'):
        try:
            fields = Path(f'/proc/{pid}/task/{tid}/stat').read_text().rsplit(')', 1)[1].split()
        except OSError:
            continue
        out[tid] = (int(fields[11]) + int(fields[12])) / tick
    return out


def owned_keys(c, owner, want):
    found, shards = [], set()
    for start in range(0, 20000, 100):
        batch = [f'k{i}' for i in range(start, start + 100)]
        for key, (shard, who) in zip(batch, c.cmd('DEBUG', 'SHARDS', *batch)):
            if who == owner and len(found) < want:
                found.append(key)
                shards.add(shard)
        if len(found) == want:
            return found
    raise AssertionError(f'no {want} keys of worker {owner}')


def connect_off(server, busy, others):
    """A connection that none of these workers serves."""
    keep = []
    try:
        for _ in range(256):
            c = server.client().__enter__()
            c.sock.settimeout(30)
            if c.cmd('DEBUG', 'IO-THREAD') not in (busy, *others):
                return c
            keep.append(c)
        raise AssertionError('no such connection')
    finally:
        for c in keep:
            c.__exit__(None, None, None)


def commands(x, x2, y, y2):
    """name -> what one connection sends, and a second one 50 ms later. x is on the busy worker."""
    both = [('MULTI',), ('SET', x, 1), ('SET', y, 1), ('EXEC',)]
    script = "redis.call('SET',KEYS[1],1); return redis.call('SET',KEYS[2],1)"
    return {
        'nothing': ([], []),
        'MSET': ([('MSET', x, 1, y, 1)], []),
        'MSET, GET': ([('MSET', x, 1, y, 1), ('GET', y)], []),
        'MSET, SET': ([('MSET', x, 1, y, 1), ('SET', y, 2)], []),
        'MSET, DBSIZE NOW': ([('MSET', x, 1, y, 1), ('DBSIZE', 'NOW')], []),
        'EXEC': (both, []),
        'EXEC reads': ([('MULTI',), ('GET', x), ('GET', y), ('EXEC',)], []),
        'EXEC{MSET}': ([('MULTI',), ('MSET', x, 1, y, 1), ('EXEC',)], []),
        'MSETNX': ([('MSETNX', x, 1, y, 1)], []),
        'DEL': ([('DEL', x, y)], []),
        'RENAME to busy': ([('SET', y, 1), ('RENAME', y, x)], []),
        'RENAME from busy': ([('SET', x2, 1), ('RENAME', x2, y)], []),
        'LMOVE from busy': ([('RPUSH', x2, 1), ('LMOVE', x2, y, 'LEFT', 'RIGHT')], []),
        'SINTERSTORE': ([('SINTERSTORE', y, x2, x2)], []),
        'EVAL': ([('EVAL', script, 2, x, y)], []),
        'FLUSHALL': ([('FLUSHALL',)], []),
        # Commands that start alone, behind a command of the same connection on the busy worker.
        'SET, MSETNX': ([('SET', x, 1), ('MSETNX', y, 1, y2, 1)], []),
        'GET, SCRIPT LOAD': ([('GET', x), ('SCRIPT', 'LOAD', 'return 1')], []),
        'GET, DEL': ([('GET', x), ('DEL', y, y2)], []),
        'SET on a claimed key': ([('MSETNX', x, 1, y, 1)], [('SET', y, 2)]),
        'MSET on a claimed key': ([('MSETNX', x, 1, y, 1)], [('MSET', y, 2, y2, 2)]),
        'SET on a key of an EXEC': (both, [('SET', y, 2)]),
        'EXEC behind an EXEC': (both, [('MULTI',), ('SET', y, 1), ('GET', y), ('EXEC',)]),
        'SET on a key of a script': ([('EVAL', script, 2, x, y)], [('SET', y, 2)]),
    }


def idle_while_waiting(run, label, server):
    with server.client() as ctl:
        ctl.sock.settimeout(30)
        sample = ctl.cmd('DEBUG', 'SHARDS', *[f'k{i}' for i in range(400)])
        workers = sorted({who for _shard, who in sample})
        busy, waiting = workers[:2]
        (x, x2, hot), (y, y2) = owned_keys(ctl, busy, 3), owned_keys(ctl, waiting, 2)
        started = time.monotonic()
        ctl.cmd('EVAL', SPIN, 1, hot, 10_000_000)
        loops = int(.7 / max(time.monotonic() - started, 1e-4) * 10_000_000)
        for name, (first, second) in commands(x, x2, y, y2).items():
            ctl.cmd('DEL', x, x2, y, y2)
            clients = [connect_off(server, busy, [waiting] if len(workers) > 2 else []) for _ in range(3)]
            a, b, script = clients
            try:
                script.sock.sendall(frame('EVAL', SPIN, 1, hot, loops))
                time.sleep(.1)
                a.sock.sendall(b''.join(frame(*c) for c in first))
                time.sleep(.05)
                b.sock.sendall(b''.join(frame(*c) for c in second))
                time.sleep(.05)
                before, since = thread_cpu(server.process.pid), time.monotonic()
                time.sleep(.25)
                after, took = thread_cpu(server.process.pid), time.monotonic() - since
                share = sorted(((after[t] - before[t]) / took for t in after if t in before), reverse=True)
                run.check(f'{label} {name}: only the worker with the script is busy', [round(s, 2) for s in share[:4]],
                          lambda v: v[0] > .5 and v[1] < .3)
                script.read()
                for c, sent in ((a, first), (b, second)):
                    for _ in sent:
                        c.read()
                lag = []
                for _ in range(5):
                    ctl.cmd('DEL', x, x2, y, y2)
                    script.sock.sendall(frame('EVAL', SPIN, 1, hot, loops // 10))
                    time.sleep(.02)
                    a.sock.sendall(b''.join(frame(*c) for c in first))
                    time.sleep(.01)
                    b.sock.sendall(b''.join(frame(*c) for c in second))
                    script.read()
                    free = time.monotonic()
                    for c, sent in ((a, first), (b, second)):
                        for _ in sent:
                            c.read()
                    lag.append(round((time.monotonic() - free) * 1000, 1))
                run.check(f'{label} {name}: goes on at once when the script is through (ms, median of five)',
                          sorted(lag)[2], lambda v: v < 10)
            finally:
                for c in clients:
                    c.__exit__(None, None, None)


def nobody_oversleeps(run, label, server, seconds):
    """Few connections, few keys: workers go to sleep between the steps of nearly every command."""
    stop = time.monotonic() + seconds
    slow, failed, done = [], [], [0]

    def client(seed):
        r = random.Random(seed)
        try:
            with server.client() as c:
                c.sock.settimeout(20)
                while time.monotonic() < stop:
                    k = [f'n{i}' for i in r.sample(range(12), 4)]
                    batch = r.choice((
                        [('MSET', k[0], 1, k[1], 2), ('GET', k[1]), ('SET', k[0], 3)],
                        [('MULTI',), ('SET', k[0], 1), ('INCR', k[1]), ('EXEC',)],
                        [('MULTI',), ('GET', k[0]), ('GET', k[1]), ('EXEC',)],
                        [('MSETNX', k[0], 1, k[1], 1)], [('DEL', *k)], [('RENAME', k[0], k[1])],
                        [('COPY', k[0], k[1], 'REPLACE')], [('SET', k[0], 5)], [('MSET', *sum(([x, 7] for x in k), []))],
                        [('RPUSH', 'l' + k[0], 1), ('LMOVE', 'l' + k[0], 'l' + k[1], 'LEFT', 'RIGHT')],
                        [('SADD', 's' + k[0], 1), ('SINTERSTORE', 's' + k[1], 's' + k[0], 's' + k[2])],
                        [('EVAL', "redis.call('SET',KEYS[1],1); return redis.call('GET',KEYS[2])", 2, k[0], k[1])],
                        [('WATCH', k[0]), ('MULTI',), ('SET', k[1], 1), ('EXEC',)],
                    ))
                    begin = time.monotonic()
                    c.sock.sendall(b''.join(frame(*x) for x in batch))
                    for _ in batch:
                        c.read()
                    slow.append(time.monotonic() - begin)
                    done[0] += len(batch)
        except Exception as error:
            failed.append(f'{seed}: {error!r}')

    with server.client() as ctl:
        before = stat(ctl, 'park_wakes_missing', 'park_work_unannounced')
        for clients in (1, 3, 6):
            stop = time.monotonic() + seconds / 3
            threads = [threading.Thread(target=client, args=(clients * 100 + i,)) for i in range(clients)]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
        run.check(f'{label} short waits: every command is answered', failed, [])
        run.check(f'{label} short waits: enough of them', done[0], lambda n: n > 300)
        after = stat(ctl, 'park_wakes_missing', 'park_work_unannounced')
        run.check(f'{label} short waits: no timer found work that nobody had announced (longest wait {max(slow or [0]) * 1000:.0f} ms)',
                  [b - a for a, b in zip(before, after)], [0, 0])
        run.check(f'{label} short waits: nothing is left waiting', wait(lambda: stat(ctl, 'atomic_inflight')[0] == 0, 5), True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--seconds', type=float, default=6)
    p.add_argument('--legs', default='uring-0-16-0,epoll-0-1-0,uring-1-16-0,uring-0-16-1,uring-0-16-0-1',
                   help='engine-strict-databases-readlocal[-reorder], comma separated')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary)
    for leg in args.legs.split(','):
        engine, strict, databases, read_local, *reorder = leg.split('-')
        args.databases = int(databases)
        label = f'{engine}-strict{strict}-db{databases}-rl{read_local}' + '-reorder' * len(reorder)
        extra = ['--net-io', engine, '--strict-order', strict, '--read-local', read_local,
                 '--enable-debug-command', 'yes'] + ['--reorder', '1'] * len(reorder)
        try:
            with Server(run, label, '1s', extra=extra) as server:
                idle_while_waiting(run, label, server)
                nobody_oversleeps(run, label, server, args.seconds)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed', False, True)
    failures = run.finish()
    print(f'step_sleep: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
