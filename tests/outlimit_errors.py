#!/usr/bin/env python3
"""A connection with an output limit gets an error reply that the IO worker writes itself.

A subscriber has a finite output limit by default, and so has every connection under a finite
`client-output-buffer-limit normal`. An unknown command, a malformed frame or an oversized inline
command is answered by the worker that parsed it. Those bytes once bypassed the output account, and
the server aborted when the send gave them back. Every case: same bytes as Redis 7.4, and the server
answers a fresh connection afterwards."""
import argparse
import itertools
from pathlib import Path
import socket
import sys
import time
import traceback

from authfix import Resp, Run, Server


def exchange(port, *chunks):
    with socket.create_connection(('127.0.0.1', port), timeout=3) as s:
        for chunk in chunks:
            s.sendall(chunk)
            time.sleep(.05)
        s.settimeout(.4)
        data = b''
        try:
            while True:
                part = s.recv(65536)
                if not part: break
                data += part
        except socket.timeout:
            pass
        return data


def alive(port, password=None):
    try:
        with Resp(port) as c:
            if password: assert c.cmd('AUTH', password) == b'OK'
            return c.cmd('PING') == b'PONG'
    except (OSError, AssertionError):
        return False


CASES = {
    'subscriber, unknown command': (b'SUBSCRIBE c\r\n', b'NOPE\r\n'),
    'subscriber, unknown multibulk command': (b'SUBSCRIBE c\r\n', b'*2\r\n$4\r\nNOPE\r\n$1\r\nx\r\n'),
    'subscriber, malformed frame': (b'SUBSCRIBE c\r\n', b'*1\r\n$4x\r\n'),
    'subscriber, bad bulk prefix': (b'SUBSCRIBE c\r\n', b'*1\r\nxPING\r\n'),
    'pattern subscriber, unknown command': (b'PSUBSCRIBE c*\r\n', b'NOPE a b c\r\n'),
    'RESP3 subscriber, unknown command': (b'HELLO 3\r\n', b'SUBSCRIBE c\r\n', b'NOPE\r\n'),
}
LIMITED = {
    'limited normal class, unknown command': (b'NOPE\r\n',),
    'limited normal class, unknown command with arguments': (b'*3\r\n$4\r\nNOPE\r\n$1\r\na\r\n$1\r\nb\r\n',),
    'limited normal class, malformed frame': (b'*1\r\n$4x\r\n',),
    'limited normal class, wrong arity': (b'GET\r\n',),
    'limited normal class, pipeline around an unknown command': (b'PING\r\nNOPE\r\nPING\r\n',),
}


def probe(run, label, extra):
    rows = {}
    with Server(run, label, '1s', extra=extra) as server:
        def case(name, chunks, password=None, compare=True):
            try:
                rows[name] = exchange(server.port, *chunks)
                up = alive(server.port, password)
            except Exception as exc:
                rows[name], up = repr(exc).encode(), False
            run.check(label + ': server answers after ' + name, up, True)
            if compare and not run.oracle:
                run.check(label + ': Redis bytes for ' + name, rows[name], run.reference.get(name))
            return up
        for name, chunks in CASES.items():
            # HELLO names the server and the connection: those bytes cannot be Redis's.
            if not case(name, chunks, compare=not name.startswith('RESP3')): return rows
        with Resp(server.port) as c:
            assert c.cmd('CONFIG', 'SET', 'client-output-buffer-limit', 'normal 1048576 0 0') == b'OK'
        for name, chunks in LIMITED.items():
            if not case(name, chunks): return rows
        with Resp(server.port) as c:
            assert c.cmd('CONFIG', 'SET', 'requirepass', 'secret') == b'OK'
        case('before AUTH, unknown command', (b'NOPE\r\n',), password=b'secret')
        case('before AUTH, malformed frame', (b'*1\r\n$4x\r\n',), password=b'secret')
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
        legs = [('redis', '', 0, 16)] if oracle else itertools.product(('uring', 'epoll'), (0, 1), (1, 16))
        for leg in legs:
            if oracle:
                label, extra = 'redis', []
            else:
                engine, strict, databases = leg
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
    print(f'outlimit_errors: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
