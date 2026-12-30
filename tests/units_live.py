#!/usr/bin/env python3
"""One task per worker for a command over several keys (docs/design/multi-key-commands.md#one-task-per-worker).

A command is cut by worker, and the worker cuts its share into parts, one for each shard. Here every
connection has keys of its own on all shards and predicts every reply to its pipelines: MSET, MGET, EXISTS,
TOUCH, the reads over several sets and sorted sets, PFCOUNT and LCS between plain writes, transactions and
large values. Meanwhile shards move from worker to worker without a pause, and other connections write
the same twelve keys with one MSET each and read them back: whole or not at all. With a log, the server is
stopped after that and started again, and every connection finds its last values.
`saved`: one save follows the other and has no room for all the old values that it needs first. A part of an
MSET has to wait for that, and the other part and the reads behind it as well: in the order in which they came.
`between`: an MSET over many keys of one shard comes to a key that an open MSET over two workers has written. It goes
before that one. Others read its last key and the far key of the open one: who sees the later sees the earlier.
`refused` fills the memory: an MSET that is refused has changed none of its keys. `watched` has a WATCH and
a tracked read on every key of an MSET."""
import argparse
import collections
from pathlib import Path
import random
import sys
import threading
import time
import traceback

import _lib
from authfix import Run, Server
from versions_kept import frame

SHARDS = 16


def text(value):
    return value if value is None or isinstance(value, bytes) else str(value).encode()


def lcs(a, b):
    row = [0] * (len(b) + 1)
    for x in a:
        above = row[:]
        for j, y in enumerate(b):
            row[j + 1] = above[j] + 1 if x == y else max(above[j + 1], row[j])
    return row[-1]


class Model:
    """The keys of one connection, and commands with the replies that they must get."""

    def __init__(self, me):
        self.me, self.rng, self.n = me, random.Random(me), 0
        self.texts, self.sets, self.scores, self.logs = {}, {}, {}, {}

    def names(self, kind, low, high, of=24, twice=False):
        many = self.rng.randint(low, high)
        picks = [self.rng.randrange(of) for _ in range(many)] if twice else self.rng.sample(range(of), many)
        return [f'{kind}{self.me}:{i}' for i in picks]

    def value(self):
        self.n += 1
        return (f'{self.me}:{self.n}:' + ('z' * 5000 if self.rng.random() < .04 else '')).encode()

    def commands(self, count):
        rng, out = self.rng, []
        for _ in range(count):
            pick = rng.random()
            if pick < .22:
                names = self.names('t', 2, 10)
                pairs = [(name, self.value()) for name in names]
                self.texts.update(pairs)
                out.append((('MSET', *[w for pair in pairs for w in pair]), b'OK'))
            elif pick < .47:
                names = self.names('t', 2, 12, twice=True)
                out.append((('MGET', *names), [self.texts.get(name) for name in names]))
            elif pick < .57:
                names = self.names('t', 2, 12, of=40, twice=True)
                out.append(((rng.choice(['EXISTS', 'TOUCH']), *names), sum(name in self.texts for name in names)))
            elif pick < .63:
                name, value = self.names('t', 1, 1)[0], self.value()
                self.texts[name] = value
                out.append((('SET', name, value), b'OK'))
            elif pick < .68:
                name = self.names('t', 1, 1)[0]
                out.append((('DEL', name), int(self.texts.pop(name, None) is not None)))
            elif pick < .72:
                names = self.names('t', 2, 4)
                value = self.value()
                out.append((('MULTI',), b'OK'))
                for name in names:
                    self.texts[name] = value
                    out.append((('SET', name, value), b'QUEUED'))
                out.append((('MGET', *names), b'QUEUED'))
                out.append((('EXEC',), [b'OK'] * len(names) + [[value] * len(names)]))
            elif pick < .78:
                name, member = self.names('s', 1, 1, of=8)[0], f'm{rng.randrange(12)}'.encode()
                members = self.sets.setdefault(name, set())
                out.append((('SADD', name, member), int(member not in members)))
                members.add(member)
            elif pick < .86:
                names = self.names('s', 2, 6, of=8)
                sets = [self.sets.get(name, set()) for name in names]
                verb, want = rng.choice([('SINTER', set.intersection(*sets)), ('SUNION', set.union(*sets)),
                                         ('SDIFF', sets[0].difference(*sets[1:]))])
                if rng.random() < .3:
                    out.append((('SINTERCARD', len(names), *names), len(set.intersection(*sets))))
                else:
                    out.append(((verb, *names), sorted(want)))
            elif pick < .9:
                name, member, score = self.names('z', 1, 1, of=8)[0], f'm{rng.randrange(12)}'.encode(), rng.randrange(100)
                members = self.scores.setdefault(name, {})
                out.append((('ZADD', name, score, member), int(member not in members)))
                members[member] = score
            elif pick < .95:
                names = self.names('z', 2, 6, of=8)
                sets = [self.scores.get(name, {}) for name in names]
                every, some = set.intersection(*[set(x) for x in sets]), set().union(*sets)
                if rng.random() < .3:
                    out.append((('ZINTERCARD', len(names), *names), len(every)))
                else:
                    verb, members = rng.choice([('ZINTER', every), ('ZUNION', some)])
                    ranked = sorted((sum(x.get(m, 0) for x in sets), m) for m in members)
                    out.append(((verb, len(names), *names), [m for _score, m in ranked]))
            elif pick < .98:
                names = self.names('h', 2, 5, of=6)
                for name in names[:2]:
                    items = [f'i{rng.randrange(400)}' for _ in range(5)]
                    self.logs.setdefault(name, set()).update(items)
                    out.append((('PFADD', name, *items), None))
                both = f'h{self.me}:all'
                union = sorted(set().union(*[self.logs.get(name, set()) for name in names]))
                out.append((('DEL', both), None))
                out.append((('PFADD', both, *union), None))
                out.append((('PFCOUNT', *names), 'next'))
                out.append((('PFCOUNT', both), None))
            else:
                a, b = self.names('t', 2, 2)
                x, y = self.texts.get(a, b''), self.texts.get(b, b'')
                if len(x) + len(y) < 200:
                    out.append((('LCS', a, b, 'LEN'), lcs(x, y)))
        return out


