#!/usr/bin/env python3
"""SCAN's COUNT is a number of keys, as in Redis: what one full iteration costs in calls.

COUNT bounded the table homes of a call, not its keys. The tables of the shards start with room
for a thousand keys each and keep their capacity through a flush, so a client asked thousands of
times for a handful of keys (26,368 calls for 3 keys on 256 fresh shards, 209,728 for an empty
database after a million keys were flushed; Redis: 1), and got 3.8 keys per call of COUNT 10 from
a full table where Redis gives 10.4.

A call now ends when it has examined COUNT keys of its database or its shard is done. One call
serves one shard, so an iteration takes at least one call per shard, and beyond that one call per
COUNT keys. This test counts calls; it measures no time.
  default engine: a call works in slices until one of the two happens, whatever the capacity.
  strict engine and EXEC: a call is one uninterrupted step and, like Redis, walks at most ten
  homes for every key asked for; an empty shard is passed at once in every engine. With several
  databases the walk goes by the index of the database (docs/design/tables-and-collections.md) where the table is
  sparse, so every home has a key and the bound of ten is never met: the default engine's counts.
HSCAN, SSCAN and ZSCAN have the same COUNT: ZSCAN counted homes as well, 26 members per call of COUNT 100.
Every iteration is also checked for what it returns: the same names as Redis for the same MATCH
and TYPE, every key that is there throughout while other keys come and go and tables grow, shrink
and change owners, and nothing that is not there."""
import argparse
import itertools
from pathlib import Path
import random
import sys
import threading
import traceback

from authfix import Resp, Run, Server

KEYS = 8000


def plain(c, *args):
    return c.cmd(*args)


def in_exec(c, *args):
    assert c.cmd('MULTI') == b'OK'
    assert c.cmd(*args) == b'QUEUED'
    return c.cmd('EXEC')[0]


def walk(c, *extra, call=plain, limit=10 ** 6):
    """One full iteration: the number of calls and every name of every page."""
    cursor, calls, names = b'0', 0, []
    while calls < limit:
        reply = call(c, 'SCAN', cursor, *extra)
        assert not isinstance(reply, dict), reply
        calls += 1
        cursor = reply[0]
        names += reply[1]
        if cursor == b'0': return calls, names
    return calls, None


def pipeline(c, commands):
    c.sock.sendall(b''.join(b'*%d\r\n' % len(a) + b''.join(b'$%d\r\n%s\r\n' % (len(x), x) for x in a)
                            for a in ([str(x).encode() for x in command] for command in commands)))
    return [c.read() for _ in commands]


def load(c, first, last, prefix='key'):
    for base in range(first, last, 2000):
        pipeline(c, [('SET', f'{prefix}:{i}', 'v') for i in range(base, min(last, base + 2000))])


def geometry(c):
    """Shards and workers of the candidate."""
    info = dict(line.split(':', 1) for line in c.cmd('INFO', 'server').decode().split('\r\n') if ':' in line)
    return int(info['shards']), int(info.get('fused_threads', 2))


