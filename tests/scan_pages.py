#!/usr/bin/env python3
"""A collection page is a version, a full walk is a sequence of cursors.

The eight other connections read the very same key. Count their full waits
for requests sent before the first page byte. --before also walks the old
64-slice pages until the same 200,000 elements have been examined. Report
the first page separately. --instructions counts only retired server
instructions, separately from the functional checks.
"""
import argparse
import contextlib
from pathlib import Path
import select
import socket
import statistics
import struct
import time

from authfix import Resp, Run, Server
from feature_cost import Instructions, encode
from v13_pause_diff import info

SCANS = {
    'HSCAN': ('HSET', 'HDEL', 'HLEN'),
    'SSCAN': ('SADD', 'SREM', 'SCARD'),
    'ZSCAN': ('ZADD', 'ZREM', 'ZCARD'),
}
LARGE = 200_000


def change(c, scan, first, end, remove=False):
    for base in range(first, end, 1000):
        ids = range(base, min(end, base + 1000))
        if remove or scan == 'SSCAN':
            words = (f'f{i}' for i in ids)
        elif scan == 'ZSCAN':
            words = (w for i in ids for w in (i, f'f{i}'))
        else:
            words = (w for i in ids for w in (f'f{i}', i))
        n = c.cmd(SCANS[scan][int(remove)], scan, *words)
        assert n == len(ids), (scan, base, remove, n)


def load(c, scan, size):
    assert c.cmd('DEL', scan) in (0, 1)
    change(c, scan, 0, size)


def decode(scan, reply, names=False):
    assert isinstance(reply, list) and len(reply) == 2, (scan, str(reply)[:100])
    cursor, rows = reply
    if scan != 'SSCAN' and not names:
        assert len(rows) % 2 == 0
        for i in range(0, len(rows), 2):
            assert rows[i][1:] == rows[i + 1], (scan, rows[i:i + 2])
        rows = rows[::2]
    return cursor, rows


def whole(scan, reply, n, names=False):
    _, rows = decode(scan, reply, names)
    assert len(rows) == n, (scan, 'COUNT', n, 'returned', len(rows))
    assert set(rows) == {b'f%d' % i for i in range(n)}, (scan, 'wrong page', n)


# Linux's SO_TIMESTAMPNS ABI on 64-bit hosts. The kernel dates the packet
# when it arrives, so a descheduled Python reader does not extend a wait.
STAMP = getattr(socket, 'SO_TIMESTAMPNS', 35)
TIMESPEC = struct.Struct('@ll')


def received(peer, size, flags=0):
    data, ancillary, _, _ = peer.recvmsg(size, socket.CMSG_SPACE(TIMESPEC.size), flags)
    for level, kind, value in ancillary:
        if level == socket.SOL_SOCKET and kind == STAMP:
            sec, ns = TIMESPEC.unpack(value)
            return data, sec * 10**9 + ns
    # Some loopback TCP packets carry no ancillary stamp. Time the read
    # itself then, which includes any delay before this process ran again.
    assert data
    return data, time.time_ns()


def beside(c, port, scan, n, baseline):
    """Count the full wait of every request sent before the page's first byte."""
    request = encode(SCANS[scan][2], scan)
    answer = b':%d\r\n' % n
    with contextlib.ExitStack() as pool:
        peers = [pool.enter_context(Resp(port)).sock for _ in range(8)]
        for peer in peers + [c.sock]:
            peer.setsockopt(socket.SOL_SOCKET, STAMP, 1)

        def turn():
            waits = []
            for peer in peers:
                waits.append(time.time_ns())
                peer.sendall(request)
            for i, peer in enumerate(peers):
                data, arrived = received(peer, len(answer), socket.MSG_WAITALL)
                assert data == answer and arrived >= waits[i]
                waits[i] = waits[i], arrived
            return waits

        def page(cursor):
            rounds = peak = 0
            c.sock.sendall(encode(scan, scan, cursor, 'COUNT', n))
            while True:
                waits = turn()
                if select.select([c.sock], [], [], 0)[0]:
                    _, end = received(c.sock, 1, socket.MSG_PEEK)
                    peak = max([peak] + [b - a for a, b in waits if a <= end])
                    return c.read(), rounds, peak
                peak = max(peak, *(b - a for a, b in waits))
                rounds += 1

        turn()
        reply, rounds, peak = page(0)
        if baseline and n == LARGE:
            peak = reference_walk(page, scan, reply, peak)
        c.sock.setsockopt(socket.SOL_SOCKET, STAMP, 0)
        return reply, rounds, peak


