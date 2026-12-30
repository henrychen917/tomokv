#!/usr/bin/env python3
"""A connection that cannot go on costs its worker nothing, and what it waits for wakes it.

  prefix   A pipelined command that must wait for the command before it. While that one (a script)
           runs on another worker, the connection's own worker must sleep: the CPU time of the
           process stays that of one thread. Same replies as Redis 7.4.
  blocked  The same work with and without a crowd of blocked clients, in CPU time of the server.
           Before the repair every pass looked at every blocked connection.
  wake     Nothing may be lost: a connection that has left its worker's walk hangs for good if its
           wake is missing. Rounds of short predecessors race the wait in the parser, under
           `appendfsync always` too, where a command that has run still waits for the log. Blocked
           clients end by data, deadline, UNBLOCK, KILL and disconnect, with input behind the block.
  awake    Commands over several keys whose parts are with other workers keep their worker awake for
           a moment, because the parts come back sooner than a wake-up takes. Commands on one key do not.
  beat     How often a worker wakes up for its clients follows from its own clients. dynamic-hz
           doubled it on every worker once the whole server had 200 clients per beat.
"""
import argparse
import itertools
import os
from pathlib import Path
import re
import resource
import socket
import ssl
import subprocess
import sys
import time
import traceback

from authfix import Resp, Run, Server

SPIN = 'local x=0 for i=1,%d do x=x+i end return 1'
TAILS = {
    'DBSIZE': [('DBSIZE',)],
    'KEYS': [('KEYS', 'none')],
    'FLUSHDB': [('FLUSHDB',)],
    'SELECT': [('SELECT', '0')],
    'MULTI': [('MULTI',), ('GET', 'o'), ('EXEC',)],
    'PUBLISH, GET': [('PUBLISH', 'ch', 'm'), ('GET', 'o')],
    'WAIT': [('WAIT', '0', '0')],
    'EVAL without keys': [('EVAL', 'return 1', '0')],
    'SCRIPT EXISTS': [('SCRIPT', 'EXISTS', 'abc')],
    'BLPOP': [('BLPOP', 'nolist', '0.01')],
    'DEL of four': [('DEL', 'a1', 'b2', 'c3', 'd4')],
    'RENAME': [('SET', 'rsrc', '1'), ('RENAME', 'rsrc', 'rdst')],
    'SUNIONSTORE': [('SUNIONSTORE', 'sdst', 's1', 's2')],
    'CONFIG GET': [('CONFIG', 'GET', 'maxmemory-policy')],
    'RANDOMKEY': [('FLUSHALL',), ('RANDOMKEY',)],
    'XREAD BLOCK': [('XREAD', 'BLOCK', '10', 'STREAMS', 'nostream', '$')],
    'DEBUG SLEEP': [('DEBUG', 'SLEEP', '0')],
    'XREAD': [('XREAD', 'STREAMS', 'nostream', '0')],
    'SINTER of the same key': [('SINTER', *(f'k{i}' for i in range(6)))],
    'MGET of the same key': [('MGET', *(f'k{i}' for i in range(6)))],
    'SORT': [('SORT', 'nolist')],
}


class Tls(Resp):
    def __init__(self, port):
        super().__init__(port + 1)
        self.file.close()
        self.sock = CONTEXT.wrap_socket(self.sock)
        self.file = self.sock.makefile('rb')


CONTEXT = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
CONTEXT.check_hostname, CONTEXT.verify_mode = False, ssl.CERT_NONE