def ask(c, batch):
    c.sock.sendall(b''.join(frame(*words) for words, _ in batch))
    replies = [c.read() for _ in batch]
    for i, (words, want) in enumerate(batch):
        got = replies[i]
        if words[0] in ('SINTER', 'SUNION', 'SDIFF'):
            got = sorted(got)
        if want == 'next':
            want = replies[i + 1]
        elif want is None and words[0] in ('PFADD', 'DEL', 'PFCOUNT'):
            continue
        assert got == want, f'{str(words)[:200]}: {str(got)[:120]} instead of {str(want)[:120]}'


def own_keys(server, models, seconds, failed, done):
    stop = time.monotonic() + seconds

    def client(model):
        try:
            with server.client() as c:
                c.sock.settimeout(40)
                while time.monotonic() < stop:
                    batch = model.commands(model.rng.choice([1, 2, 5, 16, 24]))
                    if batch:
                        ask(c, batch)
                    done[0] += len(batch)
        except Exception as error:
            failed.append(f'{model.me}: {error!r}')
    return [threading.Thread(target=client, args=(model,), daemon=True) for model in models]


def whole(server, seconds, failed):
    names, stop = [f'whole:{i}' for i in range(12)], time.monotonic() + seconds

    def body(me):
        try:
            with server.client() as c:
                c.sock.settimeout(40)
                n = 0
                while time.monotonic() < stop:
                    n += 1
                    if me % 2:
                        assert c.cmd('MSET', *[w for name in names for w in (name, f'{me}:{n}')]) == b'OK'
                    else:
                        values = set(c.cmd('MGET', *names))
                        assert len(values) == 1, f'half an MSET: {values}'
        except Exception as error:
            failed.append(f'whole {me}: {error!r}')
    return [threading.Thread(target=body, args=(me,), daemon=True) for me in range(4)]


