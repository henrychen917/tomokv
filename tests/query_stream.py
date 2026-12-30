#!/usr/bin/env python3
"""A pipeline of complete commands that arrives faster than it is parsed.

A client that sends without waiting for replies (redis-cli --pipe, a bulk loader, a long client
pipeline) fills its socket faster than one connection is parsed. The server once read such a stream
ahead without bound: its receive window doubled whenever it was used up, half of the stream waited
in the query buffer, and at `client-query-buffer-limit` the connection was closed, although no
single command was large (audit finding NET.3). Redis parses before it reads on and never holds such
a backlog. Every case runs on Redis 7.4 first, and the server has to give what Redis gave: every
reply, in order, and the connection open. The limit itself stays what it is in Redis, a bound on
one command."""
import argparse
import itertools
from pathlib import Path
import socket
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server

LIMIT = 2 << 20


def frame(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args)


def closes(port):
    with Resp(port) as c:
        body = c.cmd('INFO', 'stats')
    return int(body.split(b'client_query_buffer_limit_disconnections:')[1].split(b'\r\n')[0])


def send_all(sock, chunks, error, pause):
    try:
        for chunk in chunks:
            sock.sendall(chunk)
            if pause: time.sleep(pause)
    except OSError as exc:  # a closed connection is the result, not a failure of the test
        error.append(type(exc).__name__)


def exchange(port, chunks, replies, quiet=1.0, watch=None):
    """Send without waiting for replies, read `replies` lines (or until the peer is quiet), report
    what came. The pieces of a case about the limit go out with a pause, so that both servers see
    the same arrivals; a stream goes out as fast as the socket takes it."""
    before = closes(port)
    with socket.create_connection(('127.0.0.1', port), timeout=5) as s:
        s.sendall(frame('CLIENT', 'SETNAME', 'stream'))
        assert s.recv(64) == b'+OK\r\n'
        error, peak, stop = [], {'qbuf': 0, 'tot-mem': 0, 'samples': 0}, threading.Event()

        def poll():
            with Resp(port) as admin:
                while not stop.is_set():
                    for line in admin.cmd('CLIENT', 'LIST').split(b'\n'):
                        if b'name=stream ' in line:
                            fields = dict(f.split(b'=', 1) for f in line.split() if b'=' in f)
                            for key in ('qbuf', 'tot-mem'):
                                peak[key] = max(peak[key], int(fields.get(key.encode(), 0)))
                            peak['samples'] += 1
                    time.sleep(.002)
        sender = threading.Thread(target=send_all, args=(s, chunks, error, .02 if watch is None else 0))
        poller = threading.Thread(target=poll) if watch is not None else None
        sender.start()
        if poller: poller.start()
        data, closed, lines = bytearray(), False, 0
        s.settimeout(quiet)
        try:
            while lines < replies:
                part = s.recv(1 << 20)
                if not part:
                    closed = True
                    break
                data += part
                lines += part.count(b'\r\n')
        except socket.timeout:
            pass
        except OSError:
            closed = True
        if closed or lines < replies:
            try:
                s.shutdown(socket.SHUT_RDWR)  # a sender that still waits for room ends here
            except OSError:
                pass  # the peer has reset the connection already
        sender.join()
        stop.set()
        if poller:
            poller.join()
            watch.update(peak)
    return dict(closed=closed, reply=bytes(data), send_error=error[:1], disconnections=closes(port) - before)