def reference_walk(page, scan, reply, peak):
    # A cold old page can stop after only a few hundred members. Count the
    # worst individual wait over its whole walk, without timing the gaps
    # between pages, to compare the same amount of work for each command.
    cursor, names = decode(scan, reply)
    print(f'{scan} old first page {len(names)} rows, longest {peak/1000:.0f} us', flush=True)
    seen, cursors = set(names), set()
    while cursor != b'0':
        assert cursor not in cursors, (scan, cursor)
        cursors.add(cursor)
        reply, _, wait = page(cursor)
        peak = max(peak, wait)
        cursor, names = decode(scan, reply)
        seen.update(names)
    assert seen == {b'f%d' % i for i in range(LARGE)}, (scan, len(seen))
    print(f'{scan} old walk {1 + len(cursors)} pages, longest {peak/1000:.0f} us', flush=True)
    return peak


def pages(c, port, label, strict, baseline=False):
    waits = {}
    for n in (1000, 10_000, LARGE):
        for scan in SCANS:
            load(c, scan, n)
            if scan == 'HSCAN' and n == 1000:
                reply = c.cmd(scan, scan, 0, 'COUNT', n, 'NOVALUES')
                if not baseline:
                    whole(scan, reply, n, True)
            reply = c.cmd(scan, scan, 0, 'COUNT', n)
            if not baseline:
                whole(scan, reply, n)
            prior = info(c, 'long_yield_slices')
            reply, turns, peak = beside(c, port, scan, n, baseline)
            slices = info(c, 'long_yield_slices') - prior
            if not baseline:
                whole(scan, reply, n)
            if n == LARGE:
                waits[scan] = peak
                if not baseline:
                    print(f'{label} {scan} {n} rows, {turns} rounds of eight, '
                          f'longest {peak/1000:.0f} us, {slices} slices', flush=True)
                if not baseline and not strict:
                    assert turns and slices > 1, (label, scan, 'no other turn during the page')
    return waits


def walk(c, scan):
    # Keep f0..f999 throughout. Make the table grow after a page and shrink
    # again after another. A draw before rebuilding must not reseed a hash.
    load(c, scan, 1000)
    cursor, seen = b'0', set()
    for step in range(1000):
        cursor, rows = decode(scan, c.cmd(scan, scan, cursor, 'COUNT', 37))
        seen.update(rows)
        if cursor == b'0':
            break
        if step == 0:
            change(c, scan, 1000, 20_000)
        if step == 1:
            change(c, scan, 1000, 20_000, True)
        if step == 2:
            if scan == 'HSCAN':
                assert isinstance(c.cmd('HRANDFIELD', scan), bytes)
            assert c.cmd('DEBUG', 'RELOAD') == b'OK'
    missing = {b'f%d' % i for i in range(1000)} - seen
    assert step >= 3 and cursor == b'0' and not missing, (scan, step, cursor, len(missing))


