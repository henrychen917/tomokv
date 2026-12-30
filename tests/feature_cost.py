#!/usr/bin/env python3
"""What a feature that is switched on costs the commands that do not concern it.

Counts the user instructions of the server's threads (perf_event_open, no tool needed) for the same
pipelined load with a feature off and on. Instructions hardly depend on what else the machine does.
A limit bounds the price of the feature as a part of the plain command, so it holds for another
compiler or machine. Each limit lies between the values measured before and after the repair, which
the case names. The behavior that goes with a repair is tested next to its price."""
import argparse
import ctypes
import os
from pathlib import Path
import selectors
import socket
import struct
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server, is_error

libc = ctypes.CDLL(None, use_errno=True)


class Instructions:
    """User instructions of every thread of a process, from here to stop()."""
    def __init__(self, pid):
        self.fds = []
        # type HARDWARE, size, config INSTRUCTIONS; the flag word: exclude_kernel, exclude_hv.
        attr = struct.pack('IIQQQQQ', 0, 112, 1, 0, 0, 0, 1 << 5 | 1 << 6).ljust(112, b'\0')
        for tid in os.listdir(f'/proc/{pid}/task'):
            fd = libc.syscall(298, attr, int(tid), -1, -1, 0)
            if fd < 0:
                raise OSError(ctypes.get_errno(), 'perf_event_open (kernel.perf_event_paranoid <= 2 is needed)')
            self.fds.append(fd)

    def stop(self):
        total = 0
        for fd in self.fds:
            total += struct.unpack('Q', os.read(fd, 8))[0]
            os.close(fd)
        return total


def encode(*args):
    parts = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(parts) + b''.join(b'$%d\r\n%s\r\n' % (len(p), p) for p in parts)


def load(sockets, commands, repeat):
    """Every socket sends the commands `repeat` times and reads as many replies of equal length."""
    blob = memoryview(b''.join(commands) * 8)
    first = sockets[0]
    first.setblocking(True)
    first.sendall(commands[0])
    reply = len(first.recv(65536))
    want = reply * len(commands) * 8 * repeat
    state = {s: [0, repeat, want] for s in sockets}
    poll = selectors.DefaultSelector()
    for s in sockets:
        s.setblocking(False)
        poll.register(s, selectors.EVENT_READ | selectors.EVENT_WRITE)
    end = time.monotonic() + 60
    while state:
        assert time.monotonic() < end, 'load did not finish'
        for key, events in poll.select(1):
            s, st = key.fileobj, state[key.fileobj]
            if events & selectors.EVENT_WRITE:
                try:
                    st[0] += s.send(blob[st[0]:])
                except BlockingIOError:
                    pass
                if st[0] == len(blob):
                    st[0], st[1] = 0, st[1] - 1
                    if not st[1]: poll.modify(s, selectors.EVENT_READ)
            if events & selectors.EVENT_READ:
                data = s.recv(1 << 18)
                assert data, 'connection closed under load'
                st[2] -= len(data)
                assert st[2] >= 0, 'more reply bytes than expected'
                if not st[2]:
                    poll.unregister(s)
                    del state[s]
    return len(sockets) * len(commands) * 8 * repeat


class Bench:
    def __init__(self, server, setup=(), connections=16):
        self.server, self.sockets = server, []
        for _ in range(connections):
            s = socket.create_connection(('127.0.0.1', server.port))
            for line in setup:
                s.sendall(encode(*line))
                assert s.recv(65536)[:1] != b'-', line
            self.sockets.append(s)

    def cost(self, commands, repeat=40):
        load(self.sockets, commands, 2)
        count = Instructions(self.server.process.pid)
        n = load(self.sockets, commands, repeat)
        return count.stop() / n

    def close(self):
        for s in self.sockets: s.close()


def cost(server, commands, setup=()):
    bench = Bench(server, setup)
    try:
        return bench.cost(commands)
    finally:
        bench.close()


KEYS = [f'key:{i:06}' for i in range(64)]
GETS = [encode('GET', k) for k in KEYS]
SETS = [encode('SET', k, 'x' * 16) for k in KEYS]


def fill(server):
    with Resp(server.port) as c:
        for k in KEYS: assert c.cmd('SET', k, 'x' * 16) == b'OK'


def limit(run, label, plain, armed, most):
    part = armed / plain
    print(f'{label}: {plain:.0f} -> {armed:.0f} instructions per command, {part:.2f} times', flush=True)
    run.check(f'{label}: at most {most} times the plain command', part <= most, True)


# ---- cases ---------------------------------------------------------------------------------

