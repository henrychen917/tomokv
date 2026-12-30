#!/usr/bin/env python3
"""New connections keep away from a worker only because of what lasts (docs/design/balancing.md, "Placement at connect").

A connection stays where it was placed, so one long command must not decide it: the worker that had run a
killed script once got no connection any more, for the life of the server.

  quiet  a server without load: one command of seconds on one worker, then 2,000 connections, at once and
         again some seconds later. Each time the workers' numbers are within one of each other.
  even   the same beside a load that is the same for all workers.
  hot    all load on one key: newcomers keep away from its worker. That load ends, and the next ones fill
         up what the worker has fewer, until the numbers are within one of each other again.

Numbers are those of all open connections, each one's worker as DEBUG IO-THREAD tells it. `client-lb` is off here,
so nothing moves them. The clients get CPUs of their own: on a worker's CPU a connection has a
home there, and the home rule may keep it (src/core/accept_place.h). If there are none, no worker is pinned."""
import argparse
from collections import Counter
import mmap
import os
from pathlib import Path
import resource
import select
import socket
import struct
import sys
import time
import traceback

import _lib
from authfix import Run, Server

SECONDS = 2.0
SPIN = 'local e=os.clock()+tonumber(ARGV[1]); while os.clock()<e do end; return 1'
CROWD = 2000


class Crowd:
    """All connections of the test, by worker."""

    def __init__(self, server, workers):
        self.port, self.workers, self.open = server.port, workers, []

    def more(self, n):
        """n new ones, one after the other. Returns them as (socket, worker)."""
        new, ask = [], _lib.encode('DEBUG', 'IO-THREAD')
        for _ in range(n):
            s = socket.create_connection(('127.0.0.1', self.port), timeout=10)
            s.sendall(ask)
            reply = b''
            while not reply.endswith(b'\r\n'):
                part = s.recv(64)
                assert part, 'the server closed a new connection'
                reply += part
            assert reply.startswith(b':'), reply
            new.append((s, int(reply[1:])))
        self.open += new
        return new

    def close(self, some):
        for s, _ in some:
            s.close()
        gone = {id(s) for s, _ in some}
        self.open = [x for x in self.open if id(x[0]) not in gone]

    def counts(self, some=None):
        by = Counter(w for _, w in (self.open if some is None else some))
        return [by[w] for w in range(self.workers)]


class Load:
    """Closed loops: every connection sends its next batch when it has the whole answer to the last one."""

    def __init__(self, conns, batch, answer, processes=4):
        self.batches = mmap.mmap(-1, 8 * processes)
        self.children = []
        for i in range(processes):
            pid = os.fork()
            if pid:
                self.children.append(pid)
                continue
            try:
                self.run(i, [s for s, _ in conns[i::processes]], batch, answer)
            finally:
                os._exit(0)

    def run(self, i, socks, batch, answer):
        poll, left, done = select.epoll(), {}, 0
        for s in socks:
            s.setblocking(True)
            poll.register(s.fileno(), select.EPOLLIN)
            left[s.fileno()] = [s, answer]
            s.sendall(batch)
        while True:
            for fd, _ in poll.poll():
                entry = left[fd]
                got = len(entry[0].recv(1 << 18))
                if not got: return
                entry[1] -= got
                if entry[1]: continue
                entry[1] = answer
                done += 1
                self.batches[8 * i:8 * i + 8] = struct.pack('q', done)
                entry[0].sendall(batch)

    def count(self):
        return sum(struct.unpack(f'{len(self.children)}q', self.batches[:]))

    def stop(self):
        for pid in self.children:
            os.kill(pid, 9)
        for pid in self.children:
            os.waitpid(pid, 0)
        self.children = []


def owners(admin):
    return {s.sid: s.owner for s in _lib.lbsignals(admin).shards}


def keys_by_shard(admin, shards):
    keys = {}
    for i in range(100000):
        key = f'place:{i:06}'
        keys.setdefault(_lib.shard_of(admin, key), key)
        if len(keys) == shards: return keys
    raise AssertionError('no key for some shard')


def long_command(run, label, port, key):
    """One command of seconds on the worker that has this key, from a connection of its own that ends after it."""
    c = _lib.Conn('127.0.0.1', port, timeout=60)
    began = time.monotonic()
    c.must('EVAL', SPIN, '1', key, SECONDS)
    took = time.monotonic() - began
    c.close()
    run.check(label + ': the command took its time', round(took, 2), lambda t: t >= SECONDS * .95)


