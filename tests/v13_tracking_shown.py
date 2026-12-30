#!/usr/bin/env python3
"""A client that caches is told of a change only when the next read finds it.

The default order acknowledges a write before the watermark has passed its ticket, so another connection can read the
old value for a moment longer. A client that was told in that moment read the old value again, kept it, and heard nothing
any more. So did a client that read the key for the first time after the announcement. DEBUG ATOMIC-COMMIT-DELAY holds
that moment open: an MSET on a worker of its own has drawn its ticket and not stored its decision, and each change below
comes behind it. An EXEC that reads the changed keys waits for the same worker, so the old values stay readable.

The second part needs no hook. A read at the end of a pipeline is registered long after its parse pass began. Its cut has
to be drawn after the registration. Otherwise a change announced in between is neither in the value nor announced to it.
A slow script in front of a read of another connection keeps the old value readable, and the cut of the pass in use.

At the end of each round every value that a client holds has to be the server's."""
import argparse
from contextlib import ExitStack
from pathlib import Path
import random
import select
import socket
import sys
import time

from _lib import encode
from rlhash_lane import boot

HOLD = .04
NOTHING = object()


def parse(buf, at):
    """One reply and where it ends; IndexError or ValueError if it is not complete yet."""
    end = buf.index(b'\r\n', at)
    kind, head = buf[at:at + 1], buf[at + 1:end]
    at = end + 2
    if kind in b'$=':
        size = int(head)
        if size < 0: return None, at
        if len(buf) < at + size + 2: raise IndexError
        return bytes(buf[at:at + size]), at + size + 2
    if kind in b'*>~%':
        size = int(head) * (2 if kind == b'%' else 1)
        if size < 0: return None, at
        items = []
        for _ in range(size):
            item, at = parse(buf, at)
            items.append(item)
        return (tuple(items) if kind == b'>' else items), at
    assert kind != b'-', head
    return (int(head) if kind == b':' else None if kind == b'_' else bytes(head)), at


class Client:
    def __init__(self, port, workers=None):
        """On one of these workers, if they are named."""
        refused = []
        while True:
            self.sock = socket.create_connection(('127.0.0.1', port))
            self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.buf, self.frames = bytearray(), []
            if workers is None or self.call('DEBUG', 'IO-THREAD') in workers: break
            refused.append(self.sock)
            assert len(refused) < 400, 'no connection on the wanted workers'
        for sock in refused: sock.close()

    def send(self, *commands):
        self.sock.sendall(b''.join(encode(*command) for command in commands))

    def feed(self):
        data = self.sock.recv(1 << 18)
        assert data, 'the server closed a connection'
        self.buf += data
        at = 0
        while at < len(self.buf):
            try: value, at = parse(self.buf, at)
            except (IndexError, ValueError): break
            self.frames.append(value)
        del self.buf[:at]

    def call(self, *command):
        """The reply. Pushes that come before it stay in `frames`."""
        self.send(command)
        while True:
            for i, frame in enumerate(self.frames):
                if not isinstance(frame, tuple): return self.frames.pop(i)
            self.feed()

    def pushes(self):
        got = [f for f in self.frames if isinstance(f, tuple)]
        self.frames = [f for f in self.frames if not isinstance(f, tuple)]
        return got


