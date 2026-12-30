#!/usr/bin/env python3
"""A boot needs memory for the data, not for the length of its files (PERSIST.4).

A log of 300 MB over 20 MB of data took 640 MB to load, a dump of 247 MB took 522 MB: the reader held the
whole file, and a second copy of it sorted by shard. Now it goes through a file twice: once to check it, and
once more for every worker to fetch its own shards' frames, one record at a time.

  log   120 MB of records over 3 MB of data, one value of 24 MB that spans hundreds of frames, groups and
        functions. A restart has all of it, and its peak stays far below the length of the log.
  dump  60 MB of data in a snapshot. Peak and rest of the restarted server differ by little.
  both  a rewrite makes the data the base, more writes follow in the increment, DEBUG LOADAOF and DEBUG
        RELOAD read the same files again while the server runs."""
import argparse
import hashlib
from pathlib import Path
import sys
import time
import traceback

import _lib
from persist13_lib import LEGS, Run, Server

LUA = "#!lua name=lib\nredis.register_function('answer', function() return %d end)"


def peak(server):
    values = {}
    for line in open('/proc/%d/status' % server.process.pid):
        name, _, rest = line.partition(':')
        if name in ('VmHWM', 'VmRSS'): values[name] = int(rest.split()[0]) * 1024
    return values['VmHWM'], values['VmRSS']


def pipeline(c, commands, size=500):
    for at in range(0, len(commands), size):
        part = commands[at:at + size]
        c.raw(b''.join(_lib.encode(*command) for command in part))
        for _ in part:
            reply = c.read()
            assert not isinstance(reply, _lib.RespError), reply


def digest(c):
    """Of every key of both databases, with its type and content."""
    out = hashlib.sha256()
    for db in (0, 1):
        reply = c.cmd('SELECT', db)
        if db and isinstance(reply, _lib.RespError): break
        keys = sorted(c.cmd('KEYS', '*'))
        for at in range(0, len(keys), 500):
            part = keys[at:at + 500]
            c.raw(b''.join(_lib.encode('DUMP', key) + _lib.encode('PEXPIRETIME', key) for key in part))
            for key in part:
                out.update(repr((db, key, hashlib.sha256(c.read() or b'').digest(), c.read())).encode())
    c.cmd('SELECT', 0)
    return out.hexdigest()


def load(c, rounds, databases):
    value = lambda i, r: ('%d:%d:' % (i, r)).ljust(1000, 'v')
    for r in range(rounds):
        pipeline(c, [('SET', 'k:%d' % i, value(i, r)) for i in range(3000)])
    pipeline(c, [('MSET', 'm:%d' % i, 'a', 'm:%d' % (i + 1), 'b', 'm:%d' % (i + 2), 'c') for i in range(300)])
    pipeline(c, [('RPUSH', 'list:%d' % (i % 7), 'e%d' % i) for i in range(700)])
    pipeline(c, [('PEXPIREAT', 'k:%d' % i, 4_000_000_000_000 + i) for i in range(50)])
    pipeline(c, [('DEL', 'k:%d' % i) for i in range(100, 130)])
    assert c.cmd('SET', 'big', b'0123456789abcdef' * (24 << 16)) == b'OK'
    assert c.cmd('FUNCTION', 'LOAD', 'REPLACE', LUA % rounds) == b'lib'
    if databases:
        c.cmd('SELECT', 1)
        pipeline(c, [('SET', 'other:%d' % i, 'x') for i in range(200)])
        assert c.cmd('SWAPDB', 0, 1) == b'OK' and c.cmd('SWAPDB', 0, 1) == b'OK'
        c.cmd('SELECT', 0)


