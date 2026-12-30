#!/usr/bin/env python3
"""A count that is wrong costs one log line, not the server.

About thirty counts (bytes charged to a limit, connections, gauges of INFO) stopped the whole server
when they would have gone below zero: every connection lost, and without persistence all data,
because one figure was wrong. That is how a reply that nobody had charged ended a release server
(audit finding NET.1, decision D74). A release build now puts the count to zero, names it once in the
log, counts it in INFO as `accounting_errors`, and goes on.

No image has a switch that makes a count wrong. This test writes the wrong figure into the memory of
the server that it started: the kernel lets a parent do that. The lines it provokes are renamed in
the logs afterwards, for the gate fails for any that it finds (its row about accounting errors)."""
import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server

MB = 1 << 20
ITEM = b'i' * 10240
RANGE = b'*100\r\n' + (b'$%d\r\n' % len(ITEM) + ITEM + b'\r\n') * 100


def symbols(binary):
    out = subprocess.run(['nm', '-C', str(binary)], capture_output=True, text=True, check=True).stdout
    return {name: int(address, 16) for address, _, name in
            (line.split(' ', 2) for line in out.splitlines() if line[:1].isdigit() or line[:1] in 'abcdef')}


class Memory:
    def __init__(self, server, table, engine):
        self.pid, self.table, self.engine = server.process.pid, table, engine
        header = Path(server.binary).open('rb').read(18)
        self.base = 0
        if struct.unpack('<H', header[16:18])[0] == 3:   # position independent: add where it was loaded
            name = str(Path(server.binary).resolve())
            self.base = min(int(line.split('-')[0], 16) for line in
                            Path(f'/proc/{self.pid}/maps').read_text().splitlines() if line.endswith(name))

    def at(self, name):
        return self.base + self.table[f'{self.engine}::{name}']

    def read(self, name):
        with open(f'/proc/{self.pid}/mem', 'rb', 0) as f:
            f.seek(self.at(name))
            return struct.unpack('<Q', f.read(8))[0]

    def write(self, name, value):
        with open(f'/proc/{self.pid}/mem', 'r+b', 0) as f:
            f.seek(self.at(name))
            assert f.write(struct.pack('<Q', value)) == 8


CONNECTIONS = '(anonymous namespace)::g_connected_clients'
STORAGE = 'output_limit::storage'


def info(port, name):
    with Resp(port) as c:
        body = c.cmd('INFO', 'everything')
    found = re.search(rb'^%s:(\d+)\r$' % name.encode(), body, re.M)
    return int(found[1]) if found else None


class Neighbour(threading.Thread):
    """A connection that has nothing to do with it: every reply right, until told to stop."""

    def __init__(self, port):
        super().__init__(daemon=True)
        self.port, self.over, self.right, self.trouble = port, threading.Event(), 0, None
        self.begun = time.monotonic()

    def run(self):
        try:
            with Resp(self.port) as c:
                while not self.over.is_set():
                    n = self.right
                    assert c.cmd('SET', 'neighbour', n) == b'OK' and c.cmd('GET', 'neighbour') == b'%d' % n
                    self.right += 1
                    time.sleep(.001)
        except Exception as e:
            self.trouble = repr(e)


def alive(server):
    try:
        with Resp(server.port) as c:
            return c.cmd('PING') == b'PONG' and server.process.poll() is None
    except (OSError, AssertionError):
        return False


def errors(server):
    log = (server.path / 'server.log').read_text(errors='replace')
    return [line for line in log.splitlines() if line.startswith('Accounting error: ')]


def eventually(probe, seconds=5):
    deadline = time.monotonic() + seconds
    while not (value := probe()) and time.monotonic() < deadline: time.sleep(.02)
    return value


@contextmanager
def provoked(server):
    with server:
        yield server
    path = server.path / 'server.log'
    path.write_bytes(re.sub(rb'^Accounting error', b'Provoked: accounting error', path.read_bytes(), flags=re.M))