def acl(run, label, server):
    """A user limited to a key pattern: the check of a command with keys at fixed places."""
    fill(server)
    plain = cost(server, GETS)
    with Resp(server.port) as c:
        assert c.cmd('ACL', 'SETUSER', 'app', 'on', '>pw', '+@all', '~key:*') == b'OK'
        limit(run, label + ' GET of a user with a key pattern', plain,
              cost(server, GETS, [('AUTH', 'app', 'pw')]), ACL_LIMIT)
        # The image a worker holds must not outlive the change: on every connection the first
        # command after the reply to SETUSER follows the new rules.
        users = [Resp(server.port) for _ in range(16)]
        for u in users: assert u.cmd('AUTH', 'app', 'pw') == b'OK'
        stale = 0
        for turn in range(50):
            c.cmd('ACL', 'SETUSER', 'app', 'resetkeys', '~key:*' if turn % 2 else '~other:*')
            for u in users:
                allowed = not is_error(u.cmd('GET', KEYS[0]), 'NOPERM')
                stale += allowed != bool(turn % 2)
        run.check(label + ': no check after SETUSER uses the old rules', stale, 0)
        assert c.cmd('ACL', 'DELUSER', 'app') == 1
        for u in users: u.__exit__(None, None, None)


def auth(run, label, server):
    """One AUTH with a very long password must not hold up the logins on other workers."""
    with Resp(server.port) as c:
        assert c.cmd('ACL', 'SETUSER', 'app', 'on', '>pw', '+@all', '~*') == b'OK'
        long_password = encode('AUTH', 'app', b'x' * (256 << 20))
        slow = socket.create_connection(('127.0.0.1', server.port))
        others = [Resp(server.port) for _ in range(32)]
        for o in others: assert o.cmd('AUTH', 'app', 'pw') == b'OK'
        done = threading.Event()

        def send():
            slow.sendall(long_password)
            slow.recv(100)
            done.set()
        sender = threading.Thread(target=send)
        sender.start()
        # The longest wait of the connection that waited least: with the digest under the lock of
        # all workers everybody waits for it, without only the connections of its own worker.
        worst = [0.0] * len(others)

        def login(i):
            while not done.is_set():
                t = time.monotonic()
                assert others[i].cmd('AUTH', 'app', 'pw') == b'OK'
                worst[i] = max(worst[i], time.monotonic() - t)
        threads = [threading.Thread(target=login, args=(i,)) for i in range(len(others))]
        for t in threads: t.start()
        for t in threads + [sender]: t.join()
        slow.close()
        least, most = min(worst), max(worst)
        print(f'{label}: longest wait for AUTH {least * 1e3:.0f} ms on the best connection, '
              f'{most * 1e3:.0f} ms on the worst', flush=True)
        run.check(label + ': the other workers log in meanwhile', least < most / 2, True)
        for o in others: o.__exit__(None, None, None)


class Caching(Resp):
    """A RESP3 connection with tracking. It drops a cached key when it is told to, as a client would."""
    def __init__(self, port, *options):
        super().__init__(port)
        self.told, self.cache = [], {}
        self.cmd('HELLO', 3)
        assert self.cmd('CLIENT', 'TRACKING', 'on', *options) == b'OK'

    def pushes(self):
        while self.file.peek(1)[:1] == b'>': self.push()

    def read(self):
        self.pushes()
        return super().read()

    def wait(self, done):
        """Take messages until done() or until none came for a second."""
        self.sock.settimeout(1)
        try:
            while not done():
                assert self.file.peek(1)[:1] == b'>'
                self.push()
        except TimeoutError:
            self.file = self.sock.makefile('rb')  # a file that timed out cannot be read again
        self.sock.settimeout(3)
        return done()

    def push(self):
        assert self.file.readline() == b'>2\r\n' and super().read() == b'invalidate'
        for key in super().read():
            self.told.append(key)
            self.cache.pop(key, None)


