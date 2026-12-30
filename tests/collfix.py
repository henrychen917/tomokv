#!/usr/bin/env python3
"""Hashes, sets and lists cost what they change (pre-freeze audit, scope cmddata1).

Each case is one gate row. A case boots the server on both network engines, with relaxed and
strict order, with one and with sixteen databases, and where it applies with local reads. The
data checks compare with Redis 7.4; the shape checks compare two sizes, or two commands, on the
same boot in the same run, as medians of repeated turns, so a busy machine moves both sides alike.
No load generator and no throughput or latency figure: a shape check fails on a factor, and names
the two times it compared.

  hashload  a hash is loaded (RESTORE, COPY, EXEC, DEBUG RELOAD, restart from the append-only file)
            at a cost per field that does not grow with the hash, and one field of a compact hash
            is written with one walk over it. Data, order and form equal Redis's.
  hexpread  a hash with field deadlines read while writes are paused (the path that must leave
            lapsed fields in place) answers as the ordinary readers do: other clients are served
            while a long reply is produced, an impossible count is refused, one field costs one
            lookup, and every reader hides exactly the lapsed fields.
  tables    the table behind a set, a hash, a sorted set or the deadlines of a hash's fields grows
            in the turns of the writes that fill it and not in one of them, is finished by the
            server when writes stop halfway, and goes down again with its members. A scan that
            runs through all of this misses nothing.
  waiters   a push to a key at which thousands of clients wait costs the clients that it serves.
            They are served in the order they came, also after half of them have gone. Clients that
            wait at one key for different things (a list, a sorted set, two groups of a stream), moves
            and waits at several keys get what Redis gives them.
  pushes    an element pushed to a list costs the element, and not the pack of up to 8 KiB that it
            goes to: a list of a few small elements, one that fills a pack, one of many packs and
            the rotation of one list. Contents and forms equal Redis's.
  moves     an element moved between keys of two shards costs the element, and not the set or list,
            while other clients read many keys at once and so keep older versions readable. A
            transaction always finds it in one of the two keys. Nothing is lost.
"""
import argparse
import itertools
from pathlib import Path
import resource
import socket
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server


def encode(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args)


def pipeline(c, commands):
    """Send the commands in one write and return their replies."""
    c.sock.sendall(b''.join(encode(*x) for x in commands))
    return [c.read() for _ in commands]