class Reader:
    """Caches what one kind of read returns, and reads again as soon as it is told."""
    LUA = "return redis.call(ARGV[1], KEYS[1])"
    KINDS = {'one key': lambda k, j, one, many: [(one, k)],
             'two keys': lambda k, j, one, many: [(many, k, j)],
             'EXEC': lambda k, j, one, many: [('MULTI',), (one, k), (many, k, j), ('EXEC',)],
             'script': lambda k, j, one, many: [('EVAL_RO', Reader.LUA, 1, k, one)],
             'BCAST': lambda k, j, one, many: [(many, k, j)]}

    def __init__(self, port, workers, kind, first):
        self.client, self.kind, self.first = Client(port, workers), kind, first
        self.client.call('HELLO', 3)
        assert self.client.call('CLIENT', 'TRACKING', 'ON', *(['BCAST'] if kind == 'BCAST' else [])) == b'OK'

    def begin(self, k, j, one, many):
        self.commands = self.KINDS[self.kind](k, j, one, many)
        self.key, self.held, self.owed, self.again = k.encode(), NOTHING, 0, False
        self.client.pushes()

    def read(self):
        self.client.send(*self.commands)
        self.owed, self.again = len(self.commands), False

    def step(self):
        """What has arrived. A value whose reply came before a push about its key is not kept."""
        self.client.feed()
        frames, self.client.frames = self.client.frames, []
        for frame in frames:
            if isinstance(frame, tuple):
                if frame[0] == b'invalidate' and (frame[1] is None or self.key in frame[1]): self.again = True
                continue
            self.owed -= 1
            if not self.owed: self.held = frame
        if self.again and not self.owed and self.held is not NOTHING: self.read()


STRING = ('GET', 'MGET')
LIST = ('LLEN', 'EXISTS')
SET2 = "redis.call('SET',KEYS[1],'new') redis.call('SET',KEYS[2],'new')"


def changes(k, j, s):
    """name, what is there before, the change, how it is read. s: a source key on another shard than k."""
    old = [('MSET', k, 'old', j, 'old', s, 'source')]
    yield 'SET', old, [('SET', k, 'new')], STRING
    yield 'SETNX', [('SET', j, 'old')], [('SETNX', k, 'new')], STRING
    yield 'APPEND', old, [('APPEND', k, 'x')], STRING
    yield 'DEL', old, [('DEL', k)], STRING
    yield 'DEL of two', old, [('DEL', k, j)], STRING
    yield 'MSET', old, [('MSET', k, 'new', j, 'new')], STRING
    yield 'MSETNX', [], [('MSETNX', k, 'new', j, 'new')], STRING
    yield 'RENAME', old, [('RENAME', s, k)], STRING
    yield 'COPY', old, [('COPY', s, k, 'REPLACE')], STRING
    yield 'EXEC of one key', old, [('MULTI',), ('SET', k, 'new'), ('EXEC',)], STRING
    yield 'EXEC of two keys', old, [('MULTI',), ('SET', k, 'new'), ('SET', j, 'new'), ('EXEC',)], STRING
    yield 'script', old, [('EVAL', "redis.call('SET',KEYS[1],'new')", 1, k)], STRING
    yield 'script of two keys', old, [('EVAL', SET2, 2, k, j)], STRING
    yield 'RPUSH', [('RPUSH', k, 'a')], [('RPUSH', k, 'b')], LIST
    yield 'RPUSH for a waiter', [], [('RPUSH', k, 'a', 'b', 'c')], LIST
    yield 'LMOVE', [('RPUSH', s, 'a', 'b')], [('LMOVE', s, k, 'LEFT', 'LEFT')], LIST
    yield 'BLMOVE', [('RPUSH', s, 'a', 'b')], [('BLMOVE', s, k, 'LEFT', 'LEFT', 1)], LIST
    yield 'SORT STORE', [('RPUSH', s, 1, 2)], [('SORT', s, 'STORE', k)], LIST
    yield 'FLUSHALL', old, [('FLUSHALL',)], STRING
    yield 'SWAPDB', old, [('SWAPDB', 0, 1)], STRING