def track(run, label, server):
    """The receipt of a tracked read: its cost must follow the keys it reads, not the shards."""
    fill(server)
    gets = [encode('MGET', *(KEYS[(i + j) % 64] for j in range(8))) for i in range(64)]
    # With local reads on, a tracked read still goes to the owner of its keys: what it may cost is
    # measured by the plain read there (the first leg), and not by the cheaper read on the lane.
    plain = cost(server, gets)
    if label == 'default': run.owner_read = plain
    limit(run, label + ' MGET of 8 keys with tracking', getattr(run, 'owner_read', plain) if label == 'readlocal' else plain,
          cost(server, gets, [('HELLO', 3), ('CLIENT', 'TRACKING', 'on')]), TRACK_LIMIT)
    with Resp(server.port) as w, Caching(server.port) as c:
        # Overlapping reads of one key, one of them names it twice: one message for the first write
        # after them, none for the next.
        rounds = 200
        for turn in range(rounds):
            c.sock.sendall(encode('MGET', 'k', 'k') + encode('GET', 'k') + encode('EXISTS', 'k', 'k'))
            for _ in range(3): c.read()
            for _ in range(2): assert w.cmd('SET', 'k', turn) == b'OK'
            c.wait(lambda: len(c.told) > turn)
        c.wait(lambda: len(c.told) > rounds)
        run.check(label + ': one message for overlapping reads of one key', len(c.told), rounds)
        # Reads race with writes. Whatever the client keeps in the end is the last value.
        stale = 0
        for turn in range(50):
            def write():
                for i in range(200): assert w.cmd('SET', 'r', f'{turn}:{i}') == b'OK'
            writer = threading.Thread(target=write)
            writer.start()
            while writer.is_alive():
                c.sock.sendall(encode('GET', 'r') * 8)
                for _ in range(8): c.cache[b'r'] = c.read()
            last = b'%d:199' % turn
            stale += not c.wait(lambda: c.cache.get(b'r', last) == last)
        run.check(label + ': no old value stays in the cache of a client', stale, 0)


def bcast(run, label, server):
    """A write must not pay for the BCAST clients whose prefixes its key does not have."""
    fill(server)
    plain = cost(server, SETS)
    others = [Caching(server.port, 'BCAST', 'PREFIX', f'other:{i}:') for i in range(200)]
    limit(run, label + ' SET with 200 BCAST clients of other prefixes', plain, cost(server, SETS),
          BCAST_LIMIT)
    run.check(label + ': those clients are told nothing', sum(len(o.told) for o in others), 0)
    with Resp(server.port) as w:
        want = {'': [b'a:b:1', b'a:c', b'z'], 'a:': [b'a:b:1', b'a:c'], 'a:b': [b'a:b:1'], 'b': []}
        clients = [(p, Caching(server.port, 'BCAST', 'PREFIX', p)) for p in want for _ in range(3)]
        for left in (12, 11, 10):  # every time without the client that entered first
            for _, c in clients: c.told.clear()
            for key in ('a:b:1', 'a:c', 'z'): assert w.cmd('SET', key, 1) == b'OK'
            wrong = 0
            for p, c in clients[-left:]:
                c.wait(lambda: len(c.told) >= len(want[p]) and p != 'b')
                wrong += sorted(c.told) != want[p]
            run.check(f'{label}: each of {left} clients is told once of each key it asked for', wrong, 0)
            clients[len(clients) - left][1].__exit__(None, None, None)
        for _, c in clients[3:]: c.__exit__(None, None, None)
    for o in others: o.__exit__(None, None, None)


def subscriber(server, kind, *names):
    c = Resp(server.port)
    c.sock.sendall(encode(kind, *names))
    for _ in names: assert c.read()[0].endswith(b'subscribe')
    return c


def notify(run, label, server):
    """An event must cost what its own subscribers cost, not what any subscriber costs."""
    fill(server)
    plain = cost(server, SETS)
    with Resp(server.port) as w:
        assert w.cmd('CONFIG', 'SET', 'notify-keyspace-events', 'KEA') == b'OK'
        # The command after the reply to SUBSCRIBE is heard, whatever the channel's worker.
        lost = []
        for i in range(200):
            kind, name = [('SUBSCRIBE', f'__keyspace@0__:s{i}'), ('PSUBSCRIBE', f'__key*__:s{i}'),
                          ('PSUBSCRIBE', f'?_keyspace@0__:s{i}'), ('SUBSCRIBE', '__keyevent@0__:set')][i % 4]
            with subscriber(server, kind, name) as c:
                assert w.cmd('SET', f's{i}', 1) == b'OK'
                c.sock.settimeout(2)
                try: got = c.read()
                except TimeoutError: got = [b'nothing']
                if got[-2:] not in ([f'__keyspace@0__:s{i}'.encode(), b'set'],
                                    [b'__keyevent@0__:set', f's{i}'.encode()]):
                    lost.append((i, kind, name, got))
        run.check(label + ': the first write after each SUBSCRIBE is heard', lost[:4], [])
        # One subscriber of everything gets the events of one connection in the order of its writes.
        with subscriber(server, 'PSUBSCRIBE', '__key*@0__:*') as c:
            w.sock.sendall(b''.join(encode('SET', f'o{i}', 1) + encode('DEL', f'o{i}') for i in range(300)))
            for _ in range(600): w.read()
            got = [c.read()[-2:] for _ in range(1200)]
            want = [x for i in range(300) for e in ('set', 'del') for x in (
                [f'__keyspace@0__:o{i}'.encode(), e.encode()], [f'__keyevent@0__:{e}'.encode(), f'o{i}'.encode()])]
            run.check(label + ': 1200 events in the order of the writes', got == want, True)
        for name in ('news', '__keyevent@0__:expired'):
            with subscriber(server, 'SUBSCRIBE', name):
                limit(run, f'{label} SET with a subscriber of {name}', plain, cost(server, SETS),
                      NOTIFY_LIMIT)


