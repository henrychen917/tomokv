#!/usr/bin/env python3
"""--reorder 1: who waits for a long read that its owner holds back.

A connection keeps the order of commands that name the same key, and no other order. Every case is one
pipeline: a long read of a big list, then a command that names the list (or may touch any key), or one that
names other keys. The replies must be those of Redis 7.4, which runs a pipeline in order. The second half
looks from another connection: an MSET, a DEL or a script of other keys behind the long read takes effect while that read
still runs. With --reorder 1 the parser used to keep every command over several keys back until the
read was finished. Beside it GETs of the same worker keep the owner busy with short work, so that it holds."""
import argparse
import itertools
from pathlib import Path
import select
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server

N = 200000          # elements of the list that is read
SLOW = 1500000      # elements of the list whose read has to outlast a round trip many times


def frame(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args)


def pipeline(c, *commands):
    c.sock.sendall(b''.join(frame(*command) for command in commands))
    return [c.read() for _ in commands]


def fill(c, key, n):
    c.cmd('DEL', key)
    for at in range(0, n, 20000):
        pipeline(c, ('RPUSH', key, *['v'] * min(20000, n - at)))


class Shorts:
    """GETs of a few keys from other connections, so that the owners have short work beside the long."""
    def __init__(self, port, keys):
        self.stop, self.errors = threading.Event(), []
        self.threads = [threading.Thread(target=self.run, args=(port, key), daemon=True) for key in keys]
        for t in self.threads: t.start()

    def run(self, port, key):
        try:
            with Resp(port) as c:
                while not self.stop.is_set():
                    # The cases empty the database now and then.
                    if any(r not in (b'x', None) for r in pipeline(c, *[('GET', key)] * 8)): self.errors.append('reply')
        except Exception as error:
            if not self.stop.is_set(): self.errors.append(repr(error))

    def close(self):
        self.stop.set()
        for t in self.threads: t.join(5)


# (what the list looks like before, the command behind the long read). MARK is an element that the read looks for.
ADDS = {
    'RPUSH': ('RPUSH', 'big', 'MARK'),
    'LSET': ('LSET', 'big', '0', 'MARK'),
    'LMOVE from another shard': ('LMOVE', 'far', 'big', 'LEFT', 'RIGHT'),
    'SORT STORE into the list': ('SORT', 'marks', 'ALPHA', 'STORE', 'big'),
    'EVAL with the key': ('EVAL', "return redis.call('RPUSH', KEYS[1], 'MARK')", '1', 'big'),
    'EVAL with a second key': ('EVAL', "return redis.call('RPUSH', KEYS[2], 'MARK')", '2', 'near', 'big'),
}
REMOVES = {
    'RPOP': ('RPOP', 'big'),
    'DEL of two keys': ('DEL', 'near', 'big'),
    'UNLINK': ('UNLINK', 'big'),
    'MSET over the list': ('MSET', 'near', '1', 'big', '2'),
    'RENAME away': ('RENAME', 'big', 'gone'),
    'RENAME over the list': ('RENAME', 'marks', 'big'),
    'MOVE to another database': ('MOVE', 'big', '1'),
    'LMPOP of two keys': ('LMPOP', '2', 'none', 'big', 'RIGHT'),
    'FLUSHDB': ('FLUSHDB',),
}


def ordered(run, port, label, databases):
    """Replies of pipelines whose later command changes what the earlier read looks at."""
    rows = {}
    with Resp(port) as c:
        def reset(mark):
            c.cmd('FLUSHALL')
            fill(c, 'big', N)
            pipeline(c, ('RPUSH', 'far', 'MARK'), ('RPUSH', 'marks', 'MARK', 'MARK'), ('SET', 'near', '1'),
                     *[('SET', f'short{i}', 'x') for i in range(8)])
            if mark: c.cmd('RPUSH', 'big', 'MARK')
        reset(False)
        for _ in range(40): c.cmd('LPOS', 'big', 'none')  # its cost is learned
        for present, cases in ((False, ADDS), (True, REMOVES)):
            for name, command in cases.items():
                if databases == 1 and command[0] == 'MOVE': continue
                got = []
                for _ in range(2):
                    reset(present)
                    replies = pipeline(c, ('GET', 'short0'), ('LPOS', 'big', 'MARK'), command, ('GET', 'short1'),
                                       ('EXISTS', 'big', 'near'), ('LPOS', 'big', 'MARK'))
                    got.append(replies)
                rows[name] = got
                run.check(f'{label}: the read before {name} sees the list as it was',
                          [r[1] for r in got], [N if present else None] * 2)
                if not run.oracle:
                    run.check(f'{label}: Redis replies around {name}', got, run.reference.get(name))
        for body in (('MULTI',), ('RPUSH', 'big', 'MARK'), ('EXEC',)), (('WATCH', 'near'), ('MULTI',), ('DEL', 'big'), ('EXEC',)):
            reset(False)
            run.check(f'{label}: the read before a transaction', pipeline(c, ('LPOS', 'big', 'MARK'), *body)[0], None)
    return rows


