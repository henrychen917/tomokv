#!/usr/bin/env python3
"""WAITAOF knows what each connection has written, without a lock that all workers share (PERSIST.12).

Every log frame notes, for each connection with a record in it, how far the log must reach. Only WAITAOF
reads that. All workers did it in one table behind one mutex, twice per frame, under every policy. Now each
worker has its table, entries go when the log is durable that far, and WAITAOF looks into all tables.

Every sync takes 0.4 s here (persist13_slowsync.c, epoll engine), so that an answer tells what it waited for.
  own      after writes on every worker WAITAOF returns when a sync that began after them has ended.
  others   a connection whose writes are safe, or that has none, waits for nobody else's.
  policy   what was written under appendfsync no is answered for after a change to everysec.
  many     20,000 connections that write once leave nothing behind that grows."""
import argparse
from pathlib import Path
import subprocess
import sys
import threading
import time
import traceback

import _lib
from persist13_lib import Run, Server

SYNC = .4


def timed(c, *command):
    at = time.monotonic()
    reply = c.cmd(*command)
    return reply, time.monotonic() - at


def arm(run, strict):
    label = 'strict' if strict else 'default'
    shim = run.path / 'slowsync.so'
    if not shim.exists():
        subprocess.run(['cc', '-O1', '-shared', '-fPIC', '-o', shim, Path(__file__).with_name('persist13_slowsync.c')], check=True)
    env = {'LD_PRELOAD': str(shim), 'PERSIST13_SYNC_MS': str(int(SYNC * 1000))}
    args = ['--net-io', 'epoll', '--appendonly', 'yes', '--appendfsync', 'everysec', '--key-lb', '0', '--client-lb', '0',
            '--auto-aof-rewrite-percentage', '0', '--strict-order', '1' if strict else '0']
    with Server(run, label, args, env=env, boot=60) as server:
        table = server.owners()
        one_each = [k for shards in table.values() for keys in shards.values() for k in keys[:1]]
        writer, idle, quiet = server.conn(60), server.conn(60), server.conn(60)
        early, replies = [], []
        for turn in range(5):
            for key in one_each: assert writer.cmd('SET', key, turn) == b'OK'
            reply, took = timed(writer, 'WAITAOF', 1, 0, 0)
            replies.append(reply)
            if took < SYNC * .95: early.append(round(took, 3))
            time.sleep(.13 * turn)
        run.check(label + ': WAITAOF waits for a whole sync after the last write', (early, replies), ([], [[1, 0]] * 5))

        assert idle.cmd('SET', 'safe', 1) == b'OK' and idle.cmd('WAITAOF', 1, 0, 0) == [1, 0]
        stop, noise = threading.Event(), []

        def write():
            c, i = server.conn(60), 0
            while not stop.is_set():
                c.cmd('SET', one_each[i % len(one_each)], i)
                i += 1
            c.close()
        for _ in range(4):
            t = threading.Thread(target=write, daemon=True)
            t.start()
            noise.append(t)
        time.sleep(.3)
        slowest = {}
        for name, c in (('safe writes', idle), ('no writes', quiet)):
            taken = [timed(c, 'WAITAOF', 1, 0, 0) for _ in range(300)]
            assert all(r == [1, 0] for r, _ in taken)
            slowest[name] = round(max(t for _, t in taken), 3)
        run.check(label + ': a connection waits for no other one', slowest, lambda s: max(s.values()) < SYNC / 2)
        stop.set()
        for t in noise: t.join()

        assert writer.cmd('CONFIG', 'SET', 'appendfsync', 'no') == b'OK'
        time.sleep(SYNC * 3)
        for key in one_each: assert writer.cmd('SET', key, 'under no') == b'OK'
        run.check(label + ': WAITAOF under appendfsync no is refused', isinstance(writer.cmd('WAITAOF', 1, 0, 0), _lib.RespError), True)
        for i in range(20000 if not strict else 4000):
            c = server.conn(60)
            c.cmd('SET', 'many:%d' % (i % 50), i)
            c.close()
            if i == 2000: first = server.rss()
        grown = server.rss() - first
        assert writer.cmd('CONFIG', 'SET', 'appendfsync', 'everysec') == b'OK'
        reply, took = timed(writer, 'WAITAOF', 1, 0, 0)
        run.check(label + ': after a change to everysec it answers for what was written before',
                  (reply, took >= SYNC * .95), ([1, 0], True))
        run.check(label + ': connections that are gone leave no memory, MB', round(grown / 1048576, 1), lambda mb: mb < 6)
        for c in (writer, idle, quiet): c.close()
        run.check(label + ': clean stop', server.stop(), 0)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    for strict in (False, True):
        try:
            arm(run, strict)
        except Exception:
            traceback.print_exc()
            run.check('completed', False, True)
    return bool(run.finish('persist13_receipts'))


if __name__ == '__main__':
    sys.exit(main())