def arm(run, leg, extra):
    databases = leg != 'db1'
    log_args = ['--appendonly', 'yes', '--appendfsync', 'no', '--auto-aof-rewrite-percentage', '0'] + extra
    with Server(run, leg + '-empty', log_args) as server:
        empty = peak(server)[0]
    with Server(run, leg + '-log', log_args, boot=60) as server:
        c = server.conn(120)
        load(c, 38, databases)
        want = digest(c)
        c.close()
        run.check(leg + '-log: clean stop', server.stop(), 0)
        directory = server.directory
    size = sum(f.stat().st_size for f in (directory / 'appendonlydir').iterdir())
    with Server(run, leg + '-log', log_args, boot=60) as server:
        top, rest = peak(server)
        c = server.conn(120)
        print('%s-log: %d MB of log; an empty server peaks at %d MB, this boot at %d MB and rests at %d MB' % (
            leg, size >> 20, empty >> 20, top >> 20, rest >> 20), flush=True)
        run.check(leg + '-log: the log is long', size >> 20, lambda mb: mb > 110)
        # 3 MB of small values, and the big one of 24 MB twice while it is made.
        run.check(leg + '-log: peak beyond an empty server, MB', (top - empty) >> 20, lambda mb: mb < 90)
        run.check(leg + '-log: all data', (digest(c), c.cmd('FCALL', 'answer', 0)), (want, 38))
        # The same files while the server runs.
        run.check(leg + '-log: DEBUG LOADAOF', (c.cmd('DEBUG', 'LOADAOF'), digest(c)), (b'OK', want))
        assert b'started' in c.cmd('BGREWRITEAOF')
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            p = _lib.info(c, 'persistence')
            if p['aof_rewrite_in_progress'] == '0' and p['aof_rewrites'] != '0': break
            time.sleep(.02)
        load(c, 2, databases)
        want = digest(c)
        run.check(leg + '-both: DEBUG LOADAOF of base and increment',
                  (c.cmd('DEBUG', 'LOADAOF'), digest(c)), (b'OK', want))
        c.close()
        run.check(leg + '-both: clean stop', server.stop(), 0)
    with Server(run, leg + '-log', log_args, boot=60) as server:
        c = server.conn(120)
        run.check(leg + '-both: base and increment', (digest(c), c.cmd('FCALL', 'answer', 0)), (want, 2))
        c.close()

    dump_args = ['--appendonly', 'no'] + extra
    with Server(run, leg + '-dump', dump_args) as server:
        c = server.conn(120)
        pipeline(c, [('SET', 'd:%d' % i, ('%d:' % i).ljust(1000, 'd')) for i in range(60000)])
        load(c, 1, databases)
        want = digest(c)
        assert c.cmd('SAVE') == b'OK'
        run.check(leg + '-dump: DEBUG RELOAD', (c.cmd('DEBUG', 'RELOAD'), digest(c)), (b'OK', want))
        if databases:
            # Live keys stay, and the records of the file go where the swapped databases are now.
            assert c.cmd('SWAPDB', 0, 1) == b'OK' and c.cmd('FLUSHALL') == b'OK'
            run.check(leg + '-dump: DEBUG RELOAD NOSAVE NOFLUSH after SWAPDB',
                      (c.cmd('DEBUG', 'RELOAD', 'NOSAVE', 'NOFLUSH', 'MERGE'), digest(c)), (b'OK', want))
        c.close()
        run.check(leg + '-dump: clean stop', server.stop(), 0)
    size = (server.directory / 'dump.tomo').stat().st_size
    with Server(run, leg + '-dump', dump_args, boot=60) as server:
        top, rest = peak(server)
        c = server.conn(120)
        print('%s-dump: %d MB of dump; the boot peaks at %d MB and rests at %d MB' % (
            leg, size >> 20, top >> 20, rest >> 20), flush=True)
        run.check(leg + '-dump: the dump is long', size >> 20, lambda mb: mb > 80)
        run.check(leg + '-dump: peak beyond an empty server and the file, MB', (top - empty - size) >> 20,
                  lambda mb: mb < 50)
        run.check(leg + '-dump: all data', (digest(c), c.cmd('FCALL', 'answer', 0)), (want, 1))
        c.close()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default=','.join(LEGS))
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    for leg in args.legs.split(','):
        try:
            arm(run, leg, LEGS[leg])
        except Exception:
            traceback.print_exc()
            run.check(leg + ': completed', False, True)
        for kind in ('empty', 'log', 'dump'):
            for f in (args.output / (leg + '-' + kind) / 'data').rglob('*.tomo'): f.unlink()
    return bool(run.finish('persist13_recovery'))


if __name__ == '__main__':
    sys.exit(main())