def crowds(run, label, crowd, load):
    """2,000 connections at once, and 2,000 again after some seconds."""
    for when in ('at once', 'after 4 s'):
        if when != 'at once': time.sleep(4)
        before = load.count() if load else 0
        new = crowd.more(CROWD)
        if load:
            run.check(f'{label}, {when}: the load goes on', load.count() - before, lambda n: n > 0)
        counts = crowd.counts()
        print(f'{label}, {CROWD} connections {when}: {counts}', flush=True)
        run.check(f'{label}, {CROWD} connections {when}: within one of each other', counts, lambda v: max(v) - min(v) <= 1)
        crowd.close(new)


def case(run, server, label, kind):
    crowd = Crowd(server, len(os.sched_getaffinity(server.process.pid)))
    admin = _lib.Conn('127.0.0.1', server.port, timeout=30)
    crowd.open.append((admin, admin.must('DEBUG', 'IO-THREAD')))
    owner = owners(admin)
    assert len(set(owner.values())) == crowd.workers, ('a worker without a shard', owner)
    keys = keys_by_shard(admin, len(owner))
    for key in keys.values(): admin.must('SET', key, b'x' * 16)
    # Some from every worker's listener, with a few commands each: every worker has begun to count.
    for s, _ in crowd.more(96 if kind == 'quiet' else 16):
        for key in keys.values(): s.sendall(_lib.encode('GET', key))
    time.sleep(.5)
    if kind == 'quiet':
        long_command(run, label, server.port, keys[3])
        crowds(run, label, crowd, None)
        return
    if kind == 'even':
        batch = b''.join(_lib.encode('GET', key) for key in keys.values()) * 16
        load = Load(crowd.more(2 * crowd.workers), batch, 16 * len(keys) * len(b'$16\r\n' + b'x' * 16 + b'\r\n'))
        try:
            time.sleep(5)
            long_command(run, label, server.port, keys[3])
            crowds(run, label, crowd, load)
        finally:
            load.stop()
        return
    load = Load(crowd.more(4 * crowd.workers), _lib.encode('GET', keys[3]) * 256, 256 * len(b'$16\r\n' + b'x' * 16 + b'\r\n'))
    try:
        time.sleep(7)
        before = load.count()
        new = crowd.counts(crowd.more(400))
        hot = owners(admin)[3]
        others = [n for w, n in enumerate(new) if w != hot]
        run.check(label + ': the load goes on', load.count() - before, lambda n: n > 0)
        print(f'{label}, 400 connections: {new}, the key is on worker {hot}', flush=True)
        run.check(label + ': newcomers keep away from the worker of the hot key', (new[hot], others), lambda v: 4 * v[0] <= min(v[1]))
    finally:
        load.stop()
    time.sleep(1)
    crowd.more(CROWD)
    counts = crowd.counts()
    print(f'{label}, {CROWD} more after the load: {counts}', flush=True)
    run.check(f'{label}: after the load, within one of each other', counts, lambda v: max(v) - min(v) <= 1)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--load-cores', default=os.getenv('GATE_LOAD_CORES'))
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cases', default='quiet-uring,quiet-epoll,even-uring,hot-uring')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    server_cpus = cpu_set(args.cores)
    mine = cpu_set(args.load_cores) if args.load_cores else os.sched_getaffinity(0) - server_cpus
    apart = mine - server_cpus
    if apart: os.sched_setaffinity(0, apart)
    resource.setrlimit(resource.RLIMIT_NOFILE, (resource.getrlimit(resource.RLIMIT_NOFILE)[1],) * 2)
    run = Run(args, args.binary)
    for label in args.cases.split(','):
        kind, engine = label.split('-')
        try:
            with Server(run, label, '1s', extra=['--net-io', engine, '--client-lb', '0', '--enable-debug-command', 'yes'] +
                        ([] if apart else ['--no-pin'])) as server:
                case(run, server, label, kind)
                run.check(label + ': the server runs', server.process.poll(), None)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed', False, True)
    failures = run.finish()
    print(f'connect_place: {failures} failed checks', flush=True)
    return bool(failures)


def cpu_set(text):
    cpus = set()
    for part in text.split(','):
        first, _, last = part.partition('-')
        cpus.update(range(int(first), int(last or first) + 1))
    return cpus


if __name__ == '__main__':
    sys.exit(main())