def frame(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n%s\r\n' % (len(a), a) for a in args)


def cpu(server):
    """CPU seconds of every thread, from the scheduler's nanosecond clock."""
    root, spent = Path(f'/proc/{server.process.pid}/task'), {}
    for task in root.iterdir():
        spent[task.name] = int((task / 'schedstat').read_text().split()[0]) / 1e9
    return spent


def pipeline(c, commands):
    c.sock.sendall(b''.join(frame(*command) for command in commands))
    return [c.read() for _ in commands]


def prefix(run, server, label, loops, connect=Resp):
    rows = {}
    for name, tail in TAILS.items():
        worst = 0
        for attempt in range(6):  # the script's owner and the connection's worker must differ
            with connect(server.port) as c:
                before = cpu(server)
                rows[name] = pipeline(c, [('EVAL', SPIN % loops, '1', f'k{attempt}')] + tail)
                spent = [t - before.get(tid, 0) for tid, t in cpu(server).items()]
            worst = max(worst, sum(spent) / max(spent))
        if run.oracle: continue
        run.check(f'{label}: Redis replies for {name}', rows[name], run.reference.get(name))
        run.check(f'{label}: one busy thread while {name} waits', round(worst, 2), lambda v: v < 1.5)
    return rows


def crowd(port, n, *command):
    data, socks = frame(*command), []
    for _ in range(n):
        s = socket.create_connection(('127.0.0.1', port), timeout=20)
        s.sendall(data)
        socks.append(s)
    return socks


def info(c, name):
    text = c.cmd('INFO')
    return int(text.split(b'\n%s:' % name.encode(), 1)[1].split(b'\r', 1)[0])


def until(what, limit=20):
    end = time.monotonic() + limit
    while time.monotonic() < end:
        if what(): return True
        time.sleep(.02)
    return False


def work(server, c):
    before = sum(cpu(server).values())
    for i in range(1500):
        c.cmd('GET', f'key{i % 50}')
    return sum(cpu(server).values()) - before


def blocked(run, server, label, n=3000):
    with Resp(server.port) as c:
        base = min(work(server, c) for _ in range(3))
        for command in (('BLPOP', 'nolist', '0'), ('XREAD', 'BLOCK', '0', 'STREAMS', 'nostream', '$'),
                        ('BLMOVE', 'nosrc', 'nodst', 'LEFT', 'RIGHT', '0'), ('WAIT', '1', '0')):
            socks = crowd(server.port, n, *command)
            name = f'{label}: {n} clients in {command[0]}'
            run.check(name + ' are blocked', until(lambda: info(c, 'blocked_clients') == n), True)
            with_crowd = min(work(server, c) for _ in range(3))
            run.check(name + ' add no work to a pass', round(with_crowd / base, 2), lambda v: v < 2)
            for s in socks: s.close()
            run.check(name + ' are gone after a disconnect',
                      until(lambda: info(c, 'blocked_clients') == 0), True)


def wake(run, server, label, rounds, connect=Resp):
    with connect(server.port) as c, connect(server.port) as other:
        c.sock.settimeout(20)
        lost = None
        tails = [t for name, t in TAILS.items() if name not in ('BLPOP', 'XREAD BLOCK', 'WAIT')]
        try:
            for i in range(rounds):
                # The end of the predecessor sweeps over the moment the parser gives up.
                head = [('EVAL', SPIN % (i * 37 % 4000), '1', f'k{i % 16}'), ('SET', f'k{i % 13}', i)]
                pipeline(c, (head[:1 + i % 2] + tails[i % len(tails)]) * 2)
            for i in range(rounds):
                other.sock.sendall(frame('BLPOP', 'wl', '0') + frame('SET', 'behind', i) + frame('DBSIZE'))
                if i % 3 == 0: time.sleep(.0005)
                c.cmd('RPUSH', 'wl', i)
                got = [other.read() for _ in range(3)]
                if got[0] != [b'wl', str(i).encode()] or got[1] != b'OK':
                    lost = (i, got)
                    break
        except (OSError, AssertionError) as exc:
            lost = repr((i, exc))
        run.check(f'{label}: {rounds} rounds without a lost wake', lost, None)
    n = 64
    with Resp(server.port) as c:
        for command in (('BLPOP', 'nolist', '0.2'), ('WAIT', '1', '200'),
                        ('BLMOVE', 'nosrc', 'nodst', 'LEFT', 'RIGHT', '0.2')):
            socks = crowd(server.port, n, *command)
            for s in socks: s.sendall(frame('PING'))
            answers = set()
            for s in socks:
                data = b''
                try:
                    while not data.endswith(b'+PONG\r\n'):
                        part = s.recv(4096)
                        if not part: break
                        data += part
                except OSError: pass
                answers.add(data)
                s.close()
            run.check(f'{label}: the deadline of {command[0]} ends every wait', sorted(answers),
                      [(b':0\r\n' if command[0] == 'WAIT' else b'*-1\r\n') + b'+PONG\r\n'])
        for how in ('UNBLOCK', 'KILL'):
            ends = []
            for _ in range(20):
                with Resp(server.port) as w:
                    w.sock.settimeout(10)
                    me = w.cmd('CLIENT', 'ID')
                    w.sock.sendall(frame('BLPOP', 'nolist', '0') + frame('PING'))
                    until(lambda: info(c, 'blocked_clients') == 1)
                    if how == 'UNBLOCK': c.cmd('CLIENT', 'UNBLOCK', me)
                    else: c.cmd('CLIENT', 'KILL', 'ID', me)
                    try: ends.append((w.read(), w.read()))
                    except socket.timeout: ends.append('hangs')
                    except (OSError, AssertionError, EOFError, ValueError, IndexError): ends.append('closed')
            run.check(f'{label}: CLIENT {how} ends every wait', ends,
                      [(None, b'PONG') if how == 'UNBLOCK' else 'closed'] * 20)


def awake(run, server, label, n=1500):
    def looks(c):
        return sum(int(x) for x in re.findall(rb'awake_passes=(\d+)', c.cmd('INFO', 'everything')))
    with Resp(server.port) as c:
        keys = [f'w{i}' for i in range(16)]
        for key in keys: c.cmd('SET', key, '1')
        for command, some in ((('GET', keys[0]), False), (('MGET', *keys), True), (('GET', keys[1]), False),
                              (('MSET', *(x for key in keys for x in (key, '2'))), True), (('SET', keys[2], '3'), False)):
            before = looks(c)
            for i in range(n): c.cmd(*command)
            if some or 'strict' not in label:  # in strict order one key can have a line, too
                run.check(f'{label}: {command[0]} keeps its worker awake for a moment: {some}', looks(c) - before > 0, some)


def beat(run, server, label, n=3000):
    """INFO `hz` goes by all clients, as in Redis; a worker with a quarter of them has 75 per beat."""
    def switches():
        return sum(int(line.split()[1]) for task in Path(f'/proc/{server.process.pid}/task').iterdir()
                   for line in (task / 'status').read_text().splitlines()
                   if line.startswith('voluntary_ctxt_switches'))

    def rate(c, dynamic):
        c.cmd('CONFIG', 'SET', 'dynamic-hz', dynamic)
        time.sleep(.5)
        before = switches()
        time.sleep(3)
        return switches() - before

    with Resp(server.port) as c:
        socks = crowd(server.port, n, 'PING')
        for s in socks: s.recv(16)
        c.cmd('CONFIG', 'SET', 'timeout', '3600')  # something for the beat to do
        c.cmd('CONFIG', 'SET', 'hz', '14')  # 214 clients per beat; 28 beats beside the 20 naps of an idle worker
        fixed, dynamic = min(rate(c, 'no') for _ in range(2)), min(rate(c, 'yes') for _ in range(2))
        run.check(f'{label}: INFO hz with {n} clients', info(c, 'hz'), 28)
        run.check(f'{label}: wake-ups of workers with {n // 4} idle clients each, dynamic-hz on/off',
                  round(dynamic / max(fixed, 1), 2), lambda v: v < 1.1)
        for s in socks: s.close()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--rounds', type=int, default=300)
    p.add_argument('--loops', type=int, default=8000000)
    p.add_argument('--cases', default='prefix,blocked,wake,awake')
    args = p.parse_args()
    cases = args.cases.split(',')
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (min(hard, max(soft, 8192)), hard))
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    failures = 0
    run = Run(args, args.oracle, True)
    reference = {}
    if 'prefix' in cases:
        with Server(run, 'redis', 'redis', extra=['--enable-debug-command', 'yes']) as server:
            reference = prefix(run, server, 'redis', 1000)
    failures += run.finish()
    run = Run(args, args.binary)
    run.reference = reference
    legs = [(f'{engine}-strict{strict}-db{databases}', databases,
             ['--net-io', engine, '--strict-order', str(strict)])
            for engine, strict, databases in itertools.product(('uring', 'epoll'), (0, 1), (1, 16))]
    legs += [('uring-readlocal', 1, ['--read-local', '1']),
             ('uring-always', 16, ['--appendonly', 'yes', '--appendfsync', 'always']),
             ('uring-strict-always', 1, ['--appendonly', 'yes', '--appendfsync', 'always', '--strict-order', '1'])]
    cert, key = args.output / 'cert.pem', args.output / 'key.pem'
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-subj', '/CN=localhost', '-days', '30',
                    '-keyout', key, '-out', cert], check=True, capture_output=True)
    legs += [(f'{engine}-tls', 1, ['--net-io', engine, '--tls-port', str(args.port + 1), '--tls-cert-file', str(cert),
                                   '--tls-key-file', str(key), '--tls-auth-clients', 'no']) for engine in ('uring', 'epoll')]
    if cases == ['beat']: legs = [leg for leg in legs if leg[0] in ('uring-strict0-db1', 'epoll-strict0-db16')]
    for label, args.databases, extra in legs:
        try:
            with Server(run, label, '1s', extra=extra + ['--enable-debug-command', 'yes']) as server:
                how = Tls if 'tls' in label else Resp
                if 'prefix' in cases: prefix(run, server, label, args.loops, how)
                if 'blocked' in cases and 'always' not in label and how is Resp: blocked(run, server, label)
                if 'wake' in cases: wake(run, server, label, args.rounds, how)
                if 'awake' in cases and how is Resp and 'readlocal' not in label: awake(run, server, label)
                if 'beat' in cases: beat(run, server, label)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed every case', False, True)
    failures += run.finish()
    print(f'conn_wait: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
