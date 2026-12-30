#!/usr/bin/env python3
"""A command that has to start alone is prepared once, not on every pass while it waits.

DEL, UNLINK and MSETNX of keys on several shards, and every two-hop command (RENAME, COPY,
SUNIONSTORE ...), start only when nothing else of their connection is in flight. Behind a pipeline
of other commands they used to be built in full, given room in the window of open keys, and
thrown away again on every pass of the worker until the connection was quiet: 4 to 270 times for
one command. `atomic_groups` counts each time a command gets that room, so it tells how often a
command was prepared. The replies and the final values are checked beside the count."""
import argparse
from pathlib import Path
import sys
import traceback

from authfix import Run, Server


def frame(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args)


def pipeline(c, frames):
    c.sock.sendall(b''.join(frames))
    return [c.read() for _ in frames]


def groups(c):
    text = c.cmd('INFO').decode(errors='replace')
    return int(next(line.split(':', 1)[1] for line in text.split('\r\n') if line.startswith('atomic_groups:')))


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


def probe(run, label, server, exact):
    # The strict engine takes one frame at a time, so it never prepared twice: there the count
    # is only bounded, and the replies are what the row checks.
    once = (lambda n, wanted: n == wanted) if exact else (lambda n, wanted: n <= wanted)
    with server.client() as ctl, server.client() as c:
        c.sock.settimeout(20)
        keys = spread_keys(ctl, 'bar', 8)
        a, b = keys[0], keys[1]
        gets = [frame('GET', 'plain:%d' % i) for i in range(8)]

        def counted(name, frames, commands, replies):
            before = groups(ctl)
            got = pipeline(c, frames)
            delta = groups(ctl) - before
            run.check(f'{label}: {name}: replies', got[-len(replies):], replies)
            run.check(f'{label}: {name}: prepared once per command ({commands})', delta, lambda n: once(n, commands))

        ctl.cmd('DEL', *keys)
        counted('MSETNX behind one SET', [frame('SET', 'plain:x', 'v'), frame('MSETNX', *sum(([k, 'nx'] for k in keys[:4]), []))],
                1, [b'OK', 1])
        counted('DEL behind one SET', [frame('SET', 'plain:x', 'v'), frame('DEL', *keys[:4])], 1, [b'OK', 4])
        ctl.cmd('MSET', *sum(([k, 'v'] for k in keys), []))
        pairs = []
        for i in range(16):
            pairs += [frame('SET', 'plain:%d' % i, 'v'), frame('DEL', *keys[:4])]
        counted('16 pairs of SET and DEL', pairs, 16, [0, b'OK', 0])
        ctl.cmd('SET', a, 'moved')
        ctl.cmd('DEL', b)
        counted('RENAME behind 8 GETs', gets + [frame('RENAME', a, b)], 1, [b'OK'])
        run.check(f'{label}: RENAME moved the value', ctl.cmd('MGET', a, b), [None, b'moved'])
        ctl.cmd('DEL', a, b)
        ctl.cmd('SADD', a, 'x', 'y')
        ctl.cmd('SADD', b, 'y', 'z')
        counted('SUNIONSTORE behind 8 GETs', gets + [frame('SUNIONSTORE', keys[2], a, b)], 1, [3])
        counted('COPY behind 8 GETs', gets + [frame('COPY', a, keys[3], 'REPLACE')], 1, [1])
        counted('UNLINK behind 8 GETs', gets + [frame('UNLINK', a, b, keys[2], keys[3])], 1, [4])
        # Program order around the command that waited: what it removed is gone for the next one.
        ctl.cmd('MSET', *sum(([k, 'v'] for k in keys[:4]), []))
        counted('SET, DEL, GET of a removed key', [frame('SET', keys[0], 'again'), frame('DEL', *keys[:4]), frame('GET', keys[0])],
                1, [b'OK', 4, None])
        before = groups(ctl)
        answered = 0
        for _ in range(200):
            ctl.cmd('MSET', *sum(([k, 'v'] for k in keys[:4]), []))
            answered += pipeline(c, gets + [frame('DEL', *keys[:4])])[-1] == 4
        delta = groups(ctl) - before
        # each round: one MSET of the control connection and one DEL
        run.check(f'{label}: 200 rounds of 8 GETs and a DEL: every DEL removed its 4 keys', answered, 200)
        run.check(f'{label}: 200 rounds of 8 GETs and a DEL: 400 commands prepared 400 times', delta, lambda n: once(n, 400))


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
                probe(run, label, server, strict == '0')
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed every case', False, True)
    failures = run.finish()
    print(f'barrier_prepare: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
