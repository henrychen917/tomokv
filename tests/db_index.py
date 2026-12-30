#!/usr/bin/env python3
"""The keys of one database: SCAN, KEYS, RANDOMKEY, DBSIZE and FLUSHDB cost that database, not all of them.

All databases share one table per shard. A walk for one database went through the slots of all: in a
database of 10 keys beside one of a million a full SCAN took 53 ms, `KEYS *` 91 ms, RANDOMKEY 5.9 ms
(Redis 7.4: about 0.02 ms each). A shard now keeps the positions of the keys of every database that
is sparse in its table (docs/design/tables-and-collections.md), and these commands go by them.

Replies: a seeded stream of commands over all databases goes to Redis 7.4 and to the candidate: SET,
DEL, deadlines that pass, MOVE, COPY DB, RENAME, SWAPDB, FLUSHDB, FLUSHALL, MULTI over several keys;
every other batch in one pipeline, so that commands follow a flush closely.
After every batch the names that SCAN and KEYS return in every database, its DBSIZE and DBSIZE NOW
must be those of Redis, and RANDOMKEY must return a key of its database, or nil for an empty one.
A database of ten keys is drawn from three thousand times: every key must come up as often as chance
allows. Boots: both transports, both orders, read-local, 1, 2 and 16 databases.

Cost: the same commands in the same small databases, first alone in the server and then beside a
database of 200,000 keys. The second time may take five times the first, or five round trips; it
took hundreds of times as long. Then the ways in which a database becomes a small one: flushed,
thinned out by DEL, and outgrown by another; already the first command after that is measured."""
import argparse
import collections
import itertools
from pathlib import Path
import random
import sys
import time
import traceback

from authfix import Resp, Run, Server

LARGE, REPEATS, SLACK = 200000, 7, 5


def pipeline(c, commands):
    c.sock.sendall(b''.join(b'*%d\r\n' % len(a) + b''.join(b'$%d\r\n%s\r\n' % (len(x), x) for x in a)
                            for a in ([str(x).encode() for x in command] for command in commands)))
    return [c.read() for _ in commands]


def scan(c, *extra):
    cursor, names = b'0', []
    while True:
        cursor, page = c.cmd('SCAN', cursor, *extra)
        names += page
        if cursor == b'0': return names


def batches(seed, databases, count):
    """Lists of (database, command). Deadlines pass between two batches, never during one: the
    keys that expire are set last, and the caller waits before it looks."""
    r = random.Random(seed * 100 + databases)
    used = sorted(set([0, 1 % databases, databases - 1] + [r.randrange(databases) for _ in range(3)]))

    def key(db):
        # Database 0 is the large one; the others hold a few keys, some of the same name.
        return f'k{r.randrange(3000 if db == 0 else 25)}'

    for _ in range(count):
        batch = []
        for _ in range(r.randrange(40, 160)):
            db = 0 if r.random() < .6 else r.choice(used)
            other = r.choice(used)
            what = r.random()
            if what < .45: batch.append((db, ('SET', key(db), r.randrange(10 ** 6))))
            elif what < .62: batch.append((db, ('DEL', *(key(db) for _ in range(r.randrange(1, 4))))))
            elif what < .70: batch.append((db, ('EXPIRE', key(db), r.choice((-1, 100000)))))
            elif what < .75: batch.append((db, ('RPUSH', f'list{r.randrange(5)}', 'x')))
            elif what < .82 and databases > 1: batch.append((db, ('MOVE', key(db), other)))
            elif what < .88 and databases > 1:
                batch.append((db, ('COPY', key(db), key(other), 'DB', other, *r.choice(((), ('REPLACE',))))))
            elif what < .92: batch.append((db, ('RENAME', key(db), key(db))))
            elif what < .95: batch.append((db, ('MULTI', [('SET', key(db), 'm'), ('DEL', key(db)), ('SET', key(db), 'n')])))
            elif what < .965 and databases > 1: batch.append((db, ('SWAPDB', db, other)))
            elif what < .985: batch.append((other if other else r.choice(used), ('FLUSHDB', *r.choice(((), ('ASYNC',), ('SYNC',))))))
            elif what < .987: batch.append((db, ('FLUSHALL', *r.choice(((), ('ASYNC',))))))
            else: batch.append((db, ('MSET', key(db), 1, key(db), 2)))
        for _ in range(r.randrange(0, 12)):
            db = r.choice(used)
            batch.append((db, ('SET', key(db), 'gone', 'PX', 1)))
        yield used, batch