def case(run, table, label, engine, extra):
    with provoked(Server(run, label, '1s', extra=extra)) as server:
        port, memory = server.port, Memory(server, table, engine)
        neighbour = Neighbour(port)
        neighbour.start()
        # 1. The number of connections says none, and one of them goes.
        victim = Resp(port)
        assert victim.cmd('PING') == b'PONG'
        there = eventually(lambda: memory.read(CONNECTIONS) == 2 and 2)
        run.check(f'{label}: the count is found in memory', there, 2)
        memory.write(CONNECTIONS, 0)
        victim.sock.close(); victim.file.close()
        lines = eventually(lambda: errors(server))
        run.check(f'{label}: the log names the count once', lines,
                  lambda l: len(l) == 1 and l[0].startswith('Accounting error: connected clients: 0 held, 1 given back'))
        run.check(f'{label}: the server lives', alive(server), True)
        if not alive(server): return
        run.check(f'{label}: the count is put to zero, not below', memory.read(CONNECTIONS), lambda n: n < 2)
        memory.write(CONNECTIONS, 1)   # the neighbour: right again
        # 2. The memory of unread replies says nothing is held, and 50 MB of it come back.
        with Resp(port) as c:
            assert c.cmd('RPUSH', 'list', *[ITEM] * 100) == 100
        s = socket.socket()
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
        s.settimeout(30)
        s.connect(('127.0.0.1', port))
        s.sendall(b'*4\r\n$6\r\nLRANGE\r\n$4\r\nlist\r\n$1\r\n0\r\n$2\r\n-1\r\n' * 50)
        held = 0
        while (now := memory.read(STORAGE)) != held or held < 30 * MB:   # until all of them are built
            held = now
            time.sleep(.2)
            if time.monotonic() > neighbour.begun + 30: break
        run.check(f'{label}: replies are held ({held // MB} MB)', held > 30 * MB, True)
        memory.write(STORAGE, 0)
        whole, data = 0, bytearray()
        while whole < 50 and (part := s.recv(4 * MB)):
            data += part
            while len(data) >= len(RANGE):
                whole += data[:len(RANGE)] == RANGE
                del data[:len(RANGE)]
        run.check(f'{label}: they arrive whole', whole, 50)
        s.close()
        run.check(f'{label}: the server lives after that too', alive(server), True)
        if not alive(server): return
        lines = errors(server)[1:]
        run.check(f'{label}: that count is named as well', lines, lambda l: l and all(
            x.startswith('Accounting error: reply storage of all clients: ') for x in l))
        run.check(f'{label}: and holds no enormous figure', memory.read(STORAGE), lambda n: n < 100 * MB)
        run.check(f'{label}: INFO counts them', info(port, 'accounting_errors'), len(errors(server)))
        with Resp(port) as c:
            run.check(f'{label}: large replies as before', c.cmd('LRANGE', 'list', 0, -1), [ITEM] * 100)
        before = neighbour.right
        eventually(lambda: neighbour.trouble or neighbour.right > before + 50)
        neighbour.over.set()
        neighbour.join()
        run.check(f'{label}: the neighbour noticed nothing, and goes on ({neighbour.right} rounds)',
                  (neighbour.trouble, neighbour.right > before + 50), (None, True))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary, False)
    table = symbols(args.binary)
    for engine, net, strict, databases in (('tomo', 'uring', 0, 16), ('tomo_strict_db0', 'uring', 1, 1),
                                           ('tomo_db0', 'epoll', 0, 1), ('tomo_strict', 'epoll', 1, 16)):
        args.databases = databases
        label = f'{net}-strict{strict}-db{databases}'
        try:
            case(run, table, label, engine, ['--net-io', net, '--strict-order', str(strict)])
        except Exception:
            traceback.print_exc()
            run.check(f'{label}: completed', False, True)
    failures = run.finish()
    print(f'accounting_error: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
