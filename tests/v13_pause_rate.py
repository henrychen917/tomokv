#!/usr/bin/env python3
"""What it costs a long read to go on in slices (docs/design/long-reads.md, "Alone").

usage: v13_pause_rate.py PORT [NAME...]     a server with one worker, started by the caller; flushed here

Nothing but long reads: N connections ask in a closed loop. The same read between MULTI and EXEC never
pauses, an atomic unit runs in one step; and it has as many round trips and a reply of the same size. So the
server is its own yardstick, on any machine and under any noise that lasts longer than a round: the rate of
the reads in slices against that of the same reads undivided, in rounds that alternate. And the other side of
it: a short command beside them waits for a part of what is queued, not for all of it.
"""
import os
import select
import socket
import statistics
import sys
import time

from v13_pause_diff import Conn, enc, info

LOADS = {
    # name: the read, connections, its smallest part of the undivided rate
    'bitcount-1': (('BITCOUNT', 'text:%d'), 1, 0.8),
    'bitcount-8': (('BITCOUNT', 'text:%d'), 8, 0.8),
    'bitcount-1024': (('BITCOUNT', 'text:%d'), 1024, 0.8),
    'lrange-8': (('LRANGE', 'list', '0', '-1'), 8, 0.8),
    'hgetall-8': (('HGETALL', 'hash'), 8, 0.8),
    'smembers-8': (('SMEMBERS', 'set'), 8, 0.8),
    'zrange-8': (('ZRANGE', 'zset', '0', '-1', 'WITHSCORES'), 8, 0.8),
}
TEXTS, TEXT, ROWS = 64, 1 << 20, 20000
bad = 0


def ok(cond, text):
    global bad
    bad += not cond
    print('%s %s' % ('ok  ' if cond else 'FAIL', text), flush=True)


def fill(c):
    c.cmd('FLUSHALL')
    body = os.urandom(TEXT)
    for i in range(TEXTS):
        c.cmd('SET', 'text:%d' % i, body)
    for j in range(0, ROWS, 1000):
        some = range(j, j + 1000)
        c.pipe([('RPUSH', 'list') + tuple('e%d' % i for i in some),
                ('SADD', 'set') + tuple('m%d' % i for i in some),
                ('HSET', 'hash') + tuple(x for i in some for x in ('f%d' % i, 'v%d' % i)),
                ('ZADD', 'zset') + tuple(x for i in some for x in (i, 'z%d' % i))])


class Load:
    """N connections in a closed loop, one read each: as it is, or as a unit of its own."""

    def __init__(self, port, read, conns):
        self.socks = [socket.create_connection(('127.0.0.1', port)) for _ in range(conns)]
        self.poll = select.poll()
        self.turn = 0
        self.read = read
        for s in self.socks:
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.poll.register(s, select.POLLIN)
        self.buf = bytearray(1 << 20)
        self.length = {}
        for undivided in (False, True):
            self.socks[0].sendall(self.ask(undivided))
            c = Conn(port)  # only its parser: the reply comes to the first of the load's own connections
            c.s.close()
            c.s = self.socks[0]
            self.length[undivided] = sum(len(c.raw()) for _ in range(3 if undivided else 1))

    def ask(self, undivided):
        self.turn += 1
        read = enc(*(x % (self.turn % TEXTS) if '%d' in x else x for x in self.read))
        return enc('MULTI') + read + enc('EXEC') if undivided else read

    def rate(self, undivided, seconds):
        """Reads per second. The replies are counted by their bytes."""
        want = self.length[undivided]
        left = {s.fileno(): (s, want) for s in self.socks}
        start = time.perf_counter()
        for s in self.socks:
            s.sendall(self.ask(undivided))
        done, open_ = 0, len(left)
        while open_:
            for fd, _ in self.poll.poll(1000):
                s, rest = left[fd]
                rest -= s.recv_into(self.buf, min(len(self.buf), rest))
                if not rest:
                    done += 1
                    rest = want
                    if time.perf_counter() - start < seconds:
                        s.sendall(self.ask(undivided))
                    else:
                        open_ -= 1
                left[fd] = (s, rest)
        return done / (time.perf_counter() - start)

    def close(self):
        for s in self.socks:
            s.close()