def mover(server, workers, seconds, failed, moved, saves):
    stop, rng = time.monotonic() + seconds, random.Random(5)

    def body():
        try:
            with server.client() as c:
                c.sock.settimeout(40)
                n = 0
                while time.monotonic() < stop:
                    c.cmd('DEBUG', 'HANDOFF', rng.randrange(SHARDS), rng.randrange(workers))
                    while b'stage=idle' not in (c.cmd('DEBUG', 'HANDOFF') or b''):
                        pass
                    n += 1
                    if saves and n % 200 == 0:
                        c.cmd('BGREWRITEAOF' if saves == 'log' and n % 400 == 0 else 'BGSAVE')
                moved[0] = int(c.cmd('DEBUG', 'HANDOFF').split(b'moved=')[1].split()[0])
        except Exception as error:
            failed.append(f'mover: {error!r}')
    return [threading.Thread(target=body, daemon=True)]


def pipelines(run, label, server, models, seconds, saves, atomic=True):
    failed, done, moved = [], [0], [0]
    with server.client() as c:
        workers = len({who for _shard, who in c.cmd('DEBUG', 'SHARDS', *[f'k{i}' for i in range(400)])})
        c.cmd('MSET', *[w for i in range(12) for w in (f'whole:{i}', 'start')])
    threads = own_keys(server, models, seconds, failed, done) + (whole(server, seconds, failed) if atomic else []) + \
        mover(server, workers, seconds, failed, moved, saves)
    for t in threads:
        t.start()
    for t in threads:
        t.join(60)
        if t.is_alive():
            failed.append('a client never finished')
            break
    run.check(f'{label} pipelines: every reply is the one predicted', failed, [])
    run.check(f'{label} pipelines: commands, shards moved', [done[0], moved[0]], lambda v: v[0] > 2000 and v[1] > 20)


def last_values(run, label, server, models):
    wrong = []
    with server.client() as c:
        c.sock.settimeout(40)
        for m in models:
            names = [f't{m.me}:{i}' for i in range(24)]
            got = c.cmd('MGET', *names)
            wrong += [name for name, value in zip(names, got) if value != m.texts.get(name)]
        run.check(f'{label} started again: whole MSETs', len(set(c.cmd('MGET', *[f'whole:{i}' for i in range(12)]))), 1)
    run.check(f'{label} started again: every connection finds its last values', wrong, [])


def refused(run, label, server):
    with server.client() as c:
        c.sock.settimeout(40)
        names = [f'r{i}' for i in range(10)]
        c.cmd('MSET', *[w for name in names for w in (name, 'old')])
        used = int(c.cmd('INFO', 'memory').split(b'used_memory:')[1].split()[0])
        c.cmd('CONFIG', 'SET', 'maxmemory', used + 200000)
        replies = [c.cmd('MSET', *[w for name in names for w in (name, 'x' * 100000)]) for _ in range(5)]
        values = c.cmd('MGET', *names)
        c.cmd('CONFIG', 'SET', 'maxmemory', 0)
        run.check(f'{label} refused: no memory for one of ten values',
                  all(isinstance(r, dict) and 'OOM' in r.get('error', '') for r in replies), True)
        run.check(f'{label} refused: none of the keys has changed', sorted(set(values)), [b'old'])
        run.check(f'{label} refused: the next one goes through', c.cmd('MSET', *[w for name in names for w in (name, 'new')]), b'OK')
        run.check(f'{label} refused: and is seen', sorted(set(c.cmd('MGET', *names))), [b'new'])


