#!/usr/bin/env python3
"""Memory for replies that clients have not read follows what the system can give now.

The server once took the free pages at boot as the limit for its whole life, counted lent values
against it although they take no memory, closed connections beyond it without a word, and did not
count a lent value against the client that kept it (audit findings NET.5 and STORE.13). Now the limit
is what unsent replies hold plus what the system can still give, read on every beat of the client
cron and again before a reply is refused; a loan counts in the memory of its client, where
`maxmemory-clients` sees it as Redis sees its copy; and every connection that is closed for want of
memory is counted and named in the log.

The free memory is a fixture here: TOMO_TEST_MEMORY_ROOT puts a directory in the place of /proc and
/sys, and a thread keeps its file as a small machine would: what the server takes is gone."""
import argparse
import os
from pathlib import Path
import socket
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server

MB = 1 << 20
ITEM = b'i' * 10240
ROWS = 100                                   # one LRANGE is a megabyte, copied into reply blocks
RANGE = b'*%d\r\n' % ROWS + (b'$%d\r\n' % len(ITEM) + ITEM + b'\r\n') * ROWS
VALUE = bytes(range(256)) * 4096             # one GET is a megabyte, lent
BULK = b'$%d\r\n' % len(VALUE) + VALUE + b'\r\n'


def frame(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args)


