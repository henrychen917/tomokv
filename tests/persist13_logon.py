#!/usr/bin/env python3
"""Live log switches. Require every CONFIG reply, every writer and the first base.

The audit's logon workload uses eight connections, each with one outstanding write.
A fresh server for each try makes the switch a real enable. An overlap counts only
if CONFIG actually had to wait for an open group.
"""
import argparse
import concurrent.futures
from pathlib import Path
import random
import resource
import signal
import subprocess
import sys
import threading
import time

import _lib
from persist13_lib import Run, Server

SCRIPT = "redis.call('SET',KEYS[1],'1'); redis.call('SET',KEYS[2],'2'); return 1"
BASE = ['--shards', '16', '--appendfsync', 'everysec']


def loaded(run, kind, extra, label):
    # A writer can be between two requests when CONFIG arrives. Reroll that
    # schedule, never a refusal, an unanswered command or a missing base.
    for turn in range(6):
        name = f'{label}-{kind}-{turn}'
        with Server(run, name, BASE + extra) as server:
            control = server.conn()
            stop = threading.Event()
            counts = [0] * 8

            def write(n):
                conn = server.conn(10)
                try:
                    while not stop.is_set():
                        i = counts[n] + 1
                        keys = [f'k{(n * 7 + i * 3 + j) % 50}' for j in range(4)]
                        if kind == 'SET':
                            reply = conn.cmd(kind, keys[0], i)
                        elif kind == 'MSET':
                            reply = conn.cmd(kind, *(x for key in keys for x in (key, i)))
                        else:
                            reply = conn.cmd(kind, SCRIPT, 2, *keys[:2])
                        assert reply == (1 if kind == 'EVAL' else b'OK'), (name, n, reply)
                        counts[n] = i
                finally:
                    conn.close()

            with concurrent.futures.ThreadPoolExecutor(len(counts)) as pool:
                writers = [pool.submit(write, n) for n in range(len(counts))]
                try:
                    assert _lib.wait_until(lambda: min(counts) > 0, 10), (name, counts)
                    assert control.must('CONFIG', 'SET', 'appendonly', 'yes') == b'OK'
                    # Require the initial rewrite to finish with the writers still running.
                    assert control.must('WAITAOF', 1, 0, 0) == [1, 0]
                    after = counts.copy()
                    assert _lib.wait_until(lambda: all(c >= a + 2 for c, a in zip(counts, after)), 10), (
                        name, after, counts)
                finally:
                    stop.set()
                for writer in writers:
                    writer.result()
            state = _lib.info(control, 'persistence')
            assert state['aof_enabled'] == '1' and int(state['aof_rewrites']) > 0, state
            control.close()
            assert server.stop() == 0
            if kind == 'SET' or int(state['aof_switch_waits']):
                run.check(name + ' every writer continued after live enable', min(counts) > 0)
                return
    raise AssertionError((label, kind, 'no open group met CONFIG in six fresh runs'))


def flushes(run, strict):
    # The switch waits for an open FLUSH, the FLUSH for the reads that began before it, and a refused EXEC keeps
    # its read point until it is tried again, which is after the switch. Nobody went on from there.
    name = f'flushes-{strict}'
    with Server(run, name, BASE + ['--strict-order', str(strict)]) as server:
        stop, counts, switched = threading.Event(), [0] * 8, 0

        def load(n):
            rng, conn = random.Random(n), server.conn(10)
            keys = [f'k{i}' for i in range(3)]
            try:
                while not stop.is_set():
                    commands = []
                    for _ in range(rng.randrange(1, 5)):
                        kind = rng.randrange(4)
                        if kind < 2:
                            commands.append((rng.choice(('FLUSHDB', 'FLUSHALL')),))
                        elif kind == 2:
                            commands += [('MULTI',), ('DBSIZE', 'NOW'), ('SET', rng.choice(keys), n), ('EXEC',)]
                        else:
                            commands += [('SET', rng.choice(keys), n), ('MGET', *keys)]
                    for command in commands:
                        conn.send(*command)
                    for command in commands:
                        reply = conn.read()
                        assert not isinstance(reply, Exception), (name, command, reply)
                    counts[n] += len(commands)
            finally:
                conn.close()

        with concurrent.futures.ThreadPoolExecutor(len(counts)) as pool:
            clients = [pool.submit(load, n) for n in range(len(counts))]
            control, rng = server.conn(10), random.Random(strict)
            try:
                until = time.monotonic() + 6
                while time.monotonic() < until and not any(c.done() for c in clients):
                    control.cmd('CONFIG', 'SET', 'appendfsync', rng.choice(('always', 'everysec')))
                    switched += control.cmd('CONFIG', 'SET', 'appendonly', 'yes') == b'OK'
                    time.sleep(rng.random() / 5000)
                    control.cmd('CONFIG', 'SET', 'appendonly', 'no')
            finally:
                stop.set()
            for client in clients:
                client.result()
        waited = int(_lib.info(control, 'persistence')['aof_switch_waits'])
        run.check(f'{name} every command is answered ({sum(counts)} beside {switched} switches, {waited} had to wait)',
                  switched > 100 and waited > 10 and min(counts) > 0)
        control.close()