def leave(run, label, server):
    """A connection that leaves pays for the channels it has, not for those of others."""
    def churn(n, end=lambda c: None):
        for i in range(n):
            with subscriber(server, 'SUBSCRIBE', f'mine:{i % 8}') as c: end(c)
        with Resp(server.port) as c:  # the last one is gone everywhere
            deadline = time.monotonic() + 5
            while c.cmd('PUBSUB', 'CHANNELS', 'mine:*') and time.monotonic() < deadline: pass

    def price():
        churn(50)
        count = Instructions(server.process.pid)
        churn(400)
        return count.stop() / 400
    few = price()
    with subscriber(server, 'SUBSCRIBE', *(f'other:{i}' for i in range(20000))) as others:
        many = price()
        part = many / few
        print(f'{label} connection that subscribes and closes: {few:.0f} -> {many:.0f} instructions '
              f'with 20000 channels of others, {part:.2f} times', flush=True)
        run.check(f'{label}: a close costs at most {LEAVE_LIMIT} times as much', part <= LEAVE_LIMIT, True)
        with Resp(server.port) as w:
            def reset(c):
                c.sock.sendall(encode('RESET'))
                assert c.read() == b'RESET' and w.cmd('PUBSUB', 'NUMSUB', 'mine:0', 'mine:1')[1::2] == [0, 0]
                assert c.cmd('PING') == b'PONG'
            for _ in range(50):
                with subscriber(server, 'SUBSCRIBE', 'mine:0', 'mine:1') as c: reset(c)
            # Closed while the subscriptions are on their way to several workers.
            for i in range(200):
                s = socket.create_connection(('127.0.0.1', server.port))
                s.sendall(encode('SUBSCRIBE', *(f'mine:{k}' for k in range(16))) + encode('PSUBSCRIBE', 'mine:p*')
                          + encode('SSUBSCRIBE', 'mine:shard'))
                s.close()
            deadline = time.monotonic() + 5
            left = 1
            while left and time.monotonic() < deadline:
                left = (len(w.cmd('PUBSUB', 'CHANNELS', 'mine:*')) + w.cmd('PUBSUB', 'NUMPAT')
                        + len(w.cmd('PUBSUB', 'SHARDCHANNELS')))
            run.check(label + ': nothing of the closed connections is left', left, 0)
            assert w.cmd('PUBLISH', 'other:77', 'x') == 1
            run.check(label + ': the others keep theirs', others.read()[-1], b'x')


ACL_LIMIT = 1.8  # 2.0 to 2.3 before, 1.4 to 1.6 after; strict order 1.7 and 1.3
TRACK_LIMIT = 1.65  # 1.86 to 1.94 before, 1.4 after; strict order 1.5 and 1.3
BCAST_LIMIT = 4  # 8.5 to 16 before, 2.0 to 3.5 after; strict order 4.2 and 1.5
NOTIFY_LIMIT = 3  # 3.8 to 4.0 before, 1.5 to 1.8 after; strict order 1.6 and 1.1, read-local 2.4 and 1.3
LEAVE_LIMIT = 2  # 5.6 to 6.2 before, 1.1 to 1.3 after
CASES = {'acl': acl, 'auth': auth, 'track': track, 'bcast': bcast,
         'notify': notify, 'leave': leave}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('case', choices=CASES)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default='default,strict,epoll,db1,readlocal')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    legs = {'default': [], 'strict': ['--strict-order', '1'], 'epoll': ['--net-io', 'epoll'],
            'db1': [], 'readlocal': ['--read-local', '1']}
    run = Run(args, args.binary)
    for leg in args.legs.split(','):
        args.databases = 1 if leg == 'db1' else 16
        try:
            with Server(run, f'{args.case}-{leg}', '1s', extra=legs[leg]) as server:
                CASES[args.case](run, leg, server)
        except Exception:
            traceback.print_exc()
            run.check(leg + ': completed', False, True)
    failures = run.finish()
    print(f'feature_cost {args.case}: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
