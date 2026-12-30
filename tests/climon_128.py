#!/usr/bin/env python3
"""SV1 maintainer live proof. Attach only to a disposable 1s boot with >64 IO owners.

Boot with --client-lb 0, so that connections stay on their workers. With incoming-CPU placement enabled, run the client in an
L3 domain without a server IO so hash fallback can reach both owner-mask words. Owner geometry
is witnessed, never assumed; fresh connections are retried at most 16 times if an owner moves
before the disarm window is established.
"""
import argparse
import uuid
from _lib import Conn
from _gate_process import info, require


def owner(conn):
    return conn.must('DEBUG', 'IO-THREAD')


def expect_push(conn, expected, assertion):
    try:
        got = conn.read()
    except (OSError, EOFError) as error:
        raise AssertionError(assertion + ': invalidation missing') from error
    require(got == expected, assertion + f': got {got!r}')


def pair(host, port):
    held = {}
    try:
        for _ in range(4096):
            conn = Conn(host, port, timeout=4)
            tid = owner(conn)
            mate = tid ^ 64
            if mate in held:
                other = held.pop(mate)
                for extra in held.values():
                    extra.close()
                return (conn, other) if tid < mate else (other, conn)
            if tid in held:
                conn.close()
            else:
                held[tid] = conn
        raise AssertionError('no owner pair i/i+64 in 4096 connections (no skip)')
    except BaseException:
        for conn in held.values():
            conn.close()
        raise


def witness(args, writer, kind):
    for roll in range(16):
        a, b = pair(args.host, args.port)
        try:
            owners = owner(a), owner(b)
            if owners[1] != owners[0] + 64:
                continue
            for conn in (a, b):
                conn.must('HELLO', 3)
                require(conn.must('CLIENT', 'TRACKING', 'ON') == b'OK', 'tracking armed')
            prefix = 'sv1:' + uuid.uuid4().hex
            key, other = prefix + ':a', prefix + ':b'
            require(a.must('GET', key) is None and b.must('GET', other) is None, 'fresh tracked misses')
            if (owner(a), owner(b)) != owners:
                continue
            before = int(info(writer, 'STATS')['tracking_invalidations'])
            writer.must('SET', key, 'first')
            expect_push(a, [b'invalidate', [key.encode()]], 'owner i initially receives invalidation')
            writer.must('SET', other, 'first')
            expect_push(b, [b'invalidate', [other.encode()]], 'owner i+64 initially receives invalidation')
            if kind == 'expiry':
                writer.must('SET', key, 'expires', 'PX', 2000)
            a.must('GET', key)
            require(b.must('CLIENT', 'TRACKING', 'OFF') == b'OK', 'owner i+64 disarmed')
            if (owner(a), owner(b)) != owners:
                continue
            # From here the exact hazard has fired. Missing delivery is a failure, not a retry.
            if kind == 'write':
                writer.must('SET', key, 'second')
            elif kind == 'flush':
                writer.must('FLUSHDB')
            expected = [b'invalidate', None if kind == 'flush' else [key.encode()]]
            expect_push(a, expected, f'{kind}: disarm retains delivery to owner i')
            require(int(info(writer, 'STATS')['tracking_invalidations']) >= before + 3,
                    'tracking invalidation counter witnessed both arms and post-disarm delivery')
            print(f'{kind}: PASS owners={owners}, fresh_roll={roll + 1}', flush=True)
            return
        finally:
            a.close()
            b.close()
    raise AssertionError(f'{kind}: no stable disarm window after 16 fresh rolls (no skip)')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('host')
    parser.add_argument('port', type=int)
    args = parser.parse_args()
    writer = Conn(args.host, args.port, timeout=5)
    try:
        row = info(writer, 'SERVER')
        require(row['thread_mode'] == '1s' and int(row['fused_threads']) > 64,
                'requires witnessed 1s geometry with more than 64 IO owners')
        require(writer.must('CONFIG', 'GET', 'client-lb')[1] == b'0', 'needs --client-lb 0: connections stay on their workers')
        for kind in ('write', 'flush', 'expiry'):
            witness(args, writer, kind)
    finally:
        writer.close()


if __name__ == '__main__':
    main()