def held_open(port, admin, label):
    """Each change behind a commit that is not decided yet."""
    names = [f'shown:{i}' for i in range(4000)]
    places = [tuple(p) for at in range(0, 4000, 500) for p in admin.call('DEBUG', 'SHARDS', *names[at:at + 500])]
    workers = sorted({worker for _, worker in places})
    assert len(workers) >= 3, 'three workers wanted'
    of = {w: [(n, sid) for n, (sid, worker) in zip(names, places) if worker == w] for w in workers}
    lead, other = of[workers[0]][0]
    group = [lead, next(name for name, sid in of[workers[0]] if sid != other)]
    free = set(workers[1:])
    committer, writer, waiter, keeper, control, plain = [Client(port, free) for _ in range(6)]
    readers = [Reader(port, free, kind, first) for kind in Reader.KINDS for first in (False, True)]
    bad = moments = 0
    try:
        for at in range(sum(1 for _ in changes('k', 'j', 's'))):
            k, sid = of[workers[1]].pop()
            s, other = next(place for place in of[workers[1]] if place[1] != sid)
            j = of[workers[2]].pop()[0]
            of[workers[1]].remove((s, other))
            name, before, change, (one, many) = list(changes(k, j, s))[at]
            admin.call('DEL', k, j, s)
            for command in before: admin.call(*command)
            if name == 'SWAPDB':
                other = Client(port)
                other.call('SELECT', 1)
                other.call('MSET', k, 'new', j, 'new')
            if name == 'RPUSH for a waiter':
                waiter.send(('BLPOP', k, 5))
                time.sleep(.01)
            for reader in readers:
                reader.begin(k, j, one, many)
                if not reader.first: reader.read()
                while reader.owed: reader.step()
            view = (many, k, j)
            old_view = plain.call(*view)
            control.call('DEBUG', 'ATOMIC-COMMIT-DELAY', int(HOLD * 1e6))
            committer.send(('MSET', group[0], 'x', group[1], 'x'))
            time.sleep(.004)
            control.call('DEBUG', 'ATOMIC-COMMIT-DELAY', 0)  # the change itself decides at once
            keeper.send(('MULTI',), ('EXISTS', k), ('EXISTS', j), ('EXISTS', s), ('EXISTS', lead), ('EXEC',))
            time.sleep(.002)
            began = time.monotonic()
            writer.send(*change)
            time.sleep(.005)
            behind = plain.call(*view) == old_view and time.monotonic() - began < HOLD / 2
            left, held, quiet = len(change), True, 0
            by = {r.client.sock.fileno(): r for r in readers}
            poll = select.poll()
            for fd in [*by, writer.sock.fileno(), committer.sock.fileno()]: poll.register(fd, select.POLLIN)
            while left or held or quiet < 2 or any(r.owed or r.held is NOTHING for r in readers):
                ready = poll.poll(5)
                quiet = 0 if ready else quiet + 1
                assert time.monotonic() - began < 20, f'{name}: no reply'
                for fd, _ in ready:
                    if fd in by: by[fd].step()
                    elif fd == writer.sock.fileno():
                        writer.feed()
                        left -= len(writer.frames)
                        writer.frames.clear()
                        if not left:
                            behind |= time.monotonic() - began > HOLD / 2
                            for reader in readers:
                                if reader.first: reader.read()
                    else:
                        committer.feed()
                        committer.frames.clear()
                        held = False
            if name == 'RPUSH for a waiter':
                while not waiter.frames: waiter.feed()
                waiter.frames.clear()
            while len(keeper.frames) < 6: keeper.feed()
            keeper.frames.clear()
            moments += behind
            for reader in readers:
                fresh = Client(port)
                fresh.call('HELLO', 3)
                fresh.send(*reader.commands)
                while len(fresh.frames) < len(reader.commands): fresh.feed()
                if fresh.frames[-1] != reader.held:
                    bad += 1
                    print(f"FAIL {label}: {name}, a client that reads with {reader.kind}"
                          f"{' for the first time after the reply' if reader.first else ''} keeps {reader.held},"
                          f" the server has {fresh.frames[-1]}")
                fresh.sock.close()
    finally:
        admin.call('DEBUG', 'ATOMIC-COMMIT-DELAY', 0)
    print(f"{'FAIL' if bad else 'ok  '} {label}: {at + 1} changes behind an open commit, {len(readers)} caching clients: "
          f"{bad} old values kept; {moments} changes took effect while the commit was open")
    return bad + (moments < 12 and label != 'strict')  # strict order replies behind the watermark, without the hook