def generations(run):
    # Only the first generation logs on a. The next COPY has a read dependency
    # there, and no later frame on a will ever rescue a stale dependency.
    options = ['--shards', '16', '--appendonly', 'yes', '--appendfsync', 'always']
    with Server(run, 'generations', options) as server:
        c = server.conn(10)
        a, b, dest = [next(iter(shards.values()))[0] for shards in server.owners().values()][:3]
        assert c.must('MSET', a, 'first', b, 'second') == b'OK'
        assert c.must('CONFIG', 'SET', 'appendonly', 'no') == b'OK'
        assert c.must('CONFIG', 'SET', 'appendonly', 'yes') == b'OK'
        assert c.must('WAITAOF', 1, 0, 0) == [1, 0]
        assert c.must('COPY', a, dest) == 1
        c.close()
        server.stop(signal.SIGKILL)
    with Server(run, 'recovered', options, directory=server.directory) as restarted:
        c = restarted.conn()
        run.check('the new log covers the copy after a kill', c.must('MGET', a, b, dest),
                  [b'first', b'second', b'first'])
        c.close()


def unnamed(run, strict):
    # Like v13_manifest_live, force the first base into backoff. Its WAITAOF
    # has no timeout and no successful publication to wake it.
    name = 'unnamed-' + str(strict)
    with Server(run, name, BASE + ['--strict-order', str(strict)]) as server:
        c, waiter = server.conn(), server.conn(10)
        assert c.must('SET', 'base', random.Random(13).randbytes(300000)) == b'OK'
        old = resource.prlimit(server.process.pid, resource.RLIMIT_FSIZE)
        resource.prlimit(server.process.pid, resource.RLIMIT_FSIZE, (200000, old[1]))
        assert c.must('CONFIG', 'SET', 'appendonly', 'yes') == b'OK'
        assert _lib.wait_until(lambda: int(_lib.info(c, 'persistence')['aof_rewrite_failures']) >= 3, 20)
        waiter.send('WAITAOF', 1, 0, 0)
        assert _lib.wait_until(lambda: int(_lib.info(c, 'clients')['blocked_clients']) == 1, 5)
        assert c.must('CONFIG', 'SET', 'appendonly', 'no') == b'OK'
        resource.prlimit(server.process.pid, resource.RLIMIT_FSIZE, old)
        assert c.must('CONFIG', 'SET', 'appendonly', 'yes') == b'OK'
        run.check(name + ' the closed log gives no credit', waiter.read(), [0, 0])
        run.check(name + ' the new log covers its own base', waiter.must('WAITAOF', 1, 0, 0), [1, 0])
        waiter.close()
        c.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True)
    run = Run(args)
    for kind in ('SET', 'MSET', 'EVAL'):
        loaded(run, kind, [], 'default')
    for kind in ('MSET', 'EVAL'):
        loaded(run, kind, ['--strict-order', '1', '--net-io', 'epoll', '--databases', '1'], 'strict')
    for strict in (0, 1):
        flushes(run, strict)
    generations(run)
    for strict in (0, 1):
        unnamed(run, strict)
    with Server(run, 'rapid', BASE) as server:
        subprocess.run([sys.executable, '-B', Path(__file__).with_name('history') / 'logswitch.py',
                        str(server.port), '8'], check=True, timeout=60)
    return bool(run.finish('logswitch'))


if __name__ == '__main__':
    sys.exit(main())