def watched(run, label, server):
    names = [f'w{i}' for i in range(10)]
    with server.client() as c, server.client() as other:
        c.sock.settimeout(20)
        other.sock.settimeout(20)
        seen = []
        for name in names:
            c.cmd('WATCH', name)
            other.cmd('MSET', *[w for n in names for w in (n, 'a')])
            c.cmd('MULTI')
            c.cmd('SET', 'result', 1)
            seen.append(c.cmd('EXEC'))
        run.check(f'{label} watched: an MSET ends the WATCH on each of its keys', seen, [None] * len(names))
        c.cmd('WATCH', *names)
        other.cmd('MGET', *names)
        other.cmd('EXISTS', *names)
        c.cmd('MULTI')
        c.cmd('SET', 'result', 2)
        run.check(f'{label} watched: reads do not', c.cmd('EXEC'), [b'OK'])
    with server.client() as c, server.client() as other:
        c.sock.settimeout(20)
        c.sock.sendall(frame('HELLO', 3))
        c.read()
        c.cmd('CLIENT', 'TRACKING', 'ON')
        c.cmd('MGET', *names)
        other.cmd('MSET', *[w for n in names for w in (n, 'b')])
        gone = set()
        while len(gone) < len(names):
            push = c.file.readline()
            assert push == b'>2\r\n' and c.read() == b'invalidate', push
            gone.update(c.read())
        run.check(f'{label} watched: a tracked MGET hears of every key', sorted(gone), sorted(n.encode() for n in names))


def saved(run, label, server, seconds):
    names = [f'saved:{i}' for i in range(4000)]
    wrong, rounds, stop = [], 0, time.monotonic() + seconds
    with server.client() as c:
        c.sock.settimeout(40)
        workers = collections.defaultdict(lambda: collections.defaultdict(list))
        for name, (shard, worker) in zip(names, c.cmd('DEBUG', 'SHARDS', *names)):
            workers[worker][shard].append(name)
        # Everything is done by one worker, and the two keys of an MSET are in different shards of it.
        pairs = max((list(zip(*sorted(shards.values(), key=len)[-2:])) for shards in workers.values()
                     if len(shards) > 1), key=len)
        clients = [server.client() for _ in range(16)]
        mine = [pairs[i::len(clients)][:8] for i in range(len(clients))]
        try:
            while time.monotonic() < stop:
                rounds += 1
                c.sock.sendall(frame('BGSAVE'))
                value = f'{rounds}:'.encode() + b'v' * 72000
                for client, own in zip(clients, mine):
                    client.sock.settimeout(40)
                    client.sock.sendall(b''.join(frame('MSET', a, value, b, value) + frame('GET', b) + frame('GET', a) +
                                                 frame('MGET', a, b) for a, b in own))
                for client, own in zip(clients, mine):
                    for a, b in own:
                        replies = [client.read() for _ in range(4)]
                        if replies != [b'OK', value, value, [value, value]]:
                            wrong.append((rounds, a, b, [str(r)[:12] for r in replies]))
                c.read()
                while b'rdb_bgsave_in_progress:0' not in c.cmd('INFO', 'persistence'):
                    time.sleep(.001)
        finally:
            for client in clients:
                client.sock.close()
    run.check(f'{label} saved: reads behind an own MSET show it', [len(wrong), wrong[:3]], [0, []])
    run.check(f'{label} saved: saves', rounds, lambda n: n > 5)