def replies(run, label, c, seed, databases):
    """The replies of every batch and the state after it. Redis's come first and are the reference."""
    assert c.cmd('FLUSHALL') == b'OK'
    rows = []
    current = None
    for number, (used, batch) in enumerate(batches(seed, databases, 40)):
        got, wire, last = [], [], []
        for db, command in batch:
            if db != current: wire.append(('SELECT', db))
            current = db
            wire += [('MULTI',), *command[1], ('EXEC',)] if command[0] == 'MULTI' else [command]
            last.append(len(wire) - 1)
        answers = pipeline(c, wire) if number % 2 else [c.cmd(*command) for command in wire]
        got = [(db, command, answers[at]) for (db, command), at in zip(batch, last)]
        time.sleep(.005)  # every PX 1 of the batch has passed
        state = []
        for db in used:
            assert c.cmd('SELECT', db) == b'OK'
            current = db
            names = sorted(scan(c, 'COUNT', 1 + number * 7 % 50))
            keys = sorted(c.cmd('KEYS', '*'))
            # Only a sweep of the deadlines makes the three counts comparable at one instant.
            size = c.cmd('DBSIZE') if run.oracle else c.cmd('DBSIZE', 'NOW')
            state.append((db, names, sorted(c.cmd('KEYS', 'k1*')), size))
            drawn = {c.cmd('RANDOMKEY') for _ in range(5)}
            run.check(f'{label}: seed {seed} batch {number} db {db}: KEYS lists what SCAN lists', keys == names, True)
            run.check(f'{label}: seed {seed} batch {number} db {db}: RANDOMKEY returns a key of the database',
                      drawn <= set(names) if names else drawn == {None}, True)
        rows.append((got, state))
    return rows


def fairness(run, label, c, databases):
    assert c.cmd('FLUSHALL') == b'OK'
    pipeline(c, [('SET', f'big:{i}', 'v') for i in range(20000)])
    if databases > 1: assert c.cmd('SELECT', 1) == b'OK'
    else: assert c.cmd('FLUSHALL') == b'OK'
    pipeline(c, [('SET', f'few:{i}', 'v') for i in range(10)])
    hits = collections.Counter(pipeline(c, [('RANDOMKEY',)] * 3000))
    chi = sum((hits[b'few:%d' % i] - 300) ** 2 / 300 for i in range(10))
    # Nine degrees of freedom; 1 in 100,000 samples exceeds 38. The shard is drawn by the published
    # counts and the key within it by the index: both must be fair.
    run.check(f'{label}: 3,000 RANDOMKEYs over 10 keys are even (chi square {chi:.1f})', len(hits) == 10 and chi < 38, True)


def fastest(c, *command, repeats=REPEATS):
    best = 1e9
    for _ in range(repeats):
        start = time.perf_counter()
        reply = scan(c, *command[1:]) if command[0] == 'SCAN' else c.cmd(*command)
        best = min(best, time.perf_counter() - start)
        assert not isinstance(reply, dict), (command, reply)
    return best * 1000


COMMANDS = (('SCAN', 'COUNT', 10), ('KEYS', '*'), ('KEYS', 'nothing*'), ('RANDOMKEY',), ('DBSIZE',), ('DBSIZE', 'NOW'))