def alone(port, name, seconds, rounds):
    read, conns, least = LOADS[name]
    c = Conn(port)
    load = Load(port, read, conns)
    before = info(c, 'long_yield_commands')
    rates = []
    for i in range(rounds):
        order = (False, True) if i % 2 else (True, False)
        rates.append({undivided: load.rate(undivided, seconds) for undivided in order})
    load.close()
    paused = info(c, 'long_yield_commands') - before
    shares = [r[False] / r[True] for r in rates]
    share = statistics.median(shares)
    ok(share >= least and paused,
       '%-14s %7.0f/s in slices, %7.0f/s undivided: %.2f of it (rounds %s), %d paused' %
       (name, statistics.median(r[False] for r in rates), statistics.median(r[True] for r in rates), share,
        ' '.join('%.2f' % x for x in shares), paused))
    return statistics.median(r[True] for r in rates)


def beside(port, seconds):
    """64 long reads are always there. How long does a GET wait?"""
    pid = os.fork()
    if not pid:
        load = Load(port, LOADS['bitcount-8'][0], 64)
        load.rate(False, 3 * seconds)
        os._exit(0)
    c = Conn(port)
    undivided = 1 / alone_rate
    time.sleep(seconds)
    waits = []
    until = time.perf_counter() + seconds
    while time.perf_counter() < until:
        start = time.perf_counter()
        c.cmd('GET', 'small')
        waits.append(time.perf_counter() - start)
        time.sleep(0.0002)
    os.waitpid(pid, 0)
    waits.sort()
    queue = 64 * undivided
    ok(waits[len(waits) // 2] < queue / 8,
       'beside 64 long reads, %.0f us of work together, a GET takes %.0f us (median), %.0f us (99%%)' %
       (queue * 1e6, waits[len(waits) // 2] * 1e6, waits[len(waits) * 99 // 100] * 1e6))


def trimmed(port, n=400000, rounds=3):
    """A stream is trimmed to nothing while a range over it is paused. Its nodes change hands, and the range goes on in slices. (Once
    each entry was copied for the reader, and all of them came out in one piece: longer than the undivided range.)"""
    c = Conn(port)
    for read in (('XRANGE', 'stream', '-', '+'), ('XREVRANGE', 'stream', '+', '-')):
        waits, trims, right = [], [], True
        for _ in range(rounds):
            c.cmd('DEL', 'stream')
            for j in range(0, n, 1000):
                c.pipe([('XADD', 'stream', '%d-0' % (i + 1), 'f', 'v%d' % i) for i in range(j, j + 1000)])
            told, tell = os.pipe()
            pid = os.fork()
            if not pid:
                reader, writer = Conn(port), Conn(port)
                reader.pipe([('MULTI',), read, ('EXEC',)])
                os.write(tell, b'undivided')
                reader.s.sendall(enc(*read))
                time.sleep(0.003)
                start = time.perf_counter()
                writer.cmd('XTRIM', 'stream', 'MAXLEN', 0)
                took = time.perf_counter() - start
                os.write(tell, b'%d %d' % (took * 1e6, reader.raw().count(b'\r\nf\r\n')))
                os._exit(0)
            longest = []
            for _ in range(2):
                longest.append(0)
                while not select.select([told], [], [], 0.0002)[0]:
                    start = time.perf_counter()
                    c.cmd('GET', 'small')
                    longest[-1] = max(longest[-1], time.perf_counter() - start)
                said = os.read(told, 100)
            os.waitpid(pid, 0)
            os.close(told)
            os.close(tell)
            took, entries = map(int, said.split())
            right = right and entries == n
            waits.append((longest[1] / longest[0], longest[1], longest[0]))
            trims.append((took / 1e6 / longest[0], took / 1e3))
        (share, wait, whole), (part, trim) = statistics.median(waits), statistics.median(trims)
        ok(share < 1 / 4 and part < 1 / 4 and right,
           '%s of %d entries that are trimmed away meanwhile: a GET waits %.1f ms at the longest (undivided %.1f ms), the XTRIM takes '
           '%.1f ms' % (read[0], n, wait * 1e3, whole * 1e3, trim))


if __name__ == '__main__':
    port, names = int(sys.argv[1]), sys.argv[2:] or list(LOADS) + ['beside', 'trimmed']
    seconds, rounds = float(os.environ.get('SECONDS', '0.5')), int(os.environ.get('ROUNDS', '5'))
    first = Conn(port)
    fill(first)
    alone_rate = 0
    for name in names:
        if name == 'beside':
            if not alone_rate:
                alone_rate = alone(port, 'bitcount-8', seconds, rounds)
            beside(port, seconds)
        elif name == 'trimmed':
            trimmed(port)
        else:
            rate = alone(port, name, seconds, rounds)
            if name == 'bitcount-8':
                alone_rate = rate
    sys.exit(bad != 0)