def long_pass(port, admin, label, seconds):
    """The key of the last read of a pipeline changes while the commands in front of it are parsed."""
    reader = Client(port)
    here = reader.call('DEBUG', 'IO-THREAD')
    names = [f'late:{i}' for i in range(4000)]
    owners = [p[1] for at in range(0, 4000, 500) for p in admin.call('DEBUG', 'SHARDS', *names[at:at + 500])]
    keys = [n for n, w in zip(names, owners) if w != here]
    slow = next(n for n, w in zip(names, owners) if w != here and n != keys[0])
    busy = next(w for n, w in zip(names, owners) if n == slow)
    keys = [n for n, w in zip(names, owners) if w not in (here, busy)]
    holder, writer = Client(port, {here}), Client(port, set(owners) - {here, busy})
    reader.call('HELLO', 3)
    assert reader.call('CLIENT', 'TRACKING', 'ON') == b'OK'
    front = [('CONFIG', 'GET', '*')] * 30
    script = "local n = 0 for i = 1, tonumber(ARGV[1]) do n = n + i end return redis.call('EXISTS', KEYS[1])"
    dice = random.Random(5)
    rounds = bad = old = 0
    took = .003  # a pipeline, on average: the change comes at any moment of it
    end = time.monotonic() + seconds
    while time.monotonic() < end and len(keys) > 1:
        rounds += 1
        k, j = keys.pop(), keys.pop()
        writer.call('MSET', k, 'old', j, 'old')
        holder.send(('EVAL', script, 1, slow, 1500000), ('GET', slow))
        reader.send(*front, ('GET', k))
        sent = time.perf_counter()
        until = sent + dice.random() * took
        while time.perf_counter() < until: pass
        writer.call('MSET', k, 'new', j, 'new')
        replies, told = [], False
        while len(replies) <= len(front):
            while not reader.frames: reader.feed()
            frame = reader.frames.pop(0)
            if not isinstance(frame, tuple): replies.append(frame)
        took += (time.perf_counter() - sent - took) / 16
        old += replies[-1] == b'old'
        for pause in (0, .002, .2):  # the word can still be on its way
            time.sleep(pause)
            reader.call('PING')
            told |= bool(reader.pushes())
            if told or replies[-1] == b'new': break
        else:
            bad += 1
        while len(holder.frames) < 2: holder.feed()
        holder.frames.clear()
    print(f"{'FAIL' if bad else 'ok  '} {label}: {rounds} pipelines beside a write: {bad} old values kept; "
          f"{old} reads found the old value; {took * 1000:.1f} ms each")
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--binary', required=True)
    ap.add_argument('--port', type=int, required=True)
    ap.add_argument('--cores', required=True)
    ap.add_argument('--output', type=Path, required=True)
    ap.add_argument('--seconds', type=float, default=5, help='of the second part, per server')
    ap.add_argument('--modes', default='default,epoll,reorder,rl0,strict')
    args = ap.parse_args()
    bad = 0
    modes = {'default': {}, 'epoll': {'engine': 'epoll'}, 'reorder': {'reorder': 1}, 'rl0': {'read_local': 0},
             'strict': {'extra': ('--strict-order', '1')}}
    for mode in args.modes.split(','):
        with ExitStack() as stack:
            stack.enter_context(boot(args.binary, args.port, args.cores, args.output / mode,
                                     **{'engine': 'uring', **modes[mode]}))
            admin = Client(args.port)
            bad += held_open(args.port, admin, mode)
            bad += long_pass(args.port, admin, mode, args.seconds)
    return int(bool(bad))


if __name__ == '__main__':
    sys.exit(main())