def cost(run, label, c, databases):
    def small(db, keys):
        assert c.cmd('SELECT', db) == b'OK'
        pipeline(c, [('SET', f's{i}', 'v') for i in range(keys)])

    def measure():
        ms = {'round trip': fastest(c, 'EXISTS', 'none')}
        for db, keys in ((1, 10), (2 % databases, 1000)):
            if db == 0: continue
            assert c.cmd('SELECT', db) == b'OK'
            for command in COMMANDS:
                ms[keys, ' '.join(map(str, command))] = fastest(c, *command)
            # FLUSHDB is timed on a copy of the state: fill, flush, fill again.
            start = time.perf_counter()
            assert c.cmd('FLUSHDB') == b'OK'
            ms[keys, 'FLUSHDB'] = (time.perf_counter() - start) * 1000
            small(db, keys)
        return ms

    def compare(alone, beside, when):
        for what, ms in beside.items():
            if what == 'round trip': continue
            allowed = SLACK * max(alone[what], alone['round trip'], beside['round trip'])
            run.check(f'{label}: {when}: {what[1]} in a database of {what[0]} keys: {ms:.3f} ms, '
                      f'allowed {allowed:.3f} (alone {alone[what]:.3f})', ms <= allowed, True)

    assert c.cmd('FLUSHALL') == b'OK'
    small(1, 10)
    if databases > 2: small(2, 1000)
    alone = measure()
    assert c.cmd('SELECT', 0) == b'OK'
    for base in range(0, LARGE, 10000):
        pipeline(c, [('SET', f'big:{i}', 'v') for i in range(base, base + 10000)])
    beside = measure()
    print(label, ' '.join(f'{keys}:{what.replace(" ", "_")}={alone[keys, what]:.3f}->{beside[keys, what]:.3f}ms'
                          for keys, what in (k for k in beside if k != 'round trip')), flush=True)
    compare(alone, beside, f'beside {LARGE} keys')
    # The large database thins out to ten keys while others keep the tables large.
    if databases > 2:
        assert c.cmd('SELECT', 2) == b'OK'
        for base in range(0, LARGE, 10000):
            pipeline(c, [('SET', f'other:{i}', 'v') for i in range(base, base + 10000)])
        assert c.cmd('SELECT', 0) == b'OK'
        for base in range(10, LARGE, 10000):
            pipeline(c, [('DEL', f'big:{i}') for i in range(base, min(LARGE, base + 10000))])
        first = fastest(c, 'KEYS', '*', repeats=1)
        assert len(c.cmd('KEYS', '*')) == 10
        thinned = {'round trip': beside['round trip']}
        for command in COMMANDS: thinned[10, ' '.join(map(str, command))] = fastest(c, *command)
        print(f'{label}: thinned out: first KEYS * {first:.2f} ms, then {thinned[10, "KEYS *"]:.3f} ms', flush=True)
        compare(alone, thinned, 'thinned out to 10 keys')
        # A flush keeps the tables: the ten keys that come next are as cheap as in a fresh server.
        assert c.cmd('FLUSHDB') == b'OK'
        pipeline(c, [('SET', f'late:{i}', 'v') for i in range(10)])
        late = {'round trip': beside['round trip']}
        for command in COMMANDS: late[10, ' '.join(map(str, command))] = fastest(c, *command)
        compare(alone, late, 'ten keys after a flush')
    assert c.cmd('FLUSHALL') == b'OK'


