#!/usr/bin/env python3
"""A client that does not read its replies must not hold up a flush, a save or a setting.

A GET of a large value lends the stored bytes to the reply instead of copying them (`zc-min`). The
value cannot be freed while such a reply is on its way. A synchronous FLUSHALL or FLUSHDB once
waited for every one of those replies, and so for a client that never reads: the flush did not
answer, later flushes and saves queued behind it, and BGSAVE and SAVE failed after ten seconds with
a bare error. `CONFIG SET zc-min 0` waited in the same way (audit findings NET.4 and STORE.4). The
lent bytes are immutable and outlive the flush; nothing has to wait for them. Every case here:
the command answers while the reader still holds its replies, the server does what Redis 7.4 does,
and the reader then gets every value whole."""
import argparse
import itertools
from pathlib import Path
import socket
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server

VALUE = bytes(range(256)) * 4096   # 1 MiB
REPLIES = 48                       # more than the socket buffers of a loopback take
PATIENCE = 3.0                     # the old wait had no end; a save behind it failed after 10 s


def frame(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args)


class Timed(threading.Thread):
    """One command on a connection of its own: the reply and how long it took."""

    def __init__(self, port, *command):
        super().__init__(daemon=True)
        self.port, self.command, self.reply, self.seconds = port, command, 'no reply', None
        self.begun = time.monotonic()
        self.start()

    def run(self):
        try:
            with Resp(self.port) as c:
                c.sock.settimeout(30)
                self.reply = c.cmd(*self.command)
        except Exception as exc:
            self.reply = repr(exc)
        self.seconds = time.monotonic() - self.begun

    def outcome(self):
        self.join(PATIENCE)
        return (self.reply if self.seconds is not None else 'pending after %.0f s' % PATIENCE,
                self.seconds is not None)


def info(port, field):
    with Resp(port) as c:
        body = c.cmd('INFO', 'everything') if field != 'rdb_last_bgsave_status' else c.cmd('INFO', 'persistence')
    return body.split(field.encode() + b':')[1].split(b'\r\n')[0]


def stalled_reader(port):
    """A connection with REPLIES unread large replies; a marker written behind them says that
    the server has taken all of its requests in."""
    reader = socket.socket()
    reader.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
    reader.settimeout(30)
    reader.connect(('127.0.0.1', port))
    reader.sendall(frame('GET', 'big') * REPLIES + frame('SET', 'marker', 1))
    with Resp(port) as c:
        deadline = time.monotonic() + 10
        while c.cmd('EXISTS', 'marker') != 1:
            assert time.monotonic() < deadline, 'the reader was not served'
            time.sleep(.01)
    return reader


def drain(reader):
    """Every reply of the reader, compared with the value that was stored when it asked."""
    whole, buffered = 0, bytearray()
    want = len(b'$%d\r\n' % len(VALUE)) + len(VALUE) + 2
    expected = b'$%d\r\n' % len(VALUE) + VALUE + b'\r\n'
    try:
        while whole < REPLIES:
            part = reader.recv(1 << 20)
            if not part: break
            buffered += part
            while len(buffered) >= want:
                whole += bytes(buffered[:want]) == expected
                del buffered[:want]
    except OSError:
        pass
    return whole


def probe(run, label, extra, flush):
    rows = {}
    with Server(run, label + '-' + flush[0].lower() + ('-' + flush[1].lower() if len(flush) > 1 else ''),
                '1s', extra=extra) as server:
        port = server.port
        with Resp(port) as c:
            assert c.cmd('SET', 'big', VALUE) == b'OK'
            for i in range(64): assert c.cmd('SET', 'k%d' % i, 'v') == b'OK'
        reader = stalled_reader(port)
        name = ' '.join(flush)

        def step(what, *command, compare=True):
            reply, answered = Timed(port, *command).outcome()
            rows[what] = reply
            run.check(f'{label}: {name}: {what} answers while the reader holds its replies', answered, True)
            if compare and not run.oracle:
                run.check(f'{label}: {name}: {what} as Redis', reply, run.reference[name].get(what))
            return answered

        ok = step('the flush', *flush)
        ok = ok and step('DBSIZE after it', 'DBSIZE')
        ok = ok and step('a write', 'SET', 'after', 'x')
        ok = ok and step('a second flush', 'FLUSHALL', 'ASYNC')
        ok = ok and step('FLUSHDB', 'FLUSHDB')
        ok = ok and step('SAVE', 'SAVE')
        ok = ok and step('BGSAVE', 'BGSAVE')
        if ok:
            deadline = time.monotonic() + 10
            while info(port, 'rdb_bgsave_in_progress') != b'0' and time.monotonic() < deadline: time.sleep(.05)
            run.check(f'{label}: {name}: the background save succeeded',
                      info(port, 'rdb_last_bgsave_status'), b'ok')
            if not run.oracle:
                # Loans end for new replies at once; those that are out come back as they are read.
                step('CONFIG SET zc-min 0', 'CONFIG', 'SET', 'zc-min', 0, compare=False)
                step('CONFIG SET zc-min back', 'CONFIG', 'SET', 'zc-min', 2048, compare=False)
        whole = drain(reader)
        reader.close()
        run.check(f'{label}: {name}: the reader gets its {REPLIES} values whole after all of it', whole, REPLIES)
        if not run.oracle and ok:
            with Resp(port) as c:
                deadline = time.monotonic() + 10
                while c.cmd('DEBUG', 'BORROWCOUNT') and time.monotonic() < deadline: time.sleep(.05)
                run.check(f'{label}: {name}: no loan is left when the reader is gone',
                          c.cmd('DEBUG', 'BORROWCOUNT'), 0)
                run.check(f'{label}: {name}: the server still serves', c.cmd('PING'), b'PONG')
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
    flushes = (('FLUSHALL',), ('FLUSHDB',), ('FLUSHALL', 'SYNC'))
    for binary, oracle in [(args.oracle, True), (args.binary, False)]:
        run = Run(args, binary, oracle)
        run.reference = reference
        legs = [('redis', 0, 16)] if oracle else itertools.product(('uring', 'epoll'), (0, 1), (1, 16))
        for engine, strict, databases in legs:
            if oracle:
                label, extra = 'redis', ['--dbfilename', 'flush_slow_reader.rdb']
            else:
                args.databases = databases
                label = f'{engine}-strict{strict}-db{databases}'
                extra = ['--net-io', engine, '--strict-order', str(strict), '--enable-debug-command', 'yes']
            for flush in flushes if oracle or (engine, strict, databases) == ('uring', 0, 16) else flushes[:1]:
                try:
                    rows = probe(run, label, extra, flush)
                    if oracle: reference[' '.join(flush)] = rows
                except Exception:
                    traceback.print_exc()
                    run.check(f'{label}: {" ".join(flush)}: completed every case', False, True)
        failures += run.finish()
    print(f'flush_slow_reader: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