def probe(run, label, c, shards, workers, unpaused, port, databases):
    """`shards` is 1 for Redis. `unpaused`: every call is one step (strict engine) through a table."""
    rows = {}

    def count(what, calls, allowed):
        rows[what] = calls
        print(f'{label}: {what}: {calls} calls (allowed {allowed})', flush=True)
        if not run.oracle: run.check(f'{label}: {what}: {calls} calls, allowed {allowed}', calls <= allowed, True)

    def same(what, names):
        rows[what] = sorted(names)
        if not run.oracle:
            run.check(f'{label}: {what}: the names of Redis', sorted(names) == run.reference.get(what), True)

    # A call that is one step passes a shard of few keys in table/(10 COUNT) calls; the first
    # table of a shard has room for 1,024 keys.
    step = lambda count: -(-1024 // (10 * count)) if unpaused else 1
    assert c.cmd('FLUSHALL') == b'OK'
    for size in (10, 1, 1000):
        calls, names = walk(c, 'COUNT', size)
        count(f'empty at boot, COUNT {size}', calls, shards)
        same(f'names of empty, COUNT {size}', names)
    for key in ('a', 'bb', 'ccc'):
        assert c.cmd('SET', key, 'v') == b'OK'
    for extra in ((), ('MATCH', 'a'), ('MATCH', '*'), ('COUNT', 1), ('COUNT', 1000), ('TYPE', 'string'), ('TYPE', 'hash')):
        calls, names = walk(c, *extra)
        size = extra[1] if extra[:1] == ('COUNT',) else 10
        count(f'three keys, SCAN {" ".join(map(str, extra))}', calls, shards + 3 * (step(size) + 1))
        same(f'names of three keys, SCAN {" ".join(map(str, extra))}', names)

    load(c, 0, KEYS)
    assert c.cmd('HSET', 'key:hash', 'f', 'v') == 1
    everything = set(b'key:%d' % i for i in range(KEYS)) | {b'a', b'bb', b'ccc', b'key:hash'}
    for size in (1, 10, 100, 1000):
        for how, call in (('SCAN', plain), ('EXEC of SCAN', in_exec)):
            if size == 1 and call is in_exec: continue
            calls, names = walk(c, 'COUNT', size, call=call)
            # A call ends its shard or has examined COUNT keys: no more calls than that needs. One
            # exception: a call that is one step and asks for one key walks ten homes, and ten
            # homes of a table that is a third full hold no key once in twenty times.
            count(f'{KEYS} keys, {how} COUNT {size}', calls,
                  len(everything) // size * (2 if unpaused and size == 1 else 1) + 2 * shards)
            if not run.oracle:
                run.check(f'{label}: {how} COUNT {size} returns every key', set(names) == everything, True)
                run.check(f'{label}: {how} COUNT {size} returns no key twice in a table at rest',
                          len(names), len(everything))
    pages = []
    cursor = b'0'
    while True:
        cursor, page = c.cmd('SCAN', cursor, 'COUNT', 10)
        pages.append(len(page))
        if cursor == b'0': break
    if not run.oracle:
        # COUNT is a hint, but a page must stay a page: the homes of the last key and no more.
        run.check(f'{label}: largest page of COUNT 10 is {max(pages)} keys', max(pages) <= 20, True)
    for extra in (('MATCH', 'key:1*', 'COUNT', 100), ('MATCH', 'key:19?9*', 'COUNT', 10), ('TYPE', 'hash', 'COUNT', 500),
                  ('MATCH', 'nothing*', 'COUNT', 1000), ('MATCH', 'key:*5', 'TYPE', 'string', 'COUNT', 50)):
        calls, names = walk(c, *extra)
        size = extra[extra.index('COUNT') + 1]
        # MATCH and TYPE pick among the keys that a call examined: they change no call count.
        count(f'{KEYS} keys, SCAN {" ".join(map(str, extra))}', calls, len(everything) // size + 2 * shards)
        same(f'names of SCAN {" ".join(map(str, extra))}', names)

    # The scans of one collection have the same COUNT: a number of members, before MATCH chooses.
    members = 20000
    for first in range(0, members, 1000):
        ids = range(first, first + 1000)
        pipeline(c, [('SADD', 'scan:s', *(f'm{i}' for i in ids)), ('HSET', 'scan:h', *(x for i in ids for x in (f'm{i}', i))),
                     ('ZADD', 'scan:z', *(x for i in ids for x in (i, f'm{i}')))])
    for command, key, width in (('SSCAN', 'scan:s', 1), ('HSCAN', 'scan:h', 2), ('ZSCAN', 'scan:z', 2)):
        for size in (10, 100, 1000):
            for extra in ((), ('MATCH', 'm*7')):
                cursor, calls, names = b'0', 0, []
                while True:
                    cursor, page = c.cmd(command, key, cursor, 'COUNT', size, *extra)
                    calls += 1
                    names += page[::width]
                    if cursor == b'0': break
                what = f'{command} of {members} members, COUNT {size} {" ".join(extra)}'
                count(what, calls, members // size * 3 // 2 + 2)
                same('names of ' + what, set(names))
    assert c.cmd('DEL', 'scan:s', 'scan:h', 'scan:z') == 3

    if databases > 1:
        # A database of ten keys beside one of twenty thousand in the same tables.
        assert c.cmd('SELECT', 1) == b'OK'
        calls, names = walk(c)
        count('empty database beside a full one', calls, shards)
        same('names of the empty database beside a full one', names)
        for i in range(10):
            assert c.cmd('SET', f'other:{i}', 'v') == b'OK'
        calls, names = walk(c)
        if not unpaused: count('ten keys beside a full database', calls, shards + 10)
        same('names of ten keys beside a full database', names)
        assert c.cmd('FLUSHDB') == b'OK'
        assert c.cmd('SELECT', 0) == b'OK'

    # While other keys come and go (the tables grow and shrink under the walk) and shards change
    # owners, every key that stays is returned by every iteration.
    stop, churned, moved = threading.Event(), [0], [0]

    def churn():
        with Resp(port) as other:
            other.sock.settimeout(30)
            while not stop.is_set():
                load(other, 0, 3 * KEYS, prefix='churn')
                for base in range(0, 3 * KEYS, 2000):
                    pipeline(other, [('DEL', f'churn:{i}') for i in range(base, base + 2000)])
                churned[0] += 1

    def move():
        with Resp(port) as other:
            pick = random.Random(7)
            while not stop.is_set():
                moved[0] += other.cmd('DEBUG', 'HANDOFF', pick.randrange(shards), pick.randrange(workers)) == b'OK'
                stop.wait(.002)

    threads = [threading.Thread(target=churn)] + ([] if run.oracle else [threading.Thread(target=move)])
    for thread in threads: thread.start()
    missing = foreign = 0
    try:
        for size, extra in ((10, ()), (100, ()), (10, ('MATCH', 'key:*')), (7, ('TYPE', 'string')), (1000, ()),
                            (10, ('EXEC',))):
            call = in_exec if extra == ('EXEC',) else plain
            _, names = walk(c, 'COUNT', size, *(() if call is in_exec else extra), call=call)
            seen = set(names)
            missing += len(everything - seen - ({b'a', b'bb', b'ccc'} if 'MATCH' in extra else set())
                           - ({b'key:hash'} if 'TYPE' in extra else set()))
            foreign += sum(1 for name in seen if name not in everything and not name.startswith(b'churn:'))
    finally:
        stop.set()
        for thread in threads: thread.join()
    print(f'{label}: under churn: {churned[0]} rounds of {3 * KEYS} keys, {moved[0]} shard moves, '
          f'{missing} missing, {foreign} foreign', flush=True)
    run.check(f'{label}: keys that stay are returned under churn and moves', missing, 0)
    run.check(f'{label}: nothing foreign is returned under churn and moves', foreign, 0)

    # A flush keeps the capacity of the tables; an empty shard is still one call.
    assert c.cmd('FLUSHALL') == b'OK'
    calls, names = walk(c)
    count(f'empty after a flush of {KEYS} keys', calls, shards)
    same('names after a flush', names)
    for i in range(10):
        assert c.cmd('SET', f'late:{i}', 'v') == b'OK'
    calls, names = walk(c)
    if not unpaused: count('ten keys after a flush', calls, shards + 10)
    same('names of ten keys after a flush', names)
    assert c.cmd('PING') == b'PONG'
    return rows


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    failures, reference = 0, {}
    for binary, oracle in [(args.oracle, True), (args.binary, False)]:
        run = Run(args, binary, oracle)
        run.reference = reference
        legs = [('redis', 0, 16, 0)] if oracle else \
            list(itertools.product(('uring', 'epoll'), (0, 1), (1, 16), (0,))) + [('uring', 0, 16, 1)]
        for engine, strict, databases, read_local in legs:
            args.databases = databases
            label = 'redis' if oracle else f'{engine}-strict{strict}-db{databases}-rl{read_local}'
            extra = [] if oracle else ['--net-io', engine, '--strict-order', str(strict),
                                       '--read-local', str(read_local), '--enable-debug-command', 'yes']
            try:
                with Server(run, label, '1s', extra=extra) as server, Resp(server.port) as c:
                    c.sock.settimeout(30)
                    shards, workers = (1, 1) if oracle else geometry(c)
                    rows = probe(run, label, c, shards, workers, strict and databases == 1, server.port, databases)
                if oracle: reference = run.reference = rows
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'scan_count: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