K = 900 * 1024
SLOW = 'local t = 0 for i = 1, 20000000 do t = t + i end return t'
# name -> (what is sent, how many reply lines end the case). The single-command cases are those of
# the limit: Redis closes them, and so does the server. The others hold no command above the limit.
CASES = {
    'one bulk of 3 MB': ([b'*3\r\n$3\r\nSET\r\n$2\r\nqa\r\n$3145728\r\n', b'q' * 3145728 + b'\r\n'], 1),
    'three arguments of 900 KB': ([frame('MSET', 'qb1', b'a' * K, 'qb2', b'b' * K, 'qb3', b'c' * K)], 1),
    'MULTI with 2.7 MB queued': ([frame('MULTI'), frame('SET', 'qc1', b'a' * K), frame('SET', 'qc2', b'b' * K),
                                  frame('SET', 'qc3', b'c' * K), frame('EXEC')], 5),
    'one bulk of the limit and a byte': ([b'*2\r\n$4\r\nECHO\r\n$%d\r\n' % (LIMIT + 1), b'e' * (LIMIT + 1) + b'\r\n'], 2),
    'one bulk just below the limit': ([frame('ECHO', b'e' * (LIMIT - 64))], 2),
    '6 MB of small SETs': ([frame('SET', 'qd', b'v' * 100) * 45000], 45000),
    '50,000 INCR and the count': ([frame('INCR', 'qn') * 50000], 50000),
    '30 SETs of 1 MB behind a slow script': ([frame('EVAL', SLOW, 1, 'qe') +
                                              b''.join(frame('SET', 'qs%d' % i, bytes([65 + i % 26]) * (1 << 20))
                                                       for i in range(30))], 31),
}


def digest(row):
    reply = row['reply']
    return dict(closed=row['closed'], disconnections=row['disconnections'], bytes=len(reply),
                head=reply[:48], tail=reply[-24:])


def probe(run, label, extra):
    rows = {}
    with Server(run, label, '1s', extra=extra) as server:
        with Resp(server.port) as c:
            assert c.cmd('CONFIG', 'SET', 'client-query-buffer-limit', LIMIT) == b'OK'
        for name, (chunks, replies) in CASES.items():
            try:
                rows[name] = digest(exchange(server.port, chunks, replies))
            except Exception as exc:
                rows[name] = dict(error=repr(exc))
            if run.oracle: continue
            run.check(f'{label}: {name}: as Redis', rows[name], run.reference.get(name))
        with Resp(server.port) as c:
            if not run.oracle:
                run.check(f'{label}: the INCR stream ran once each and in order',
                          c.cmd('GET', 'qn'), run.reference['count'])
                run.check(f'{label}: the last large SET is whole',
                          c.cmd('STRLEN', 'qs29'), 1 << 20)
            rows['count'] = c.cmd('GET', 'qn')
            assert c.cmd('CONFIG', 'SET', 'client-query-buffer-limit', 1 << 30) == b'OK'
        if run.oracle: return rows
        # How far ahead of the parser the server reads, at the default limit: a stream of 64 MB.
        one, watch = frame('SET', 'ra', b'v' * 100), {}
        count = (64 << 20) // len(one)
        row = exchange(server.port, [one * 4096] * (count // 4096), count // 4096 * 4096, quiet=5.0, watch=watch)
        run.check(f'{label}: 64 MB of SETs: every reply, connection open',
                  (row['closed'], row['reply'].count(b'+OK\r\n')), (False, count // 4096 * 4096))
        # Two visits of 64 commands are 17 KB. A sixteenth of the stream is far above anything
        # that follows the parser, and far below the half of it that was held.
        run.check(f'{label}: 64 MB of SETs: read-ahead {watch["qbuf"]} bytes, client {watch["tot-mem"]} bytes'
                  f' in {watch["samples"]} samples', watch['samples'] > 10 and watch['qbuf'] < (64 << 20) // 16
                  and watch['tot-mem'] < (64 << 20) // 4, True)
    return rows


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
        legs = [('redis', 0, 16)] if oracle else itertools.product(('uring', 'epoll'), (0, 1), (1, 16))
        for engine, strict, databases in legs:
            if oracle:
                label, extra = 'redis', []
            else:
                args.databases = databases
                label = f'{engine}-strict{strict}-db{databases}'
                extra = ['--net-io', engine, '--strict-order', str(strict)]
            try:
                rows = probe(run, label, extra)
                if oracle: reference = run.reference = rows
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'query_stream: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
