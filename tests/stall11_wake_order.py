#!/usr/bin/env python3
"""stall11 S3 candidate (owner decision): blocked clients woken by one EXEC on ONE SHARD are
served in the order the keys were made ready, as in Redis (unit/type/list.tcl "BLMPOP with
multiple blocked clients").

Four clients block in turn on BLMPOP 0 2 A B (LEFT 1, RIGHT 10, LEFT 10, RIGHT 1); one MULTI
pushes a b c d e to A and 1 2 3 4 5 to B. Redis: [A e], [A a b c d], [B 5 4 3 2 1], and the
fourth gets [B 1] after LPUSH B 1 2 3. Trials use key pairs on the SAME shard (asserted) and
report pairs on another shard of the same owner and on another owner (recorded only: those
fragments wake in completion order on separate owners or shards, unchanged by the candidate).
Before the candidate every same-shard trial deviated (the deferred publication marked the shard
dirty and the sweep served queues in hash-table order: the newest key first).
"""
import argparse
import collections
import os
from pathlib import Path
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


def wait_blocked(c, n):
    deadline = time.time() + 5
    while time.time() < deadline:
        if blocked(c) == n:
            return True
        time.sleep(0.005)
    return False


def trial(port, r, a, b):
    call(r, 'DEL', a, b)
    rds = [Conn('127.0.0.1', port, timeout=5) for _ in range(4)]
    for i, (side, count) in enumerate((('LEFT', 1), ('RIGHT', 10), ('LEFT', 10), ('RIGHT', 1))):
        rds[i].send('BLMPOP', 0, 2, a, b, side, 'COUNT', count)
        assert wait_blocked(r, i + 1), 'client %d did not block' % (i + 1)
    assert call(r, 'MULTI') == b'OK'
    assert call(r, 'LPUSH', a, 'a', 'b', 'c', 'd', 'e') == b'QUEUED'
    assert call(r, 'LPUSH', b, '1', '2', '3', '4', '5') == b'QUEUED'
    assert call(r, 'EXEC') == [5, 5]
    got = [rd.read() for rd in rds[:3]]
    call(r, 'LPUSH', b, '1', '2', '3')
    got.append(rds[3].read())
    for rd in rds:
        rd.close()
    call(r, 'DEL', a, b)
    assert wait_blocked(r, 0)
    want = [[a.encode(), [b'e']], [a.encode(), [b'a', b'b', b'c', b'd']],
            [b.encode(), [b'5', b'4', b'3', b'2', b'1']], [b.encode(), [b'1']]]
    return got == want


def leg(args, mode):
    data = args.output / ('data-' + mode)
    shutil.rmtree(data, ignore_errors=True)
    data.mkdir(parents=True)
    with socket.socket() as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind(('127.0.0.1', args.port))
    cmd = ['taskset', '-c', args.cores, str(args.binary), '--port', str(args.port), '--bind', '127.0.0.1',
           '--dir', str(data), '--save', '', '--appendonly', 'no', '--enable-debug-command', 'yes',
           '--shards', '16', '--key-lb', '0', '--client-lb', '0', '--thread-mode', mode]
    if mode == '2s':
        cmd += ['--ratio', args.ratio]
    log = open(args.output / ('server-' + mode + '.log'), 'w')
    server = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, env=dict(os.environ, LC_ALL='C'))
    try:
        wait_ready('127.0.0.1', args.port, timeout=30, process=server)
        r = Conn('127.0.0.1', args.port, timeout=10)
        pool = ['order:%d' % i for i in range(2048)]
        geo = call(r, 'DEBUG', 'SHARDS', *pool)
        pairs = {'same-shard': [], 'same-owner': [], 'cross-owner': []}
        used = set()
        for i in range(len(pool)):
            if i in used:
                continue
            for j in range(i + 1, len(pool)):
                if j in used:
                    continue
                kind = ('same-shard' if geo[i][0] == geo[j][0] else
                        'same-owner' if geo[i][1] == geo[j][1] else 'cross-owner')
                if len(pairs[kind]) < args.trials:
                    pairs[kind].append((pool[i], pool[j]))
                    used.update((i, j))
                    break
            if all(len(v) >= args.trials for v in pairs.values()):
                break
        assert len(pairs['same-shard']) == args.trials, 'not enough same-shard pairs'
        results = collections.Counter()
        for kind, plist in pairs.items():
            for a, b in plist:
                results[(kind, trial(args.port, r, a, b))] += 1
        line = ', '.join('%s %d/%d in Redis order' % (k, results[(k, True)], results[(k, True)] + results[(k, False)])
                         for k in pairs)
        print('%s: %s' % (mode, line), flush=True)
        assert results[('same-shard', False)] == 0, '%s: same-shard wake order differs from Redis' % mode
    finally:
        if server.poll() is None:
            server.kill()
        server.wait(30)
        log.close()


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--ratio', default='6:2')
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--trials', type=int, default=6)
    args = p.parse_args()
    os.environ['LC_ALL'] = 'C'
    args.output.mkdir(parents=True, exist_ok=True)
    failed = []
    for mode in ('2s', '1s'):
        try:
            leg(args, mode)
            print('PASS stall11 S3 %s' % mode, flush=True)
        except BaseException as error:
            failed.append(mode)
            print('FAIL stall11 S3 %s: %r' % (mode, error), flush=True)
        time.sleep(0.5)
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
