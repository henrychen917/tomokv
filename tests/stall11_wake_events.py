#!/usr/bin/env python3
"""stall11 S6: the woken BLPOP's keyspace events are published for every wake shape.

An observer PSUBSCRIBEs __keyevent@*__:* (notify-keyspace-events KEA). Client B blocks in
BLPOP L 0; client C wakes it with: plain LPUSH, single-key EVAL, MULTI LPUSH EXEC, and the
tests/wave14_order.py shapes (MULTI LPUSH L; SET K; EXEC and EVAL LPUSH L; SET K) with K on the
same shard, another shard of the same owner, or another owner. Every frame is collected for 1 s.
Pass: B receives the item and the observer gets every event Redis 7.4.10 publishes for that
shape (lpush L, set K, then the woken pop's lpop L and del L), each exactly once. The order is
recorded, not asserted (Redis: lpush, set, lpop, del; an order difference is the owner's call).
Before the fix the woken pop's lpop/del were dropped after any MULTI/EXEC and after a script
whose keys span owners, in v1.0 and 1.1, split and fused.
"""
import argparse
import os
from pathlib import Path
import select
import shutil
import socket
import subprocess
import sys
import time

from _lib import Conn, wait_ready


def call(c, *args):
    c.send(*args)
    return c.read()


def blocked(c):
    for line in call(c, 'INFO', 'clients').decode().split('\r\n'):
        if line.startswith('blocked_clients:'):
            return int(line.split(':')[1])
    return -1


def collect(c, seconds):
    out = []
    end = time.time() + seconds
    while True:
        left = end - time.time()
        if left <= 0:
            return out
        if select.select([c.sock], [], [], left)[0]:
            m = c.read()
            if isinstance(m, list) and m[0] == b'pmessage':
                out.append((m[2].decode().split(':', 1)[1], m[3].decode()))


SHAPES = [('plain LPUSH', None, 'plain'), ('EVAL LPUSH', None, 'eval1'), ('MULTI LPUSH EXEC', None, 'multi1'),
          ('EXEC LPUSH+SET same shard', 'shard', 'exec2'), ('EXEC LPUSH+SET same owner', 'owner', 'exec2'),
          ('EXEC LPUSH+SET other owner', 'cross', 'exec2'), ('EVAL LPUSH+SET same shard', 'shard', 'eval2'),
          ('EVAL LPUSH+SET same owner', 'owner', 'eval2'), ('EVAL LPUSH+SET other owner', 'cross', 'eval2')]
SCRIPT2 = "redis.call('LPUSH',KEYS[1],'item');redis.call('SET',KEYS[2],'v');return 1"


def leg(args, mode):
    data = args.output / ('data-' + mode)
    shutil.rmtree(data, ignore_errors=True)
    data.mkdir(parents=True)
    with socket.socket() as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind(('127.0.0.1', args.port))
    cmd = ['taskset', '-c', args.cores, str(args.binary), '--port', str(args.port), '--bind', '127.0.0.1',
           '--dir', str(data), '--save', '', '--appendonly', 'no', '--enable-debug-command', 'yes',
           '--notify-keyspace-events', 'KEA', '--shards', '16', '--key-lb', '0', '--client-lb', '0',
           '--thread-mode', mode]
    if mode == '2s':
        cmd += ['--ratio', args.ratio]
    log = open(args.output / ('server-' + mode + '.log'), 'w')
    server = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, env=dict(os.environ, LC_ALL='C'))
    failures = []
    try:
        wait_ready('127.0.0.1', args.port, timeout=30, process=server)
        c = Conn('127.0.0.1', args.port, timeout=10)
        pool = ['wake:%d' % i for i in range(1024)]
        geo = call(c, 'DEBUG', 'SHARDS', *pool)
        used = set()
        for n, (label, shape, kind) in enumerate(SHAPES):
            li = next(i for i in range(len(pool)) if i not in used)
            used.add(li)
            L = pool[li]
            K = None
            if shape:
                g0 = geo[li]
                test = {'shard': lambda g: g[0] == g0[0], 'owner': lambda g: g[0] != g0[0] and g[1] == g0[1],
                        'cross': lambda g: g[1] != g0[1]}[shape]
                ki = next((i for i, g in enumerate(geo) if i not in used and test(g)), None)
                assert ki is not None, 'no key for shape ' + shape
                used.add(ki)
                K = pool[ki]
            obs = Conn('127.0.0.1', args.port, timeout=10, buffering=0)
            obs.send('PSUBSCRIBE', '__keyevent@*__:*')
            assert obs.read()[0] == b'psubscribe'
            b = Conn('127.0.0.1', args.port, timeout=10)
            b.send('BLPOP', L, 0)
            deadline = time.time() + 5
            while blocked(c) != 1 and time.time() < deadline:
                time.sleep(0.005)
            assert blocked(c) == 1, 'BLPOP did not block'
            if kind == 'plain':
                assert call(c, 'LPUSH', L, 'item') == 1
            elif kind == 'eval1':
                assert call(c, 'EVAL', "return redis.call('LPUSH',KEYS[1],'item')", 1, L) == 1
            elif kind == 'multi1':
                assert call(c, 'MULTI') == b'OK' and call(c, 'LPUSH', L, 'item') == b'QUEUED'
                assert call(c, 'EXEC') == [1]
            elif kind == 'exec2':
                assert call(c, 'MULTI') == b'OK'
                assert call(c, 'LPUSH', L, 'item') == b'QUEUED' and call(c, 'SET', K, 'v') == b'QUEUED'
                assert call(c, 'EXEC') == [1, b'OK']
            else:
                assert call(c, 'EVAL', SCRIPT2, 2, L, K) == 1
            woken = b.read()
            events = collect(obs, 1.0)
            names = {L: 'L', K: 'K'}
            got = [(e, names.get(k, k)) for e, k in events]
            want = [('lpush', 'L')] + ([('set', 'K')] if K else []) + [('lpop', 'L'), ('del', 'L')]
            ok = woken == [L.encode(), b'item'] and sorted(got) == sorted(want)
            print('%s %s %-27s events=%s%s' % ('ok  ' if ok else 'FAIL', mode, label,
                                             ' '.join('%s(%s)' % x for x in got),
                                             '' if ok else '  want %s' % ' '.join('%s(%s)' % x for x in want)),
                  flush=True)
            if not ok:
                failures.append(label)
            obs.close()
            b.close()
            call(c, 'DEL', L, *( [K] if K else []))
    finally:
        if server.poll() is None:
            server.kill()
        server.wait(30)
        log.close()
    assert not failures, failures


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--ratio', default='6:2')
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    os.environ['LC_ALL'] = 'C'
    args.output.mkdir(parents=True, exist_ok=True)
    failed = []
    for mode in ('2s', '1s'):
        try:
            leg(args, mode)
            print('PASS stall11 S6 %s' % mode, flush=True)
        except BaseException as error:
            failed.append(mode)
            print('FAIL stall11 S6 %s: %r' % (mode, error), flush=True)
        time.sleep(0.5)
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