def median(values):
    values = sorted(values)
    return values[len(values) // 2]


class Time(float):
    """A measured time that can be taken again."""
    again = None


def timed(c, commands, turns=15, expected=None):
    """Median time of one round trip of the given pipeline, in microseconds."""
    data = b''.join(encode(*x) for x in commands)

    def take():
        times = []
        for _ in range(turns):
            start = time.perf_counter()
            c.sock.sendall(data)
            if expected is None:
                for _ in commands: c.read()
            else:
                # Keep Python's per-element decoder out of short, known replies.
                reply = c.file.read(len(expected))
            times.append((time.perf_counter() - start) * 1e6)
            if expected is not None:
                assert reply == expected, (reply[:80], expected[:80])
        result = Time(median(times))
        result.again = take
        return result
    return take()


def shape(run, label, left, right, factor, again=0):
    """left may cost at most factor times right. again: how often both are measured once more before
    that is a failure, where the commands leave everything as it was. A cost that is there shows every
    time; what other tests do to the CPUs of this one for some milliseconds does not."""
    while left > right * factor and again:
        left, right, again = [x.again() if isinstance(x, Time) else x for x in (left, right)] + [again - 1]
    run.check('%s: %.1f us against %.1f us, allowed factor %g' % (label, left, right, factor),
              left <= right * factor, True)


def fields(n, width=12):
    out = []
    for i in range(n): out += ['f%04d' % i, ('v%04d' % i).ljust(width, '_')]
    return out


def pairs_of(reply):
    return sorted(zip(reply[0::2], reply[1::2]))


# ---- hashload ---------------------------------------------------------------------------------

HASH_SIZES = (1, 2, 16, 17, 64, 511, 512, 513, 1024)
FAR = 4102444800000  # a field deadline in 2100


def hash_reference(server):
    """Hashes of every form on Redis, with their DUMP payload and what a client reads from them."""
    with server.client() as c: return hash_rows(c)


def hash_rows(c):
    rows = {}
    def note(name, deadlines=()):
        rows[name] = dict(dump=c.cmd('DUMP', name), all=c.cmd('HGETALL', name), length=c.cmd('HLEN', name),
                          encoding=c.cmd('OBJECT', 'ENCODING', name),
                          times=c.cmd('HPEXPIRETIME', name, 'FIELDS', len(deadlines), *deadlines) if deadlines else None,
                          deadlines=list(deadlines))
    for n in HASH_SIZES:
        assert c.cmd('HSET', 'h%d' % n, *fields(n)) == n
        note('h%d' % n)
    assert c.cmd('HSET', 'wide', *fields(40), 'long', 'x' * 65) == 41
    note('wide')
    assert c.cmd('HSET', 'edge', *fields(40), 'long', 'x' * 64) == 41
    note('edge')
    for n in (3, 40, 600):
        name = 'ttl%d' % n
        assert c.cmd('HSET', name, *fields(n)) == n
        chosen = ['f%04d' % i for i in range(0, n, 3)]
        assert c.cmd('HPEXPIREAT', name, FAR, 'FIELDS', len(chosen), *chosen) == [1] * len(chosen)
        note(name, chosen + ['f0001'])
    return rows


def same_hash(run, label, c, key, row):
    """The hash under key reads as Redis's did. A compact hash keeps the order of its fields."""
    got = c.cmd('HGETALL', key)
    compact = row['encoding'].startswith(b'listpack')
    run.check(label + ': fields and values', got if compact else pairs_of(got),
              row['all'] if compact else pairs_of(row['all']))
    run.check(label + ': HLEN', c.cmd('HLEN', key), row['length'])
    run.check(label + ': form', c.cmd('OBJECT', 'ENCODING', key), row['encoding'])
    if row['deadlines']:
        run.check(label + ': field deadlines',
                  c.cmd('HPEXPIRETIME', key, 'FIELDS', len(row['deadlines']), *row['deadlines']), row['times'])


# One hash of 512 fields against eight of 64: the same work once if a field costs the same in both,
# and eight times as much if every field is looked for among those before it. In between, three.
LINEAR = 3


def last_field(run, label, c):
    """Price the extra 448 fields of a compact walk, cancelling the fixed cost of each verb."""
    ends = (('small', 'f0063'), ('large', 'f0511'))

    def growth(commands, replies):
        def measure():
            times = []
            for key, last in ends:
                batch = commands(key, last)
                repetitions = 400 // len(batch)
                times.append(timed(c, batch * repetitions, expected=replies * repetitions))
            delta = Time(times[1] - times[0])
            delta.again = measure
            return delta
        return measure()

    # Local HGET may use a hashed view. HPTTL always calls field_live ->
    # hash_ttl_field_exists -> hash_get on the owner, one compact lookup.
    walk = growth(lambda k, f: [('HPTTL', k, 'FIELDS', 1, f)], b'*1\r\n:-1\r\n')
    run.check(label + ': the owner lookup walks farther at 512 than at 64', walk, lambda t: t > 0)
    for verb, value in (('HSET', 'w' * 12), ('HSETNX', 'w')):
        write = growth(lambda k, f: [(verb, k, f, value)], b':0\r\n')
        shape(run, f'{label}: {verb} last field, extra cost from 64 to 512 against one lookup',
              write, walk, 2, again=4)
    for key, last in ends:
        assert c.cmd('HSET', key, last, '100000000000') == 0
    # Each pair starts and ends with the same value and the same encoded length.
    write = growth(lambda k, f: [('HINCRBY', k, f, x) for x in (1, -1)],
                   b':100000000001\r\n:100000000000\r\n')
    shape(run, label + ': HINCRBY last field, extra cost from 64 to 512 against one lookup',
          write, walk, 2, again=4)
    for key, last in ends:
        assert c.cmd('HSET', key, last, ('v' + last[1:]).ljust(12, '_')) == 0


def hashload(run, label, extra, reference):
    with Server(run, label, '1s', extra=list(extra) + ['--enable-debug-command', 'yes']) as server, \
            server.client() as c:
        c.sock.settimeout(60)
        # Data: every way a hash image is loaded gives what Redis holds.
        for name, row in reference.items():
            run.check(label + ': RESTORE ' + name, c.cmd('RESTORE', name, 0, row['dump']), b'OK')
            same_hash(run, label + ' RESTORE ' + name, c, name, row)
            run.check(label + ': COPY ' + name, c.cmd('COPY', name, name + ':copy'), 1)
            same_hash(run, label + ' COPY ' + name, c, name + ':copy', row)
            again = c.cmd('DUMP', name)
            run.check(label + ': RESTORE of its own DUMP ' + name, c.cmd('RESTORE', name + ':own', 0, again), b'OK')
            same_hash(run, label + ' own DUMP ' + name, c, name + ':own', row)
            # Two commands in a transaction: the hash is copied through its image first. The write
            # puts back the value a field without a deadline has, so the hash still reads the same.
            i = min(1, row['length'] - 1)
            replies = pipeline(c, [('MULTI',), ('HSET', name + ':own', 'f%04d' % i, ('v%04d' % i).ljust(12, '_')),
                                   ('HLEN', name + ':own'), ('EXEC',)])
            run.check(label + ': EXEC on ' + name, replies[3], [0, row['length']])
            same_hash(run, label + ' after EXEC ' + name, c, name + ':own', row)
        run.check(label + ': DEBUG RELOAD', c.cmd('DEBUG', 'RELOAD'), b'OK')
        for name, row in reference.items():
            for key in (name, name + ':copy', name + ':own'):
                same_hash(run, label + ' reloaded ' + key, c, key, row)
        run.check(label + ': FLUSHALL', c.cmd('FLUSHALL'), b'OK')

        # Shape: the cost of a field does not grow with the hash that is loaded. It grew from
        # 1.2 us to 4.7 us between 64 and 512 fields while every field was searched for in the
        # hash being built. Eight small hashes against one large one: the same fields, and the
        # round trip of the eight is not held against them.
        assert c.cmd('HSET', 'small', *fields(64)) == 64 and c.cmd('HSET', 'large', *fields(512)) == 512
        assert c.cmd('HSET', 'table', *fields(513)) == 513
        small, large, table = (c.cmd('DUMP', k) for k in ('small', 'large', 'table'))
        for turn in range(2):
            shape(run, label + ': RESTORE of 512 fields against 8 times 64',
                  timed(c, [('RESTORE', 'r', 0, large, 'REPLACE')]),
                  timed(c, [('RESTORE', 'r%d' % i, 0, small, 'REPLACE') for i in range(8)]), LINEAR, again=4)
            shape(run, label + ': COPY of 512 fields against 8 times 64',
                  timed(c, [('COPY', 'large', 'c', 'REPLACE')]),
                  timed(c, [('COPY', 'small', 'c%d' % i, 'REPLACE') for i in range(8)]), LINEAR, again=4)
            shape(run, label + ': EXEC with two commands on 512 fields against 8 times on 64',
                  timed(c, [('MULTI',), ('HSET', 'large', 'f0001', 'x' * 12), ('HGET', 'large', 'f0002'), ('EXEC',)]),
                  timed(c, [('MULTI',), ('HSET', 'small', 'f0001', 'x' * 12), ('HGET', 'small', 'f0002'), ('EXEC',)] * 8), LINEAR, again=4)
            # One field more than the compact form holds: a field table, built as one.
            shape(run, label + ': RESTORE of 513 fields against 512',
                  timed(c, [('RESTORE', 'r', 0, table, 'REPLACE')]),
                  timed(c, [('RESTORE', 'r', 0, large, 'REPLACE')]), 6, again=4)
            shape(run, label + ': HSET of 512 new fields against 8 times 64',
                  timed(c, [('DEL', 'n'), ('HSET', 'n', *fields(512))]),
                  timed(c, [x for i in range(8) for x in (('DEL', 'n%d' % i), ('HSET', 'n%d' % i, *fields(64)))]), LINEAR, again=4)
            last_field(run, label, c)

        # Shape of a reload: the same 100,000 fields as 200 hashes of 500 fields and as 2,000 hashes
        # of 50. SAVE is taken off DEBUG RELOAD, which saves and loads.
        loads = {}
        for count, size in ((2000, 50), (200, 500)):
            assert c.cmd('FLUSHALL') == b'OK'
            for first in range(0, count, 50):
                pipeline(c, [('HSET', 'k%d' % i, *fields(size)) for i in range(first, first + 50)])
            took = []
            for _ in range(5):  # the difference of two times, one of which a busy machine can stretch
                start = time.perf_counter(); assert c.cmd('SAVE') == b'OK'; save = time.perf_counter() - start
                start = time.perf_counter(); assert c.cmd('DEBUG', 'RELOAD') == b'OK'
                took.append(time.perf_counter() - start - save)
            loads[size] = sorted(took)[2] * 1e6
            run.check(label + ': reload of %d hashes of %d fields keeps them' % (count, size),
                      [c.cmd('DBSIZE'), c.cmd('HLEN', 'k7'), c.cmd('HGET', 'k7', 'f%04d' % (size - 1))],
                      [count, size, ('v%04d' % (size - 1)).ljust(12, '_').encode()])
        shape(run, label + ': reload of 200 hashes of 500 fields against 2,000 of 50', loads[500], loads[50], 3)


def hashload_restart(run, label, extra):
    """A restart replays the append-only file, and a logged write to a hash is the hash's whole
    image. 1,500 logged writes to a hash of 600 fields may take five times what they take on a
    hash of 120 fields, as the images are five times as long; the boot itself only lowers the
    factor. Loading by search made it eighteen (7.4 s to restart after 3,000 logged writes)."""
    took = {}
    for size in (120, 600):
        directory = run.path / (label + '-aof-%d' % size)
        directory.mkdir()
        args = list(extra) + ['--appendonly', 'yes', '--appendfsync', 'everysec']
        with Server(run, '%s-write-%d' % (label, size), '1s', extra=args, directory=directory) as server, \
                server.client() as c:
            c.sock.settimeout(60)
            assert c.cmd('HSET', 'h', *fields(size)) == size
            for first in range(0, 1500, 100):
                pipeline(c, [('HSET', 'h', 'f0001', 'w%06d_____' % i) for i in range(first, first + 100)])
        start = time.perf_counter()
        with Server(run, '%s-replay-%d' % (label, size), '1s', extra=args, directory=directory) as server, \
                server.client() as c:
            took[size] = (time.perf_counter() - start) * 1e6
            run.check(label + ': restart keeps a hash of %d fields' % size,
                      [c.cmd('HLEN', 'h'), c.cmd('HGET', 'h', 'f0001'), c.cmd('HGET', 'h', 'f%04d' % (size - 1))],
                      [size, b'w001499_____', ('v%04d' % (size - 1)).ljust(12, '_').encode()])
    shape(run, label + ': restart after 1,500 logged writes, hash of 600 fields against hash of 120',
          took[600], took[120], 5)


# ---- hexpread ---------------------------------------------------------------------------------

PROBE = r"""
import socket, sys, time
s = socket.create_connection(('127.0.0.1', int(sys.argv[1])), timeout=30)
s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
get = b'*2\r\n$3\r\nGET\r\n$5\r\nprobe\r\n'
print('READY', flush=True)
while True:
    started = time.time()
    s.sendall(get)
    data = b''
    while not data.endswith(b'\r\n'): data += s.recv(4096)
    print('%.6f %.6f' % (started, time.time()), flush=True)
    time.sleep(0.0002)
"""


class Probe:
    """A second client, in a process of its own, that reads one key over and over and notes when
    each read started and ended."""
    def __init__(self, port):
        import subprocess, threading
        self.rows = []
        self.process = subprocess.Popen([sys.executable, '-B', '-c', PROBE, str(port)], stdout=subprocess.PIPE, text=True)
        assert self.process.stdout.readline().strip() == 'READY'
        def read():
            for line in self.process.stdout:
                a, b = line.split()
                self.rows.append((float(a), float(b)))
        threading.Thread(target=read, daemon=True).start()

    def served(self, start, end):
        """Reads that started and ended inside the interval."""
        time.sleep(.05)
        return sum(1 for a, b in list(self.rows) if a >= start and b <= end)

    def close(self):
        self.process.kill()
        self.process.wait()


def long_reply(port, probe, command):
    """Send one command whose reply takes the server a while; count the probe reads served between
    the request and the first byte of the reply. Returns (served, first bytes, total bytes)."""
    import socket
    s = socket.create_connection(('127.0.0.1', port), timeout=60)
    time.sleep(.02)
    start = time.time()
    s.sendall(encode(*command))
    first = s.recv(64)
    end = time.time()
    total = len(first)
    s.settimeout(.3)
    try:
        while True:
            part = s.recv(1 << 20)
            if not part: break
            total += len(part)
    except (socket.timeout, TimeoutError):
        pass
    s.close()
    return probe.served(start, end), first, total


def parts(reply):
    """A whole-hash reply as a sorted list, for a table that moves its last row into a gap."""
    if not isinstance(reply, list): return reply
    flat = []
    for item in reply: flat += item if isinstance(item, list) else [item]
    return sorted(x for x in flat if isinstance(x, bytes)) + [len(flat)]


def hscan_all(c, key, *options):
    """A whole traversal: one call may end its page early, and says so with its cursor."""
    cursor, found = b'0', []
    for _ in range(100000):
        reply = c.cmd('HSCAN', key, cursor, *options)
        if not isinstance(reply, list): return reply
        cursor, page = reply
        found += page
        if cursor == b'0': return sorted(found) + [len(found)]
    return 'HSCAN did not finish'


def hexpread(run, label, extra, reference):
    with Server(run, label, '1s', extra=extra) as server, server.client() as c:
        c.sock.settimeout(60)
        assert c.cmd('SET', 'probe', 'x') == b'OK'
        # Every reader, lapsed fields held in place by the pause, against the same reader once the
        # pause is over and the lapsed fields are gone. A compact hash and a field table.
        for form, count in (('compact', 40), ('table', 700)):
            for lapsing in (0, 1, count // 3, count - 1, count):
                assert c.cmd('DEL', 'h') in (0, 1) and c.cmd('HSET', 'h', *fields(count)) == count
                names = ['f%04d' % i for i in range(count)]
                gone = [n for i, n in enumerate(names) if lapsing and i * lapsing // count != (i + 1) * lapsing // count]
                kept = [n for n in names if n not in gone]
                if kept: assert c.cmd('HPEXPIRE', 'h', 600000, 'FIELDS', len(kept), *kept) == [1] * len(kept)
                if gone: assert c.cmd('HPEXPIRE', 'h', 150, 'FIELDS', len(gone), *gone) == [1] * len(gone)
                assert c.cmd('CLIENT', 'PAUSE', 60000, 'WRITE') == b'OK'
                time.sleep(.25)
                readers = [('HLEN', 'h'), ('HGET', 'h', names[0]), ('HGET', 'h', names[-1]),
                           ('HMGET', 'h', names[0], 'nothing', names[-1]), ('HEXISTS', 'h', names[-1]),
                           ('HSTRLEN', 'h', names[-1]), ('HKEYS', 'h'), ('HVALS', 'h'), ('HGETALL', 'h'),
                           ('HRANDFIELD', 'h', count + 5), ('HRANDFIELD', 'h', count + 5, 'WITHVALUES'),
                           ('HRANDFIELD', 'h', 0), ('HSCAN', 'h', 0, 'BOGUS')]
                scans = [('COUNT', 7), ('COUNT', 100000), ('COUNT', 50, 'NOVALUES'), ('COUNT', 100000, 'MATCH', '*1')]
                def read_all():
                    return [parts(c.cmd(*r)) for r in readers] + [hscan_all(c, 'h', *o) for o in scans]
                readers_and_scans = readers + [('HSCAN', 'h', '...') + o for o in scans]
                paused = read_all()
                picks = [c.cmd('HRANDFIELD', 'h'), c.cmd('HRANDFIELD', 'h', -30), c.cmd('HRANDFIELD', 'h', max(1, len(kept) // 2))]
                what = '%s: %s hash of %d fields, %d lapsed during the pause' % (label, form, count, lapsing)
                if kept:
                    run.check(what + ': one pick is a live field', picks[0] in [k.encode() for k in kept], True)
                    run.check(what + ': 30 picks, all live', len(picks[1]) == 30 and set(picks[1]) <= {k.encode() for k in kept}, True)
                    run.check(what + ': different picks, all live',
                              len(set(picks[2])) == max(1, len(kept) // 2) and set(picks[2]) <= {k.encode() for k in kept}, True)
                else:
                    run.check(what + ': no pick from a hash with no live field', picks, [None, [], []])
                assert c.cmd('CLIENT', 'UNPAUSE') == b'OK'
                after = read_all()
                for reader, a, b in zip(readers_and_scans, paused, after):
                    run.check(what + ': ' + ' '.join(str(x) for x in reader), a, b)

        # A hash of 400,000 fields with one field deadline: its readers take the path that leaves
        # the hash as it stands while writes are paused.
        assert c.cmd('DEL', 'h') in (0, 1)
        for first in range(0, 400000, 2000):
            c.cmd('HSET', 'h', *[x for i in range(first, first + 2000) for x in ('f%07d' % i, 'v%07d' % i)])
        assert c.cmd('HEXPIRE', 'h', 100000, 'FIELDS', 1, 'f0000001') == [1]
        probe = Probe(server.port)
        try:
            impossible = c.cmd('HRANDFIELD', 'h', -9223372036854775807)
            assert c.cmd('CLIENT', 'PAUSE', 60000, 'WRITE') == b'OK'
            # Other clients are served while the reply is produced. One uninterrupted step, as it
            # was (11 ms and 274 ms), serves none of them.
            served, first, total = long_reply(server.port, probe, ('HGETALL', 'h'))
            run.check(label + ': HGETALL of 400,000 fields during the pause', (first[:9], total), (b'*800000\r\n', 11200009))
            run.check(label + ': other clients served during that HGETALL: %d' % served, served >= 3, True)
            served, first, total = long_reply(server.port, probe, ('HRANDFIELD', 'h', -2000000))
            run.check(label + ': HRANDFIELD with -2,000,000 during the pause', (first[:10], total), (b'*2000000\r\n', 28000010))
            run.check(label + ': other clients served during that HRANDFIELD: %d' % served, served >= 20, True)
            # A count no reply can hold is refused at once, as outside the pause. It ran until
            # memory ended and the owner served nobody: a server that does not answer within a
            # second is killed here, before it takes the machine's memory with it.
            with server.client() as big:
                big.sock.settimeout(1)
                try:
                    answer = big.cmd('HRANDFIELD', 'h', -9223372036854775807)
                except OSError:
                    server.process.kill()
                    answer = 'no reply within a second: the server was killed'
            run.check(label + ': HRANDFIELD with -2^63+1 during the pause', answer, impossible)
            assert c.cmd('CLIENT', 'UNPAUSE') == b'OK'
        finally:
            probe.close()

        # One field beside 50,000 field deadlines: a lookup, inside the pause as outside. It walked
        # every deadline of the hash first (116 us beside 100,000).
        for first in range(0, 50000, 1000):
            c.cmd('HEXPIRE', 'h', 100000, 'FIELDS', 1000, *['f%07d' % i for i in range(first, first + 1000)])
        for turn in range(2):
            outside = timed(c, [('HGET', 'h', 'f0000007')] * 300)
            assert c.cmd('CLIENT', 'PAUSE', 60000, 'WRITE') == b'OK'
            inside = timed(c, [('HGET', 'h', 'f0000007')] * 300)
            length = timed(c, [('HLEN', 'h')] * 300)
            assert c.cmd('CLIENT', 'UNPAUSE') == b'OK'
            shape(run, label + ': 300 HGET beside 50,000 field deadlines, inside the pause against outside', inside, outside, 3)
            shape(run, label + ': 300 HLEN beside 50,000 field deadlines, none due, inside the pause against HGET outside', length, outside, 3)


# ---- tables -----------------------------------------------------------------------------------

def member(i):
    return 'm%08d' % i


# How a member comes, how the members a..b go, how they are scanned (and the length of a scan's row).
TABLES = {
    'set': (lambda i: ('SADD', 'k', member(i)),
            lambda a, b: ('SREM', 'k', *map(member, range(a, b))), 'SSCAN', 1),
    'hash': (lambda i: ('HSET', 'k', member(i), 'v'),
             lambda a, b: ('HDEL', 'k', *map(member, range(a, b))), 'HSCAN', 2),
    'sorted set': (lambda i: ('ZADD', 'k', i, member(i)),
                   lambda a, b: ('ZREM', 'k', *map(member, range(a, b))), 'ZSCAN', 2),
    'field deadlines': (lambda i: ('HEXPIRE', 'k', 100000, 'FIELDS', 1, member(i)),
                        lambda a, b: ('HPERSIST', 'k', 'FIELDS', b - a, *map(member, range(a, b))), None, 0),
}
# A table of 131,072 slots takes 91,751 members at 70%. The next larger one is in place just after
# that, and holds a part of the members only.
HALFWAY = 92000


def grow(c, add, first, last, chunk=64):
    """Members first..last one command each; the slowest pipeline as a part of the whole time."""
    slowest = total = 0
    for i in range(first, last, chunk):
        data = b''.join(encode(*add(j)) for j in range(i, min(last, i + chunk)))
        start = time.perf_counter()
        c.sock.sendall(data)
        for _ in range(i, min(last, i + chunk)): c.read()
        spent = time.perf_counter() - start
        slowest, total = max(slowest, spent), total + spent
    return slowest / total


def tables(run, label, extra, reference):
    count = 200000
    with Server(run, label, '1s', extra=extra) as server, server.client() as c:
        for kind, (add, drop, scan, width) in TABLES.items():
            name = '%s: %s' % (label, kind)
            def start():
                assert c.cmd('FLUSHALL') == b'OK'
                if scan: return 0
                for b in range(0, count, 1000):
                    c.cmd('HSET', 'k', *[x for i in range(b, b + 1000) for x in (member(i), 'v')])
                return c.cmd('MEMORY', 'USAGE', 'k')
            # A change made in one step costs a tenth of all the time that the members took. Three
            # tries, since another process can cost one pipeline that much too.
            for _ in range(3):
                bare = start()
                share = grow(c, add, 0, HALFWAY)
                if share <= 0.03: break
            run.check('%s: the slowest 64 of %d writes took %.1f%% of all their time, at most 3%%'
                      % (name, HALFWAY, 100 * share), share <= 0.03, True)
            # Nobody writes. The table that is left behind goes nevertheless.
            halfway = c.cmd('MEMORY', 'USAGE', 'k')
            until = time.monotonic() + 20
            while c.cmd('MEMORY', 'USAGE', 'k') >= halfway and time.monotonic() < until: time.sleep(0.05)
            run.check('%s: %d members and no more writes, the old table is given back (%d bytes, then %d)'
                      % (name, HALFWAY, halfway, c.cmd('MEMORY', 'USAGE', 'k')),
                      c.cmd('MEMORY', 'USAGE', 'k') < halfway, True)
            # A scan from here to ten members and back up: the ten were there all the time.
            seen, cursor, pages, top = set(), b'0', 0, HALFWAY
            while scan:
                cursor, page = c.cmd(scan, 'k', cursor, 'COUNT', 1000)
                seen.update(page[::width])
                pages += 1
                if cursor == b'0' or pages > 100000: break
                if pages % 2 and top > 10:
                    low = max(10, top - 9000)
                    c.cmd(*drop(low, top))
                    top = low
                elif pages % 7 == 0 and top < count:
                    pipeline(c, [add(i) for i in range(top, top + 3000)])
                    top += 3000
            if scan:
                run.check(name + ': a scan through all changes ends and has the ten that stayed',
                          (cursor, sorted({member(i).encode() for i in range(10)} - seen)), (b'0', []))
            for low in range(10, top, 1000): c.cmd(*drop(low, min(top, low + 1000)))
            left = c.cmd('MEMORY', 'USAGE', 'k') - bare
            run.check('%s: ten members of %d are left and hold %d bytes, at most 1%% of %d'
                      % (name, HALFWAY, left, halfway - bare), left <= (halfway - bare) / 100, True)
            if not scan: continue
            cursor, pages, rows = b'0', 0, []
            while True:
                cursor, page = c.cmd(scan, 'k', cursor)
                rows += page[::width]
                pages += 1
                if cursor == b'0' or pages > 100: break
            run.check(name + ': ten members left are scanned in a few calls',
                      (sorted(set(rows)), pages <= 10), (sorted(member(i).encode() for i in range(10)), True))


# ---- waiters ----------------------------------------------------------------------------------

def blocked(c):
    text = c.cmd('INFO', 'clients').decode()
    return int(text.split('blocked_clients:')[1].split('\r\n')[0])


def until_blocked(c, count, seconds=20):
    until = time.monotonic() + seconds
    while blocked(c) != count:
        if time.monotonic() > until: raise RuntimeError('%d clients blocked, not %d' % (blocked(c), count))
        time.sleep(0.002)


def conversation(server):
    """Clients that wait side by side at one key, and what each of them reads in the end."""
    said = []
    with server.client() as c:
        waiting = []

        def wait(*command):
            before = blocked(c)
            client = server.client()
            client.sock.sendall(encode(*command))
            until_blocked(c, before + 1)
            waiting.append(client)
            return client

        def answer(*clients):
            for client in clients: said.append(client.read())
            said.append(blocked(c))

        # A list and a sorted set at one name.
        z, a, b = wait('BZPOPMIN', 'k', 0), wait('BLPOP', 'k', 0), wait('BRPOP', 'k', 0)
        said.append(c.cmd('RPUSH', 'k', 'x'))
        answer(a)
        said.append(c.cmd('ZADD', 'k', 1, 'm'))
        answer(z)
        said.append(c.cmd('RPUSH', 'k', 'y', 'z'))
        answer(b)
        said.append(c.cmd('DEL', 'k'))
        # Two groups and a reader of one stream.
        for group in ('g1', 'g2'): said.append(c.cmd('XGROUP', 'CREATE', 's', group, '$', 'MKSTREAM'))
        g1, g1b = (wait('XREADGROUP', 'GROUP', 'g1', who, 'COUNT', 1, 'BLOCK', 0, 'STREAMS', 's', '>') for who in 'ab')
        r = wait('XREAD', 'BLOCK', 0, 'STREAMS', 's', '$')
        g2 = wait('XREADGROUP', 'GROUP', 'g2', 'c', 'BLOCK', 0, 'STREAMS', 's', '>')
        said.append(c.cmd('XADD', 's', '1-1', 'f', 'v'))
        answer(g1, r, g2)
        said.append(c.cmd('XADD', 's', '2-1', 'f', 'w'))
        answer(g1b)
        late = [wait('XREADGROUP', 'GROUP', group, 'd', 'BLOCK', 0, 'STREAMS', 's', '>') for group in ('g1', 'g1')]
        said.append(c.cmd('XGROUP', 'DESTROY', 's', 'g1'))
        answer(*late)
        # A move that is refused at its destination leaves its element to the next client.
        said.append(c.cmd('SET', 'text', 'no list'))
        m, n = wait('BLMOVE', 'q', 'text', 'LEFT', 'RIGHT', 0), wait('BLPOP', 'q', 0)
        said.append(c.cmd('RPUSH', 'q', 'e'))
        answer(m, n)
        # A client that waited at two keys has gone from both.
        two, one = wait('BLPOP', 'a', 'b', 0), wait('BLPOP', 'b', 0)
        said.append(c.cmd('RPUSH', 'a', 1))
        answer(two)
        said.append(c.cmd('RPUSH', 'b', 2))
        answer(one)
        # One is told to stop, one is closed; the two around them are served in order.
        four = []
        for _ in range(4):
            client = server.client()
            name = client.cmd('CLIENT', 'ID')
            before = blocked(c)
            client.sock.sendall(encode('BLPOP', 'q', 0))
            until_blocked(c, before + 1)
            four.append((client, name))
        said.append(c.cmd('CLIENT', 'UNBLOCK', four[1][1], 'ERROR'))
        answer(four[1][0])
        four[2][0].sock.shutdown(socket.SHUT_RDWR)
        until_blocked(c, 2)
        said.append(c.cmd('RPUSH', 'q', 1, 2, 3))
        answer(four[0][0], four[3][0])
        said.append(c.cmd('LRANGE', 'q', 0, -1))
        # A key that comes back by another name.
        x, y = wait('BLPOP', 'there', 0), wait('BLPOP', 'there', 0)
        said += [c.cmd('RPUSH', 'here', 1), c.cmd('RENAME', 'here', 'there')]
        answer(x)
        said.append(pipeline(c, [('MULTI',), ('RPUSH', 'there', 2), ('RPUSH', 'there', 3), ('EXEC',)]))
        answer(y)
        said.append(c.cmd('LRANGE', 'there', 0, -1))
        for client in waiting + [client for client, _ in four]: client.__exit__()
    return said


def waiters(run, label, extra, reference):
    count = 4000
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))
    with Server(run, label, '1s', extra=list(extra) + ['--maxclients', str(2 * count)]) as server:
        run.check(label + ': clients that wait side by side read what they read from Redis', conversation(server), reference)
        with server.client() as c:
            def crowd(command='BLPOP'):
                clients = []
                for _ in range(count):
                    clients.append(socket.create_connection(('127.0.0.1', server.port), timeout=20))
                    clients[-1].sendall(encode(command, 'q', 0))
                    # The order in which they wait is the order in which the server read them.
                    if len(clients) % 50 == 0: until_blocked(c, len(clients))
                return clients

            def cost(numbers, after=[]):
                """What the server spends on a push to their key, and on one to a key nobody waits
                at, by its own slow log. The time until the reply would show the walk over all
                blocked connections too, whatever they wait for."""
                c.cmd('SLOWLOG', 'RESET')
                for i in numbers:
                    pipeline(c, [('RPUSH', 'q', i), ('RPUSH', 'p', i), ('DEL', 'p')] + after)
                spent = {b'q': 0, b'p': 0}
                for row in c.cmd('SLOWLOG', 'GET', 4 * len(numbers)):
                    if row[3][0] == b'RPUSH': spent[row[3][1]] += row[2]
                return spent[b'q'] / len(numbers), spent[b'p'] / len(numbers) + 1

            def read_all(clients):
                got = []
                for client in clients:
                    text = b''
                    while text.count(b'\r\n') < 5:
                        part = client.recv(100)
                        if not part: break
                        text += part
                    got.append(int(text.split(b'\r\n')[4]) if text.count(b'\r\n') >= 5 else text)
                    client.close()
                return got

            c.cmd('FLUSHALL')
            c.cmd('CONFIG', 'SET', 'slowlog-max-len', 1000, 'slowlog-log-slower-than', 0)
            name = '%s: a push to the key at which %d clients wait against one beside it' % (label, count)
            # A list element is nothing for them: the push asks one and goes on.
            clients = crowd('BZPOPMIN')
            shape(run, name + ', which has nothing for them', *cost(range(200), [('DEL', 'q')]), 4)
            for client in clients: client.close()
            until_blocked(c, 0)
            # Here it serves one of them.
            clients = crowd()
            shape(run, name, *cost(range(200)), 10)
            c.cmd('CONFIG', 'SET', 'slowlog-log-slower-than', -1)
            pipeline(c, [('RPUSH', 'q', i) for i in range(200, count)])
            # Fifty at a time stood in any order among themselves; nobody was served twice or not at all.
            got = read_all(clients)
            run.check(label + ': every client got one element, in the order they came',
                      (sorted(got) == list(range(count)), max(abs(x - i) for i, x in enumerate(got)) < 50), (True, True))
            clients = crowd()
            for client in clients[::2]: client.close()
            until_blocked(c, count // 2)
            pipeline(c, [('RPUSH', 'q', i) for i in range(count // 2)])
            got = read_all(clients[1::2])
            run.check(label + ': those who stayed got one element each, in the order they came',
                      (sorted(got) == list(range(count // 2)), max(abs(x - i) for i, x in enumerate(got)) < 50), (True, True))
            run.check(label + ': nobody waits and nothing is left', (blocked(c), c.cmd('EXISTS', 'q')), (0, 0))
    resource.setrlimit(resource.RLIMIT_NOFILE, (soft, hard))


# ---- pushes -----------------------------------------------------------------------------------

def list_script():
    """Commands over lists of every form. A fixed sequence, so that both servers get the same."""
    state = 12345
    def below(n):
        nonlocal state
        state = (state * 1103515245 + 12345) & 0x7fffffff
        return (state >> 8) % n
    for name, small, large in (('tiny', 6, 0), ('packed', 60, 0), ('nodes', 300, 0), ('mixed', 200, 9000)):
        for step in range(260):
            left = below(2)
            if below(10) < (8 if step % 130 < 90 else 2):
                texts = [chr(97 + below(26)) * (below(large) if large and not below(30) else below(small)) for _ in range(1 + below(4))]
                yield ('LPUSH' if left else 'RPUSH', name) + tuple(texts)
            elif below(3):
                yield 'LPOP' if left else 'RPOP', name
            else:
                yield 'LMOVE', name, name, 'LEFT' if left else 'RIGHT', 'RIGHT' if left else 'LEFT'
            if step % 20 == 0: yield 'LLEN', name
            if step % 65 == 0: yield 'LRANGE', name, 0, -1
        yield 'LRANGE', name, 0, -1
        yield 'OBJECT', 'ENCODING', name


def list_replies(server):
    with server.client() as c: return pipeline(c, list(list_script()))


def pushes(run, label, extra, reference):
    with Server(run, label, '1s', extra=extra) as server, server.client() as c:
        run.check(label + ': pushes, pops and rotations answer as on Redis', list_replies(server), reference)
        # Packs of 64 KiB, the largest that Redis's setting allows, show a copy best.
        element = 'e' * 180
        c.cmd('FLUSHALL')
        assert c.cmd('CONFIG', 'SET', 'list-max-listpack-size', -5) == b'OK'
        c.cmd('RPUSH', 'few', *['x' * 60] * 4)      # a pack too, but a short one
        c.cmd('RPUSH', 'pack', *[element] * 340)    # 61 KB
        c.cmd('RPUSH', 'nodes', *[element] * 2000)
        for _ in range(3): c.cmd('RPOP', 'nodes')   # so that its outer nodes have room
        c.cmd('LTRIM', 'nodes', 3, -1)
        few = timed(c, [('RPUSH', 'few', 'v'), ('RPOP', 'few')] * 200, 31)
        for key in ('pack', 'nodes'):
            for push, pop in (('RPUSH', 'RPOP'), ('LPUSH', 'LPOP')):
                shape(run, '%s: 200 %s and %s on %s against a list of 4 elements' % (label, push, pop, key),
                      timed(c, [(push, key, 'v'), (pop, key)] * 200, 31), few, 2.5, again=4)


# ---- moves ------------------------------------------------------------------------------------

def moves(run, label, extra, reference):
    with Server(run, label, '1s', extra=list(extra) + ['--enable-debug-command', 'yes']) as server, server.client() as c:
        shard = lambda key: c.cmd('DEBUG', 'SHARD', key)
        here = 'here'
        there = next(key for key in ('there%d' % i for i in range(1000)) if shard(key) != shard(here))
        stop, wrong, looked = threading.Event(), [], [0]

        def read_many(seed):
            keys = ['k%d' % (100 * seed + i) for i in range(64)]
            with server.client() as r:
                while not stop.is_set(): pipeline(r, [('MGET', *keys)] * 16)

        def look(count, total):
            with server.client() as r:
                while not stop.is_set():
                    a, b = pipeline(r, [('MULTI',), (count, here), (count, there), ('EXEC',)])[3]
                    looked[0] += 1
                    if a + b != total: wrong.append((a, b))

        for kind, count, add, pair in (
                ('set', 'SCARD', lambda key, items: ('SADD', key, *items), lambda i: [('SMOVE', here, there, 'token%d' % i), ('SMOVE', there, here, 'token%d' % i)]),
                ('list', 'LLEN', lambda key, items: ('RPUSH', key, *items), lambda i: [('LMOVE', here, there, 'LEFT', 'RIGHT'), ('LMOVE', there, here, 'RIGHT', 'LEFT')])):
            took = {}
            for size in (1000, 100000):
                assert c.cmd('FLUSHALL') == b'OK'
                for key in (here, there):
                    pipeline(c, [add(key, ['%s-%030d' % (key, j) for j in range(i, i + 500)]) for i in range(0, size, 500)])
                c.cmd(*add(here, ['token%d' % i for i in range(8)]))
                stop.clear()
                others = [threading.Thread(target=read_many, args=(i,)) for i in range(3)] + [
                    threading.Thread(target=look, args=(count, 2 * size + 8))]
                for thread in others: thread.start()
                try:
                    took[size] = timed(c, [command for i in range(8) for command in pair(i)], 9)
                finally:
                    stop.set()
                    for thread in others: thread.join()
                run.check('%s: %s of %d: nothing is lost' % (label, kind, size),
                          (c.cmd(count, here), c.cmd(count, there)), (size + 8, size))
            shape(run, '%s: eight elements moved to another shard and back, %ss of 100,000 against 1,000' % (label, kind),
                  took[100000], took[1000], 8)
        run.check('%s: %d transactions found every element once' % (label, looked[0]), (wrong[:3], looked[0] > 0), ([], True))


CASES = {'hashload': (hash_reference, hashload), 'hexpread': (None, hexpread), 'tables': (None, tables),
         'waiters': (conversation, waiters), 'pushes': (list_replies, pushes), 'moves': (None, moves)}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--case', required=True, choices=sorted(CASES))
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    make_reference, probe = CASES[args.case]
    failures = 0
    reference = None
    if make_reference:
        run = Run(args, args.oracle, True)
        try:
            with Server(run, 'redis', 'redis') as server:
                reference = make_reference(server)
        except Exception:
            traceback.print_exc()
            run.check('redis: reference taken', False, True)
        failures += run.finish()
    run = Run(args, args.binary)
    legs = [(engine, strict, databases, 0) for engine, strict, databases in
            itertools.product(('uring', 'epoll'), (0, 1), (1, 16))] + [('uring', 0, 16, 1), ('uring', 1, 1, 1)]
    for engine, strict, databases, local in legs:
        args.databases = databases
        label = f'{engine}-strict{strict}-db{databases}' + ('-rl' if local else '')
        extra = ['--net-io', engine, '--strict-order', str(strict)] + (['--read-local', '1'] if local else [])
        try:
            if reference is None and make_reference: raise RuntimeError('no reference')
            probe(run, label, extra, reference)
            if args.case == 'hashload' and (engine, databases, local) == ('uring', 16, 0):
                hashload_restart(run, label, extra)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed every step', False, True)
    failures += run.finish()
    print(f'collfix {args.case}: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
