#!/usr/bin/env python3
"""A DEL over several keys counts what there was at one instant (docs/design/multi-key-commands.md#one-task-per-worker).

It claims its keys, looks at them and deletes them in its first visit to each worker, while others write the same
keys. The first part counts: every way to create keys here tells how many it has created (MSETNX, SET NX, EXISTS
and MSET in one EXEC, a script), and every way to delete them how many it has deleted (DEL and UNLINK of any
keys, some of them named twice, in an EXEC, in a script). In the end both sums must differ by the number of keys
that are left. The second part has blind writes: MSETs of a whole group of keys, whose replies tell nothing. So
every DEL of the group must find all of them or none. Meanwhile shards move from worker to worker.
The third part is about the way: a DEL or an MSETNX without a rival waits for no other worker, so no task is
parked for it."""
import argparse
from pathlib import Path
import random
import sys
import threading
import time
import traceback

from authfix import Run, Server
from units_live import mover
from versions_kept import frame

NEW = """local n = 0
for _, k in ipairs(KEYS) do if redis.call('SET', k, ARGV[1], 'NX') then n = n + 1 end end return n"""
GONE = "local n = 0 for _, k in ipairs(KEYS) do n = n + redis.call('DEL', k) end return n"


def info(c, *names):
    rows = dict(line.split(':', 1) for line in c.cmd('INFO').decode(errors='replace').split('\r\n') if ':' in line)
    return [int(rows[n]) for n in names]


def pipeline(c, *frames):
    c.sock.sendall(b''.join(frame(*f) for f in frames))
    return [c.read() for _ in frames]


def sums(server, seconds, failed, made, gone, asked):
    names, stop = [f'sum:{i}' for i in range(24)], time.monotonic() + seconds

    def body(me):
        rng = random.Random(me)
        created = deleted = commands = 0
        try:
            with server.client() as c:
                c.sock.settimeout(40)
                while time.monotonic() < stop:
                    keys = rng.sample(names, rng.randint(2, 10))
                    pick = rng.random()
                    if pick < .12:
                        created += len(keys) * c.cmd('MSETNX', *[w for k in keys for w in (k, me)])
                    elif pick < .22:
                        created += c.cmd('SET', keys[0], me, 'NX') == b'OK'
                    elif pick < .4:
                        reply = pipeline(c, ('MULTI',), ('EXISTS', *keys), ('MSET', *[w for k in keys for w in (k, me)]),
                                         ('EXEC',))[-1]
                        assert reply[1] == b'OK', reply
                        created += len(keys) - reply[0]
                    elif pick < .5:
                        reply = c.cmd('EVAL', NEW, len(keys), *keys, me)
                        assert isinstance(reply, int), reply
                        created += reply
                    elif pick < .85:
                        twice = keys + rng.sample(keys, rng.randint(0, 2))
                        reply = c.cmd(rng.choice(['DEL', 'UNLINK']), *twice)
                        assert 0 <= reply <= len(keys), reply
                        deleted += reply
                    elif pick < .93:
                        deleted += pipeline(c, ('MULTI',), ('DEL', *keys), ('EXEC',))[-1][0]
                    elif pick < .97:
                        reply = c.cmd('EVAL', GONE, len(keys), *keys)
                        assert isinstance(reply, int), reply
                        deleted += reply
                    else:
                        deleted += sum(pipeline(c, *[('DEL', *rng.sample(names, 3)) for _ in range(6)]))
                    commands += 1
        except Exception as error:
            failed.append(f'sums {me}: {error!r}')
        made.append(created)
        gone.append(deleted)
        asked.append(commands)
    return names, [threading.Thread(target=body, args=(me,), daemon=True) for me in range(8)]


