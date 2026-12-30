#!/usr/bin/env python3
"""The system has no memory for more unsent replies: the client that holds the most is disconnected,
and the one that asks next is served (docs/design/reply-memory.md). The free memory is the fixture of
tests/reply_memory.py. Each case has one client with 120 MB of unread replies, in every way a client
can hold them, one with 40 MB, and one that asks for 30 MB when nothing is left."""
import argparse
import os
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server
from reply_memory import BULK, MB, RANGE, Machine, client, drain, fields, frame, outcome, seed

LIST = frame('LRANGE', 'list', 0, -1)
LINE = 'the system has no memory for more unsent replies'
LARGE, MIDDLE, ASKED = 120, 40, 30


class Reader:
    """A connection that sends and does not read, but for what `expect` names."""

    def __init__(self, port, name, tls=None):
        self.name, self.port = name, port
        self.s = socket.socket()
        self.s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
        self.s.settimeout(30)
        self.s.connect(('127.0.0.1', port + bool(tls)))
        if tls: self.s = tls.wrap_socket(self.s, server_hostname='localhost')
        self.ask(b'+OK\r\n', 'CLIENT', 'SETNAME', name)
        self.s.sendall(frame('DEBUG', 'IO-THREAD'))
        self.worker = self.s.recv(16)

    def ask(self, reply, *command):
        self.s.sendall(frame(*command))
        got = b''
        while len(got) < len(reply): got += self.s.recv(len(reply) - len(got))
        assert got == reply, (command, got)

    def send(self, data): self.s.sendall(data)

    def close(self): self.s.close()


def until(good, seconds=10):
    deadline = time.monotonic() + seconds
    while not good():
        if time.monotonic() > deadline: return False
        time.sleep(.02)
    return True


def held(port, name):
    row = client(port, name)
    return int(row[b'tot-mem']) if row else 0


# How the large one comes to hold its 120 MB.
def plain(c): c.send(LIST * LARGE)


def monitor(c):
    c.ask(b'+OK\r\n', 'MONITOR')
    feed(c, lambda other: other.cmd('PING', b'm' * MB))


def subscriber(c):
    c.send(frame('SUBSCRIBE', 'news'))
    c.s.recv(100)
    feed(c, lambda other: other.cmd('PUBLISH', 'news', b'm' * MB))


def feed(c, one):
    with Resp(c.port) as other:
        for _ in range(LARGE): one(other)


def tracking(c):
    c.send(frame('HELLO', 3) + frame('CLIENT', 'TRACKING', 'ON') + LIST * LARGE)


def transaction(c): c.send(frame('MULTI') + LIST * LARGE + frame('EXEC'))


def blocked(c): c.send(LIST * LARGE + frame('BLPOP', 'never', 0))


def in_exec(c):     # its replies are held, and the next EXEC runs while the choice is made
    c.send(LIST * LARGE + (frame('MULTI') + frame('GET', 'value') * 4 + frame('EXEC')) * 200)


KINDS = dict(plain=plain, monitor=monitor, subscriber=subscriber, tracking=tracking,
             transaction=transaction, blocked=blocked, in_exec=in_exec)


def case(run, label, server, machine, kind, exempt=(), tls=None, borrower=False):
    """Returns who went. `exempt` names the clients with CLIENT NO-EVICT ON. `borrower`: one more client,
    with 300 MB of unread replies that are values on loan. Closing it would give nothing back."""
    port = server.port
    machine.give(1024)
    time.sleep(.25)
    with Resp(port) as c: c.cmd('CONFIG', 'RESETSTAT')
    lines = (server.path / 'server.log').read_text().count(LINE)
    clients = [Reader(port, name, tls) for name in ('large', 'middle', 'asker')]
    large, middle, asker = clients
    if borrower: clients.append(Reader(port, 'borrower', tls))
    for c in clients:
        if c.name in exempt: c.ask(b'+OK\r\n', 'CLIENT', 'NO-EVICT', 'ON')
    try:
        KINDS[kind](large)
        middle.send(LIST * MIDDLE)
        if borrower: clients[-1].send(frame('GET', 'value') * 300)
        # Over TLS a connection has 95 of these replies, and then it takes no further command. They have the
        # size of their text: a long reply knows it beforehand, its buffer does not grow by doubling.
        full = until(lambda: held(port, 'large') > (.75 if tls else .9) * LARGE * MB and
                     held(port, 'middle') > .9 * MIDDLE * MB and
                     (not borrower or held(port, 'borrower') > 250 * MB))
        run.check(f'{label}: the replies are held', full, True)
        with Resp(port) as c: c.cmd('MEMORY', 'PURGE')   # what the allocator keeps would be room
        time.sleep(.3)
        machine.give(0)
        time.sleep(.3)
        asker.send(LIST * ASKED + frame('SET', 'asker:taken', 1))
        if len(exempt) == 2:            # nothing is left for CLIENT LIST either
            time.sleep(1)
            machine.give(1024)
            time.sleep(.2)
        got = outcome(port, 'asker')
        time.sleep(.2)
        gone = [c.name for c in clients if client(port, c.name) is None]
        machine.give(1024)          # INFO is a reply too
        time.sleep(.2)
        seen = dict(asker=got, gone=gone, count=int(fields(port)[b'client_reply_memory_disconnections']),
                    lines=(server.path / 'server.log').read_text().count(LINE) - lines,
                    remote=large.worker != asker.worker)
        if got == 'taken': seen['whole'] = drain(asker.s, RANGE, ASKED) == ASKED
        if borrower: seen['lent'] = drain(clients[-1].s, BULK, 300)
        if 'middle' not in gone:
            run.check(f'{label}: the replies of the middle one arrive whole', drain(middle.s, RANGE, MIDDLE), MIDDLE)
        if kind == 'plain' and 'large' not in gone:
            run.check(f'{label}: the replies of the large one arrive whole', drain(large.s, RANGE, LARGE), LARGE)
        return seen
    finally:
        for c in clients: c.close()
        with Resp(port) as c: c.cmd('DEL', 'asker:taken')
        until(lambda: client(port, 'large') is None)