def options(c, scan):
    load(c, scan, 7)
    assert decode(scan, c.cmd(scan, scan, 0, 'COUNT', 1, 'MATCH', 'f3')) == (b'0', [b'f3'])
    load(c, scan, 100)
    whole(scan, c.cmd(scan, scan, 0, 'COUNT', 1), 100)
    if scan == 'SSCAN':
        assert c.cmd('SADD', 'numbers', *range(100)) == 100
        cursor, numbers = c.cmd(scan, 'numbers', 0, 'COUNT', 1, 'MATCH', '*7')
        assert cursor == b'0' and sorted(map(int, numbers)) == list(range(7, 100, 10))
    load(c, scan, 10_000)
    for count in (10, 1000, 2**63 - 1):
        cursor, rows = decode(scan, c.cmd(scan, scan, 0, 'COUNT', count))
        extra = ['NOVALUES'] if scan == 'HSCAN' else []
        end, hits = decode(scan, c.cmd(scan, scan, 0, 'MATCH', 'f*7', 'COUNT', count, *extra), bool(extra))
        assert end == cursor and hits == [x for x in rows if x.endswith(b'7')], (scan, count)
    assert c.cmd('MULTI') == b'OK'
    assert c.cmd(scan, scan, 0, 'COUNT', 10_000) == b'QUEUED'
    whole(scan, c.cmd('EXEC')[0], 10_000)
    whole(scan, c.cmd('EVAL', "return redis.call(ARGV[1],KEYS[1],0,'COUNT',10000)", 1, scan, scan), 10_000)


def deadlines(c):
    scan = 'HSCAN'
    load(c, scan, 10_000)
    assert c.cmd('HPEXPIRE', scan, 150, 'FIELDS', 2, 'f7', 'f17') == [1, 1]
    assert c.cmd('CLIENT', 'PAUSE', 60000, 'WRITE') == b'OK'
    try:
        time.sleep(.2)
        _, rows = decode(scan, c.cmd(scan, scan, 0, 'COUNT', 10_000, 'MATCH', '*7', 'NOVALUES'), True)
        assert len(rows) == 998 and set(rows) == {b'f%d' % i for i in range(27, 10_000, 10)}
    finally:
        assert c.cmd('CLIENT', 'UNPAUSE') == b'OK'


def overlap(c, port, scan, action):
    """Observe the pin before mutating. A missed attempt starts again on fresh state."""
    for _ in range(4):
        load(c, scan, LARGE)
        with Resp(port) as reader:
            reader.sock.settimeout(60)
            count = LARGE // 2 if action == 'walk' else LARGE
            reader.sock.sendall(encode(scan, scan, 0, 'COUNT', count))
            until = time.monotonic() + 30
            while not info(c, 'long_yield_pins'):
                assert time.monotonic() < until, (scan, action, 'no progress')
                if select.select([reader.sock], [], [], 0)[0]:
                    break
            else:
                if action == 'close':
                    break
                if action in ('write', 'walk'):
                    change(c, scan, 0, 1000, True)
                    change(c, scan, LARGE, LARGE + 1000)
                    if action == 'walk':
                        if not info(c, 'long_yield_pins'):
                            continue
                        cursor, rows = decode(scan, reader.read())
                        assert cursor != b'0' and len(rows) >= count
                        assert all(int(name[1:]) < LARGE for name in rows)
                        seen = set(rows)
                        # Force a growth and shrink across the returned cursor.
                        change(c, scan, LARGE + 1000, 2 * LARGE)
                        cursor, rows = decode(scan, c.cmd(scan, scan, cursor, 'COUNT', 1000))
                        seen.update(rows)
                        change(c, scan, LARGE, 2 * LARGE, True)
                        for _ in range(10):
                            if cursor == b'0':
                                break
                            cursor, rows = decode(scan, c.cmd(scan, scan, cursor, 'COUNT', count))
                            seen.update(rows)
                        assert cursor == b'0'
                        assert all(b'f%d' % i in seen for i in range(1000, LARGE))
                        break
                    if scan == 'HSCAN':
                        assert c.cmd('HSET', scan, 'f1001', 'new') == 0
                    if scan == 'ZSCAN':
                        assert c.cmd('ZADD', scan, -1, 'f1001') == 0
                    if not info(c, 'long_yield_pins'):
                        continue
                elif action == 'unlink':
                    assert c.cmd('UNLINK', scan) == 1
                elif action == 'flush':
                    assert c.cmd('FLUSHALL') == b'OK'
                else:
                    assert c.cmd('DEBUG', 'RELOAD') == b'OK'
                whole(scan, reader.read(), LARGE)
                break
    else:
        raise AssertionError((scan, action, 'no overlap'))
    until = time.monotonic() + 30
    while info(c, 'long_yield_pins'):
        assert time.monotonic() < until, (scan, action, 'pin retained')
    assert c.cmd('PING') == b'PONG'