def whole(server, size, seconds, failed, counts):
    names, stop = [f'all{size}:{i}' for i in range(size)], time.monotonic() + seconds

    def body(me):
        rng = random.Random(me)
        try:
            with server.client() as c:
                c.sock.settimeout(40)
                pairs = [w for k in names for w in (k, me)]
                while time.monotonic() < stop:
                    if me < 2:
                        for reply in pipeline(c, *[('MSET', *pairs)] * rng.randint(1, 8)):
                            assert reply == b'OK', reply
                    elif me == 2:
                        assert c.cmd('MSETNX', *pairs) in (0, 1)
                    elif me < 5:
                        got = c.cmd(rng.choice(['DEL', 'UNLINK']), *rng.sample(names, size))
                        assert got in (0, size), f'{got} of {size} keys were there'
                        counts[got] = counts.get(got, 0) + 1
                    else:
                        got = c.cmd('EXISTS', *names)
                        assert got in (0, size), f'{got} of {size} keys are there'
        except Exception as error:
            failed.append(f'whole {me}: {error!r}')
    return [threading.Thread(target=body, args=(me,), daemon=True) for me in range(6)]


def beside_others(run, label, server, seconds):
    failed, made, gone, asked, moved, counts = [], [], [], [], [0], {8: {}, 32: {}}
    with server.client() as c:
        workers = len({who for _shard, who in c.cmd('DEBUG', 'SHARDS', *[f'k{i}' for i in range(400)])})
        names, threads = sums(server, seconds, failed, made, gone, asked)
        for size in counts:
            threads += whole(server, size, seconds, failed, counts[size])
        threads += mover(server, workers, seconds, failed, moved, None)
        for t in threads:
            t.start()
        for t in threads:
            t.join(60)
        run.check(f'{label} beside others: no wrong reply, nobody hangs', [failed, any(t.is_alive() for t in threads)], [[], False])
        left = c.cmd('EXISTS', *names)
        run.check(f'{label} beside others: keys created, deleted, left', [sum(made), sum(gone), left],
                  lambda v: v[0] == v[1] + v[2] and v[1] > 1000)
        run.check(f'{label} beside others: DELs of 8 and of 32 keys that found none and all', [sorted(x.items()) for x in counts.values()],
                  lambda v: all(len(x) == 2 and min(n for _, n in x) > 5 for x in v))
        run.check(f'{label} beside others: shards moved', moved[0], lambda v: v > 10)
        run.check(f'{label} beside others: no order violation', info(c, 'atomic_txn_order_violations'), [0])


def alone(run, label, server):
    with server.client() as c:
        c.sock.settimeout(20)
        names = [f'lone:{i}' for i in range(8)]
        time.sleep(.2)
        before = info(c, 'atomic_deferred_tasks', 'atomic_group_retries')
        for n in range(200):
            pairs = [w for k in names for w in (k, n)]
            replies = [c.cmd('MSETNX', *pairs), c.cmd('MSETNX', *pairs), c.cmd('DEL', *names), c.cmd('DEL', *names),
                       c.cmd('MSET', *pairs), c.cmd('UNLINK', *names)]
            if replies != [1, 0, 8, 0, b'OK', 8]:
                run.check(f'{label} alone: replies', replies, [1, 0, 8, 0, b'OK', 8])
                return
        after = info(c, 'atomic_deferred_tasks', 'atomic_group_retries')
        run.check(f'{label} alone: tasks that waited for another worker, and second attempts', [b - a for a, b in zip(before, after)], [0, 0])


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--seconds', type=float, default=5)
    p.add_argument('--legs', default='uring-0-16-0,epoll-0-1-0,uring-1-16-0,uring-0-16-1',
                   help='engine-strict-databases-readlocal, comma separated')
    p.add_argument('--extra', default='', help='more server options for every leg')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary)
    for leg in args.legs.split(','):
        engine, strict, databases, read_local = leg.split('-')
        args.databases = int(databases)
        label = f'{engine}-strict{strict}-db{databases}-rl{read_local}'
        extra = ['--net-io', engine, '--strict-order', strict, '--read-local', read_local, '--enable-debug-command', 'yes',
                 '--client-lb', '0', '--key-lb', '0', *args.extra.split()]
        try:
            with Server(run, label, '1s', extra=extra) as server:
                alone(run, label, server)
                beside_others(run, label, server, args.seconds)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed', False, True)
    failures = run.finish()
    print(f'del_counts: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