class Machine(threading.Thread):
    """What the system can give: a budget, less what the server's resident size has grown by. What the
    server gives back can be given again."""

    def __init__(self, root):
        super().__init__(daemon=True)
        self.path = root / 'proc/meminfo'
        self.path.parent.mkdir(parents=True)
        self.path.touch()
        self.pid, self.budget, self.base, self.over = None, 0, 0, threading.Event()

    def resident(self):
        try:
            return int(Path(f'/proc/{self.pid}/statm').read_text().split()[1]) * 4096
        except (OSError, IndexError):
            return self.base

    def write(self):
        available = max(0, self.budget - (self.resident() - self.base))
        text = 'MemTotal: 999999999 kB\nMemFree: 1024 kB\nMemAvailable: %12d kB\n' % (available // 1024)
        with self.path.open('r+') as f:   # in place and of one length: the server keeps its descriptor
            f.write(text)

    def give(self, megabytes):
        """From now on the server can get this much more."""
        self.base, self.budget = self.resident(), megabytes * MB
        self.write()

    def run(self):
        while not self.over.wait(.002): self.write()


def fields(port, section='everything'):
    with Resp(port) as c:
        body = c.cmd('INFO', section)
    return dict(line.split(b':', 1) for line in body.split(b'\r\n') if b':' in line and not line.startswith(b'#'))


def reader(port, command, count, name):
    """`count` requests whose replies nobody reads. The marker behind them says they were taken in."""
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
    s.settimeout(30)
    s.connect(('127.0.0.1', port))
    s.sendall(frame('CLIENT', 'SETNAME', name))
    assert s.recv(16) == b'+OK\r\n'
    s.sendall(command * count + frame('SET', name + ':taken', 1))
    return s


def client(port, name):
    with Resp(port) as c:
        for line in c.cmd('CLIENT', 'LIST').split(b'\n'):
            if b'name=' + name.encode() + b' ' in line:
                return dict(f.split(b'=', 1) for f in line.split() if b'=' in f)
    return None


def outcome(port, name, seconds=15):
    """'closed', or 'taken' when every request of the reader ran and its connection still stands."""
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if client(port, name) is None: return 'closed'
        with Resp(port) as c:
            taken = c.cmd('EXISTS', name + ':taken') == 1
        if taken:
            time.sleep(.2)   # the marker may run before the reply in front of it is refused
            return 'closed' if client(port, name) is None else 'taken'
        time.sleep(.02)
    return 'neither'


def drain(s, one, count):
    whole, data = 0, bytearray()
    try:
        while whole < count:
            part = s.recv(4 * MB)
            if not part: break
            data += part
            while len(data) >= len(one):
                whole += data[:len(one)] == one
                del data[:len(one)]
    except OSError:
        pass
    return whole


def seed(port):
    with Resp(port) as c:
        assert c.cmd('RPUSH', 'list', *[ITEM] * ROWS) == ROWS
        assert c.cmd('SET', 'value', VALUE) == b'OK'


def memory_cases(run, label, extra):
    root = run.path / (label + '-memory')
    machine = Machine(root)
    machine.give(64)
    os.environ['TOMO_TEST_MEMORY_ROOT'] = str(root)
    try:
        with Server(run, label, '1s', extra=extra) as server:
            port = server.port
            info = fields(port)
            run.check(f'{label}: the limit is what the system can give',
                      int(info[b'mem_client_replies_limit']) // MB, 64)
            machine.pid = server.process.pid
            machine.give(1024)
            machine.start()
            seed(port)
            machine.give(64)
            time.sleep(.3)
            # 1. More than there is: the connection that needs it is closed, and the log says why.
            s = reader(port, frame('LRANGE', 'list', 0, -1), 200, 'greedy')
            run.check(f'{label}: 200 MB of copies with 64 MB to give', outcome(port, 'greedy'), 'closed')
            info = fields(port)
            run.check(f'{label}: counted as a close for want of memory',
                      int(info[b'client_reply_memory_disconnections']), 1)
            run.check(f'{label}: not as an output limit', int(info[b'client_output_buffer_limit_disconnections']), 0)
            log = (server.path / 'server.log').read_text()
            run.check(f'{label}: the log names the connection and the reason',
                      [line for line in log.splitlines() if ' closed: ' in line and 'memory' in line],
                      lambda lines: len(lines) == 1 and lines[0].startswith('Client id='))
            s.close()
            with Resp(port) as c:
                run.check(f'{label}: everyone else is served', c.cmd('GET', 'value') == VALUE, True)
            # 2. The system has more to give while the server runs: the same load passes.
            machine.give(1024)
            s = reader(port, frame('LRANGE', 'list', 0, -1), 200, 'served')
            run.check(f'{label}: the same load once 1 GB can be given', outcome(port, 'served'), 'taken')
            held = int(fields(port)[b'mem_client_replies']) // MB
            run.check(f'{label}: the copies are held in memory ({held} MB)', held > 150, True)
            # 3. It has nothing more to give: who holds the most goes, and the next one is served.
            # tests/v13_clientmem_live.py has the kinds of clients that may hold it.
            machine.give(0)
            time.sleep(.3)
            t = reader(port, frame('LRANGE', 'list', 0, -1), 50, 'late')
            run.check(f'{label}: nothing left to give: the next one', outcome(port, 'late'), 'taken')
            run.check(f'{label}: nothing left to give: the one that holds most', client(port, 'served'), None)
            with Resp(port) as c:
                assert c.cmd('SET', 'small', b's' * 1000) == b'OK'
                run.check(f'{label}: nothing left to give: small requests are served',
                          [c.cmd('GET', 'small') == b's' * 1000 for _ in range(20)] +
                          [c.cmd('GET', 'value') == VALUE, c.cmd('PING') == b'PONG'], [True] * 22)
            run.check(f'{label}: the replies that are held arrive whole', drain(t, RANGE, 50), 50)
            s.close(); t.close()
            # 4. Loans take no reply memory, whatever there is, and count against their client.
            machine.give(64)
            time.sleep(.3)
            s = reader(port, frame('GET', 'value'), 300, 'borrower')
            run.check(f'{label}: 300 MB of lent replies with 64 MB to give', outcome(port, 'borrower'), 'taken')
            row = client(port, 'borrower')
            total = int(row[b'tot-mem']) // MB if row else 0
            run.check(f'{label}: they count as memory of that client ({total} MB)', total > 250, True)
            run.check(f'{label}: lent replies arrive whole', drain(s, BULK, 300), 300)
            s.close()
            with Resp(port) as c:
                deadline = time.monotonic() + 5
                while c.cmd('DEBUG', 'BORROWCOUNT') and time.monotonic() < deadline: time.sleep(.02)
                run.check(f'{label}: no loan is left', c.cmd('DEBUG', 'BORROWCOUNT'), 0)
                assert c.cmd('CONFIG', 'RESETSTAT') == b'OK'
            run.check(f'{label}: RESETSTAT clears the count',
                      int(fields(port)[b'client_reply_memory_disconnections']), 0)
    finally:
        machine.over.set()
        del os.environ['TOMO_TEST_MEMORY_ROOT']


def budget_case(run, label, extra):
    """`maxmemory-clients` against a client that leaves large replies unread: evicted, as in Redis."""
    with Server(run, label + '-budget', '1s', extra=extra) as server:
        port = server.port
        seed(port)
        with Resp(port) as c:
            assert c.cmd('CONFIG', 'SET', 'maxmemory-clients', 20 * MB) == b'OK'
        s = reader(port, frame('GET', 'value'), 200, 'heavy')
        gone = False
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and not gone:
            gone = client(port, 'heavy') is None
            time.sleep(.05)
        row = dict(closed=gone, evicted=int(fields(port)[b'evicted_clients']))
        s.close()
        if not run.oracle:
            run.check(f'{label}: a client with 200 MB of unread replies and a budget of 20 MB: as Redis',
                      row, run.reference)
        return row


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
    oracle = Run(args, args.oracle, True)
    run = Run(args, args.binary, False)
    run.reference = budget_case(oracle, 'redis', [])
    failures = oracle.finish()
    for engine, strict, databases in (('uring', 0, 16), ('uring', 1, 1), ('epoll', 0, 1), ('epoll', 1, 16)):
        args.databases = databases
        label = f'{engine}-strict{strict}-db{databases}'
        extra = ['--net-io', engine, '--strict-order', str(strict), '--enable-debug-command', 'yes']
        for case in (memory_cases, budget_case):
            try:
                case(run, label, extra)
            except Exception:
                traceback.print_exc()
                run.check(f'{label}: {case.__name__} completed', False, True)
    failures += run.finish()
    print(f'reply_memory: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