# Behind a long read of `slow`. None of them names it.
OTHERS = {
    'SET': (('SET', 'seen', '1'),),
    'MSET over two keys': (('MSET', 'seen', '1', 'other', '2'),),
    'MGET, then MSET': (('MGET', 'near', 'other'), ('MSET', 'seen', '1', 'other', '2')),
    'EXISTS of three keys, then SET': (('EXISTS', 'near', 'other', 'far'), ('SET', 'seen', '1')),
    'EVAL with its key': (('EVAL', "return redis.call('SET', KEYS[1], '1')", '1', 'seen'),),
}


def elsewhere(c, avoid, names):
    """Keys on workers that do not own `avoid`, so that its long read cannot delay them by itself; two
    keys in a row on different workers if there are that many."""
    owner = c.cmd('DEBUG', 'SHARDS', avoid)[0][1]
    keys, last = {}, owner
    for name in names:
        tries = [f'{name}{i}' for i in range(256)]
        owners = [row[1] for row in c.cmd('DEBUG', 'SHARDS', *tries)]
        good = [k for k, o in zip(tries, owners) if o not in (owner, last)] or [k for k, o in zip(tries, owners) if o != owner]
        keys[name] = good[0]
        last = owners[tries.index(good[0])]
    return keys


def connections(port, avoid, n):
    """n connections of workers that do not own `avoid`: a worker in the middle of a long read receives nothing."""
    kept, spare = [], []
    while len(kept) < n:
        c = Resp(port)
        busy = c.cmd('DEBUG', 'IO-THREAD') == c.cmd('DEBUG', 'SHARDS', avoid)[0][1]
        (spare if busy else kept).append(c)
        assert len(spare) < 64, 'no connection on another worker'
    for c in spare: c.__exit__()
    return kept


def passes(run, port, label):
    """The later command is seen from another connection before the long read has answered."""
    c, other = connections(port, 'slow', 2)
    with c, other:
        fill(c, 'slow', SLOW)
        keys = elsewhere(c, 'slow', ('seen', 'other', 'near', 'far'))
        for name, commands in OTHERS.items():
            early = 0
            for _ in range(3):
                pipeline(other, *[('DEL', key) for key in keys.values()])
                c.sock.sendall(frame('LPOS', 'slow', 'none') + b''.join(
                    frame(*[keys.get(a, a) for a in command]) for command in commands))
                while other.cmd('GET', keys['seen']) is None: pass
                early += not select.select([c.sock], [], [], 0)[0]
                run.check(f'{label}: replies in the order sent around {name}', c.read(), None)
                for _ in commands: c.read()
            run.check(f'{label}: {name} of other keys does not wait for the long read', early, 3)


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
        legs = [()] if oracle else [(), ('--net-io', 'epoll'), ('--strict-order', '1'), ('--read-local', '1'),
                                    ('--databases', '1'), ('--atomic', '0')]
        for leg in legs:
            args.databases = 1 if '--databases' in leg else 16
            label = 'redis' if oracle else 'reorder ' + (' '.join(leg) or 'default')
            extra = [] if oracle else ['--reorder', '1', '--key-lb', '0', '--enable-debug-command', 'yes',
                                       *[a for a in leg if '--databases' not in leg]]
            try:
                with Server(run, label.replace(' ', '-'), '1s', extra=extra) as server:
                    shorts = None if oracle else Shorts(server.port, [f'short{i}' for i in range(8)])
                    rows = ordered(run, server.port, label, args.databases)
                    if oracle: reference = run.reference = rows
                    else: passes(run, server.port, label)
                    if shorts:
                        shorts.close()
                        run.check(label + ': short commands beside it', shorts.errors, [])
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'reorder_order: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
