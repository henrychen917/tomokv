#!/usr/bin/env python3
"""What an owner's cleanup frees or undoes shows in INFO and DBSIZE without another command.

A multi-key write over several shards leaves the replaced values (and, when it is refused, its
own candidates) to the owner's cleanup. On an idle shard that cleanup is the maintenance turn. It
used to change the store and publish nothing: `used_memory` kept the deleted bytes and plain
DBSIZE the keys of a refused MSETNX until some command happened to run on each shard.
Every case sends its command and then only INFO and plain DBSIZE, which read published numbers."""
import argparse
from pathlib import Path
import sys
import time
import traceback

from authfix import Run, Server


def stat(c, *names):
    text = c.cmd('INFO').decode(errors='replace')
    rows = dict(line.split(':', 1) for line in text.split('\r\n') if ':' in line and not line.startswith('#'))
    return [int(rows.get(n, 0)) for n in names]


def spread_keys(c, prefix, want):
    """`want` keys on pairwise different shards."""
    found, seen = [], set()
    for start in range(0, 4000, 100):
        batch = ['%s:%d' % (prefix, i) for i in range(start, start + 100)]
        for key, (shard, _owner) in zip(batch, c.cmd('DEBUG', 'SHARDS', *batch)):
            if shard not in seen:
                seen.add(shard)
                found.append(key)
                if len(found) == want:
                    return found
    raise AssertionError('no %d shards for %s' % (want, prefix))


def settles(read, wanted, seconds=3.0):
    """The first value of read() that satisfies wanted() within `seconds`, else the last one."""
    deadline = time.monotonic() + seconds
    while True:
        value = read()
        if wanted(value) or time.monotonic() >= deadline:
            return value
        time.sleep(.02)


def probe(run, label, server):
    big = 'x' * (5 << 20)   # larger than what a shard keeps for reuse, so freed means given back
    with server.client() as c:
        c.sock.settimeout(20)
        keys = spread_keys(c, 'pub', 8)
        empty, = stat(c, 'used_memory')

        run.check(label + ': MSET of 8 x 5 MiB', c.cmd('MSET', *sum(([k, big] for k in keys), [])), b'OK')
        loaded = settles(lambda: stat(c, 'used_memory')[0], lambda v: v >= empty + (39 << 20))
        run.check(label + ': the values are counted', loaded >= empty + (39 << 20), True)
        run.check(label + ': DEL over 8 shards', c.cmd('DEL', *keys), 8)
        after = settles(lambda: stat(c, 'used_memory')[0], lambda v: v < empty + (1 << 20))
        run.check(label + ': used_memory gives the deleted bytes back by itself (MiB left)',
                  (after - empty) >> 20, 0)
        run.check(label + ': plain DBSIZE after the DEL', settles(lambda: c.cmd('DBSIZE'), lambda v: v == 0), 0)

        c.cmd('MSET', *sum(([k, big] for k in keys), []))
        run.check(label + ': MSET over the same keys with small values', c.cmd('MSET', *sum(([k, 'v'] for k in keys), [])), b'OK')
        after = settles(lambda: stat(c, 'used_memory')[0], lambda v: v < empty + (1 << 20))
        run.check(label + ': used_memory gives the replaced bytes back by itself (MiB left)',
                  (after - empty) >> 20, 0)
        c.cmd('DEL', *keys)

        for round_ in range(5):
            keys = spread_keys(c, 'nx%d' % round_, 8)
            run.check(label + ': one key exists', c.cmd('SET', keys[3], 'there'), b'OK')
            before = settles(lambda: c.cmd('DBSIZE'), lambda v: v == 1)
            run.check(label + ': MSETNX over 8 shards is refused', c.cmd('MSETNX', *sum(([k, 'nx'] for k in keys), [])), 0)
            count = settles(lambda: c.cmd('DBSIZE'), lambda v: v == 1)
            run.check(label + ': plain DBSIZE drops the candidates of the refused MSETNX by itself',
                      (before, count), (1, 1))
            run.check(label + ': and the exact count agrees', c.cmd('DBSIZE', 'NOW'), 1)
            c.cmd('DEL', keys[3])
            settles(lambda: c.cmd('DBSIZE'), lambda v: v == 0)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default='uring-0-16-0,epoll-0-16-0,uring-1-16-0,uring-0-1-0,uring-0-16-1',
                   help='engine-strict-databases-readlocal, comma separated')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary)
    for leg in args.legs.split(','):
        engine, strict, databases, read_local = leg.split('-')
        args.databases = int(databases)
        label = f'{engine}-strict{strict}-db{databases}-rl{read_local}'
        extra = ['--net-io', engine, '--strict-order', strict, '--read-local', read_local,
                 '--enable-debug-command', 'yes']
        try:
            with Server(run, label, '1s', extra=extra) as server:
                probe(run, label, server)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed every case', False, True)
    failures = run.finish()
    print(f'cleanup_published: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