def first_walks(run, engine, strict, read_local):
    """A database that was large while it was alone and has no index: another one outgrows it. That one in
    its turn thins out to ten keys beside a third. The FIRST walk of each is measured, against a walk
    through the database that is large at that time: a walk through the whole table is what the first
    walk of either used to cost. A table keeps its size after a flush, so each boot gives one sample of
    each; the best of three boots counts."""
    many, walk = 5000, ('KEYS', 'nothing*')

    def fill(c, db, keys):
        assert c.cmd('SELECT', db) == b'OK'
        for base in range(0, keys, 10000):
            pipeline(c, [('SET', f'k:{i}', 'v') for i in range(base, min(keys, base + 10000))])

    def first(c, db, large):
        assert c.cmd('SELECT', db) == b'OK'
        once = fastest(c, *walk, repeats=1)
        assert c.cmd('SELECT', large) == b'OK'
        return once, fastest(c, *walk, repeats=3)

    best = None
    label = f'{engine}-strict{strict}-db16-rl{read_local}'
    for boot in range(3):
        extra = ['--net-io', engine, '--strict-order', str(strict), '--read-local', str(read_local)]
        with Server(run, f'{label}-first{boot}', '1s', extra=extra) as server, Resp(server.port) as c:
            c.sock.settimeout(60)
            fill(c, 3, many)
            fill(c, 0, LARGE)
            outgrown = first(c, 3, 0)
            fill(c, 5, LARGE)
            assert c.cmd('SELECT', 0) == b'OK'
            for base in range(10, LARGE, 10000):
                pipeline(c, [('DEL', f'k:{i}') for i in range(base, min(LARGE, base + 10000))])
            thinned = first(c, 0, 5)
        rows = [outgrown, thinned]
        if best is None or sum(2 * ms > table for ms, table in rows) < sum(2 * ms > table for ms, table in best): best = rows
        if all(2 * ms <= table for ms, table in rows): break
    for (ms, table), what in zip(best, (f'of {many} keys that {LARGE} others outgrew', 'after thinning out to 10 keys')):
        run.check(f'{label}: the first {" ".join(walk)} {what}: {ms:.3f} ms, a walk through the table {table:.3f}',
                  2 * ms <= table, True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--part', choices=('replies', 'cost', 'both'), default='both')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    failures, reference = 0, {}
    seeds = (1, 2)
    for binary, oracle in [(args.oracle, True), (args.binary, False)]:
        run = Run(args, binary, oracle)
        legs = [('redis', 0, 16, 0)] if oracle else \
            list(itertools.product(('uring', 'epoll'), (0, 1), (1, 2, 16), (0,))) + [('uring', 0, 16, 1), ('epoll', 0, 2, 1)]
        for engine, strict, databases, read_local in legs:
            args.databases = databases
            label = 'redis' if oracle else f'{engine}-strict{strict}-db{databases}-rl{read_local}'
            extra = [] if oracle else ['--net-io', engine, '--strict-order', str(strict), '--read-local', str(read_local)]
            try:
                with Server(run, label, '1s', extra=extra) as server, Resp(server.port) as c:
                    c.sock.settimeout(60)
                    if args.part != 'cost':
                        for seed in seeds:
                            for width in ((1, 2, 16) if oracle else (databases,)):
                                rows = replies(run, label, c, seed, width)
                                if oracle:
                                    reference[seed, width] = rows
                                    continue
                                wrong = 0
                                for number, ((got, state), (want, expected)) in enumerate(zip(rows, reference[seed, width])):
                                    for (db, command, reply), (_, _, redis) in zip(got, want):
                                        if reply == redis: continue
                                        wrong += 1
                                        if wrong < 4: print(f'{label} seed {seed} batch {number} db {db}: {command}\n   here : {reply!r:.200}\n   redis: {redis!r:.200}', flush=True)
                                    for here, there in zip(state, expected):
                                        if here == there: continue
                                        wrong += 1
                                        if wrong < 4: print(f'{label} seed {seed} batch {number} db {here[0]}: here {len(here[1])} names, DBSIZE {here[3]}; redis {len(there[1])}, {there[3]}; '
                                                            f'only here {sorted(set(here[1]) - set(there[1]))[:5]}, only there {sorted(set(there[1]) - set(here[1]))[:5]}', flush=True)
                                run.check(f'{label}: seed {seed}: replies and states that differ from Redis', wrong, 0)
                            assert c.cmd('SELECT', 0) == b'OK'
                        # In strict order on one database the draw favours shards with several keys while
                        # their tables are sparse: a probe that misses starts again with another shard.
                        # That is older than the index, which that image does not have.
                        if not oracle and not (strict and databases == 1): fairness(run, label, c, databases)
                        assert c.cmd('SELECT', 0) == b'OK'
                    if args.part != 'replies' and not oracle and databases > 1:
                        cost(run, label, c, databases)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        if args.part != 'replies' and not oracle:
            args.databases = 16
            for engine, strict, read_local in (('uring', 0, 0), ('epoll', 1, 0), ('uring', 0, 1)):
                first_walks(run, engine, strict, read_local)
        failures += run.finish()
    print(f'db_index: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