def cases(run, label, extra, kinds, tls=None):
    root = run.path / (label + '-memory')
    machine = Machine(root)
    machine.give(4096)
    os.environ['TOMO_TEST_MEMORY_ROOT'] = str(root)
    remote = 0
    try:
        with Server(run, label, '1s', extra=extra) as server:
            port = server.port
            machine.pid = server.process.pid
            machine.give(4096)
            machine.start()
            seed(port)
            with Resp(port) as c:
                assert c.cmd('CONFIG', 'SET', 'client-output-buffer-limit', 'pubsub 0 0 0 normal 0 0 0') == b'OK'
            served = dict(asker='taken', whole=True, count=1, lines=1)

            def expect(name, wanted, **how):
                seen = case(run, f'{label}: {name}', server, machine, tls=tls, **how)
                far = seen.pop('remote')
                run.check(f'{label}: {name}', seen, wanted)
                return far
            for kind in kinds:
                remote += expect(f'the largest is {kind}', served | dict(gone=['large']), kind=kind)
            remote += expect('the largest has NO-EVICT: the next one goes', served | dict(gone=['middle']),
                             kind='plain', exempt=('large',))
            if not tls:                 # which copies every value
                remote += expect('a client that only borrows stays', served | dict(gone=['large'], lent=300),
                                 kind='plain', borrower=True)
            # Nobody may be asked to go: the one that asks is refused and closed, the rest stays.
            seen = case(run, f'{label}: only NO-EVICT is left', server, machine, 'plain', ('large', 'middle'), tls)
            run.check(f'{label}: only NO-EVICT is left', (seen['gone'], seen['count']), (['asker'], 1))
            # The limit for all clients and the shortage share the choice. Each counts its own.
            machine.give(1024)
            with Resp(port) as c: c.cmd('CONFIG', 'SET', 'maxmemory-clients', 60 * MB)
            c = Reader(port, 'over')
            c.send(LIST * LARGE)
            run.check(f'{label}: maxmemory-clients', until(lambda: client(port, 'over') is None), True)
            info = fields(port)
            run.check(f'{label}: maxmemory-clients: its own count',
                      (int(info[b'evicted_clients']), int(info[b'client_reply_memory_disconnections'])), (1, 1))
            c.close()
            with Resp(port) as c: c.cmd('CONFIG', 'SET', 'maxmemory-clients', 0)
            run.check(f'{label}: some of the largest were on another worker than the one that asked', remote > 0, True)
            run.check(f'{label}: no count went wrong', int(fields(port)[b'accounting_errors']), 0)
    finally:
        machine.over.set()
        del os.environ['TOMO_TEST_MEMORY_ROOT']


def certificate(path):
    path.mkdir()
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2', '-subj', '/CN=localhost',
                    '-keyout', path / 'key', '-out', path / 'crt'], check=True, capture_output=True)
    context = ssl.create_default_context(cafile=str(path / 'crt'))
    context.check_hostname = False
    return context, ['--tls-cert-file', str(path / 'crt'), '--tls-key-file', str(path / 'key'),
                     '--tls-ca-cert-file', str(path / 'crt'), '--tls-auth-clients', 'no']


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--only', help='one configuration')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary, False)
    for label, databases, extra, kinds in (
            ('default', 16, [], list(KINDS)), ('strict', 16, ['--strict-order', '1'], list(KINDS)),
            ('epoll', 16, ['--net-io', 'epoll'], list(KINDS)),
            ('db1-read-local', 1, ['--read-local', '1'], ['plain', 'in_exec']),
            ('tls', 16, ['--tls-port', str(args.port + 1)], ['plain', 'monitor', 'transaction'])):
        if args.only and args.only != label: continue
        args.databases, tls = databases, None
        if label == 'tls':
            tls, more = certificate(args.output / 'certificate')
            extra = extra + more
        try:
            cases(run, label, extra + ['--enable-debug-command', 'yes'], kinds, tls)
        except Exception:
            traceback.print_exc()
            run.check(f'{label}: completed', False, True)
    failures = run.finish()
    print(f'v13_clientmem_live: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