def instructions(c, pid, label):
    frames = []
    for n in (8, LARGE):
        load(c, 'HSCAN', n)
        request = encode('HSCAN', 'HSCAN', 0, 'COUNT', 10)
        expected = c.cmd('HSCAN', 'HSCAN', 0, 'COUNT', 10)
        frame = b'*2\r\n' + encode(expected[0])[4:] + encode(*expected[1])
        frames.append(frame)
        samples = []
        commands = 4096
        batch = request * commands
        for _ in range(5):
            measure = Instructions(pid)
            c.sock.sendall(batch)
            data = c.file.read(len(frame) * commands)
            samples.append(measure.stop() / commands)
            assert data == frame * commands
        print(f'{label} {n} fields, HSCAN COUNT 10, median {statistics.median(samples):.0f} instructions, '
              f'range {min(samples):.0f}..{max(samples):.0f}', flush=True)
    return frames


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--binary', required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--before')
    parser.add_argument('--instructions', action='store_true')
    args = parser.parse_args()
    args.output = args.output.resolve()
    run = Run(args, args.binary)
    if args.instructions:
        args.databases = 1
        # A saved empty database carries the hash seed. Use the same probe
        # chains and the same number of rows on every arm.
        directory = run.path / 'seed'
        arms = [('pre', args.before), ('post', args.binary)] if args.before else [('post', args.binary)]
        reference = None
        for label, binary in arms:
            run.binary = Path(binary).resolve()
            with Server(run, label, '1s', directory=directory) as server, Resp(args.port) as c:
                c.sock.settimeout(60)
                assert c.cmd('FLUSHALL') == b'OK'
                assert c.cmd('SAVE') == b'OK'
                actual = instructions(c, server.process.pid, label)
                assert reference is None or reference == actual, 'different COUNT 10 pages'
                reference = actual
            assert server.process.returncode == 0, server.path
        return
    for strict in (0, 1):
        for db in (1, 16):
            args.databases = db
            label = f'strict{strict}-db{db}'
            flags = ['--enable-debug-command', 'yes', '--strict-order', str(strict)]
            if db == 16:
                flags += ['--net-io', 'epoll']
                if not strict:
                    flags += ['--read-local', '1']
            directory = run.path / (label + '-data')
            if args.before and not strict:
                run.binary = Path(args.before).resolve()
                with Server(run, label + '-pre', '1s', extra=flags, directory=directory) as server, Resp(args.port) as c:
                    c.sock.settimeout(60)
                    assert c.cmd('SAVE') == b'OK'  # give both arms the same hash seed
                    before = pages(c, args.port, label + '-pre', strict, True)
                assert server.process.returncode == 0, server.path
                run.binary = Path(args.binary).resolve()
            with Server(run, label, '1s', extra=flags, directory=directory) as server, Resp(args.port) as c:
                c.sock.settimeout(60)
                after = pages(c, args.port, label, strict)
                if args.before and not strict:
                    for scan in SCANS:
                        assert after[scan] <= before[scan], (label, scan, before, after)
                assert c.cmd('FLUSHALL') == b'OK'
                if db > 1:
                    assert c.cmd('SELECT', db - 1) == b'OK'
                for scan in SCANS:
                    options(c, scan)
                    walk(c, scan)
                deadlines(c)
                if db > 1:
                    assert c.cmd('SELECT', 0) == b'OK'
                if not strict:
                    for scan in SCANS:
                        overlap(c, args.port, scan, 'write')
                        overlap(c, args.port, scan, 'walk')
                    for scan, action in zip(SCANS, ('reload', 'unlink', 'flush')):
                        overlap(c, args.port, scan, action)
                    overlap(c, args.port, 'HSCAN', 'close')
            assert server.process.returncode == 0, server.path
            print(label, 'passed', flush=True)


if __name__ == '__main__':
    main()