def between(run, label, server, seconds, strict):
    names = [f'between:{i}' for i in range(6400)]
    wrong, rounds, first, both, rng, stop = [], 0, 0, 0, random.Random(7), time.monotonic() + seconds
    with server.client() as c:
        c.sock.settimeout(40)
        shards, owner = collections.defaultdict(list), {}
        for name, (shard, worker) in zip(names, c.cmd('DEBUG', 'SHARDS', *names)):
            shards[shard].append(name)
            owner[shard] = worker
        here = max(shards, key=lambda shard: len(shards[shard]))
        there = next(shard for shard in shards if owner[shard] != owner[here])
        many, (far, busy) = shards[here], shards[there][:2]
        near, last = many[0], many[-1]
        def connect():
            conn = server.client()
            conn.close = conn.sock.close
            return conn
        # Whoever asks must not have to wait for one of the two workers himself.
        clients = _lib.landed(connect, lambda conn: conn.cmd('DEBUG', 'IO-THREAD'),
                              lambda worker: worker not in (owner[here], owner[there]), 12)
        try:
            for client in clients:
                client.sock.settimeout(40)
            holder, group, unit, pairs, *readers = clients
            spin = 'for i=1,tonumber(ARGV[1]) do end'
            while time.monotonic() < stop:
                rounds += 1
                g, u = b'g%d' % rounds, b'u%d' % rounds
                everything = frame('MSET', *(word for name in many for word in (name, u)))
                # The far worker is held for up to a quarter of a millisecond: that long the group stays open.
                holder.sock.sendall(frame('EVAL', spin, 1, busy, rng.randrange(60000)))
                group.sock.sendall(frame('MSET', near, g, far, g))
                for reader in readers:
                    reader.sock.sendall(frame('MGET', last, far) * 2)
                unit.sock.sendall(everything)
                for reader in readers[::4]:
                    reader.sock.sendall(frame('MGET', last, far) * 4)
                # One read after the other's answer. Sent together they may be answered in any order.
                found = [[pairs.cmd('GET', far), pairs.cmd('GET', last)][::-1] for _ in range(4)]
                assert [conn.read() for conn in (holder, group, unit)] == [None, b'OK', b'OK']
                seen = [reader.read() for i, reader in enumerate(readers) for _ in range(2 if i % 4 else 6)]
                unit_first = c.cmd('GET', near) == g
                first += unit_first
                for x, y in seen + (found if strict else []):
                    if unit_first and y == g:
                        both += 1
                        if x != u: wrong.append((rounds, 'the group without the unit before it', str(x), str(y)))
                    if not unit_first and x == u and y != g and [x, y] in seen:
                        wrong.append((rounds, 'the unit without the group before it', str(x), str(y)))
        finally:
            for client in clients:
                client.sock.close()
    run.check(f'{label} between: whoever sees the later command sees the earlier one', [len(wrong), wrong[:3]], [0, []])
    run.check(f'{label} between: a unit went before an open group', first, lambda n: n > 5)
    if strict:
        run.check(f'{label} between: and others saw that group', both, lambda n: n > 5)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--seconds', type=float, default=5)
    p.add_argument('--legs', default='uring-0-16-0,epoll-0-1-0,uring-1-16-0,uring-0-16-1,uring-0-16-0-always,epoll-1-1-0-everysec,uring-0-1-0-no,uring-0-16-0-reorder,uring-0-16-0-atomic0',
                   help='engine-strict-databases-readlocal, then a sync policy of the log, reorder or atomic0; comma separated')
    p.add_argument('--extra', default='', help='more server options for every leg')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary)
    for leg in args.legs.split(','):
        engine, strict, databases, read_local, *more = leg.split('-')
        args.databases = int(databases)
        label = f'{engine}-strict{strict}-db{databases}-rl{read_local}' + ''.join('-' + m for m in more)
        extra = ['--net-io', engine, '--strict-order', strict, '--read-local', read_local, '--enable-debug-command', 'yes',
                 '--client-lb', '0', '--key-lb', '0', *args.extra.split()]
        log = more[0] if more and more[0] not in ('reorder', 'atomic0') else None
        if more and more[0] == 'reorder':
            extra += ['--reorder', '1']
        atomic = more != ['atomic0']  # without it others can see a part of an MSET, but its own connection cannot
        if not atomic:
            extra += ['--atomic', '0']
        if log:
            extra += ['--appendonly', 'yes', '--appendfsync', log]
        models = [Model(i) for i in range(8)]
        try:
            with Server(run, label, '1s', extra=extra) as server:
                directory = server.directory
                if atomic:
                    refused(run, label, server)
                watched(run, label, server)
                saved(run, label, server, args.seconds / 3)
                if atomic:
                    between(run, label, server, args.seconds / 3, strict == '1')
                pipelines(run, label, server, models, args.seconds, 'log' if log else 'save', atomic)
            if log:
                with Server(run, label + '-again', '1s', extra=extra, directory=directory) as server:
                    last_values(run, label, server, models)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed', False, True)
    failures = run.finish()
    print(f'units_live: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
