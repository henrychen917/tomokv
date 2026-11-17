#!/usr/bin/env python3
"""stall11 S5: an idle server reaps a burst of expired keys promptly (split and fused).

Writes 100,000 keys with one absolute deadline (SET k v PXAT D, D = 4 s after the first write),
proves INFO keyspace counts them all as volatile before D, then sends NOTHING until D + 1.5 s
and reads INFO stats once. Pass: expired_keys reached 100,000 and DBSIZE is 0.

Redis 7.4.10 reaps this burst within 1 s of D. Before the fix, split mode reached about 91%
after 2 s and 100% only after 4 to 8 s: the expire-index sample counted empty and tombstoned
slots against its 20-slot budget, so a reaped (sparse) index looked barren and each idle
executor parked 50 ms per barren pass (78 parks per executor during the tail). Fused mode is
the control (fewer shards per owner and more owners: it passed before as well).
"""
import argparse
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import time

from _lib import Conn, wait_ready

KEYS = 100000
GRACE = 1.5


def call(c, *args):
    c.send(*args)
    return c.read()


def info(c, section):
    out = {}
    for line in call(c, 'INFO', section).decode().split('\r\n'):
        if ':' in line:
            k, v = line.split(':', 1)
            out[k] = v
    return out


def leg(args, mode):
    data = args.output / ('data-' + mode)
    shutil.rmtree(data, ignore_errors=True)
    data.mkdir(parents=True)
    with socket.socket() as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind(('127.0.0.1', args.port))
    cmd = ['taskset', '-c', args.cores, str(args.binary), '--port', str(args.port), '--bind', '127.0.0.1',
           '--dir', str(data), '--save', '', '--appendonly', 'no', '--thread-mode', mode]
    if mode == '2s':
        cmd += ['--ratio', args.ratio]
    log = open(args.output / ('server-' + mode + '.log'), 'w')
    server = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, env=dict(os.environ, LC_ALL='C'))
    try:
        wait_ready('127.0.0.1', args.port, timeout=30, process=server)
        c = Conn('127.0.0.1', args.port, timeout=30)
        assert int(info(c, 'stats')['expired_keys']) == 0
        start = time.time()
        deadline_ms = int(start * 1000) + 4000
        for i in range(0, KEYS, 1000):
            for j in range(i, i + 1000):
                c.send('SET', 'reap:%07d' % j, 'v', 'PXAT', deadline_ms)
            for j in range(i, i + 1000):
                assert c.read() == b'OK'
        keyspace = info(c, 'keyspace').get('db0', '')
        assert time.time() * 1000 < deadline_ms - 300, 'population took too long to write'
        assert 'keys=%d,expires=%d' % (KEYS, KEYS) in keyspace, ('volatile population', keyspace)
        # Idle: no command at all until the deadline plus the grace period.
        while time.time() < deadline_ms / 1000.0 + GRACE:
            time.sleep(0.01)
        stats = info(c, 'stats')
        expired = int(stats['expired_keys'])
        dbsize = call(c, 'DBSIZE')
        parks = {k: v for k, v in stats.items() if k.startswith('idle_thread_')}
        print('%s: expired_keys=%d of %d, dbsize=%d, %.1f s after the deadline with no command'
              % (mode, expired, KEYS, dbsize, GRACE), flush=True)
        for k in sorted(parks):
            print('   %s %s' % (k, parks[k]))
        assert expired == KEYS and dbsize == 0, \
            '%s: idle server reaped %d of %d expired keys within %.1f s' % (mode, expired, KEYS, GRACE)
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
    p.add_argument('--modes', default='2s,1s')
    args = p.parse_args()
    os.environ['LC_ALL'] = 'C'
    args.output.mkdir(parents=True, exist_ok=True)
    failed = []
    for mode in args.modes.split(','):
        try:
            leg(args, mode)
            print('PASS stall11 S5 %s' % mode, flush=True)
        except BaseException as error:
            failed.append(mode)
            print('FAIL stall11 S5 %s: %r' % (mode, error), flush=True)
        time.sleep(0.5)
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
