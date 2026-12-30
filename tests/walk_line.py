#!/usr/bin/env python3
"""A pass looks at the connections it serves, not at all that wait for their turn (docs/design/worker-scheduling.md).

  cost   One worker, many connections whose pipelines are all there at once. How many connections a
         pass looks at for each turn that it gives must not follow the number of connections.
  order  Nobody is served twice while another one waits: seen from the clients, each of which sends
         its next pipeline as soon as it has the replies to the last one.
  storm  Whatever happens to a connection that stands in line, nothing of it is lost, repeated or
         stuck: pipelines in pieces, CLIENT KILL, disconnects, CLIENT PAUSE and UNPAUSE, SWAPDB,
         settings that change, moves of shards. Each connection counts in a key of its own.
  paused A pause with many held connections: the worker sleeps, readers go on under PAUSE WRITE, and
         at the end everybody goes on.
  window A window full of commands that have all finished, its bytes just what one visit may receive, and
         more in the socket. Nothing else happens to the connection: every reply comes all the same.
"""
import argparse
from itertools import product
import random
from pathlib import Path
import resource
import select
import subprocess
import sys
import time
import traceback

from authfix import Resp, Run, Server
from conn_wait import Tls, cpu, frame

GET64 = frame('GET', 'k') * 64


def passes(c):
    """What the walk did so far: passes, connections looked at, turns given, refusals."""
    text = c.cmd('INFO', 'everything').decode()
    got = dict.fromkeys(('passes', 'looks', 'fresh_visits', 'deferred'), 0)
    for line in text.split('\r\n'):
        if line.startswith('pass_requests_thread_'):
            row = dict(x.split('=') for x in line.split(':', 1)[1].split(','))
            # An image from before the line has no `looks`: it looked at whoever it served or refused.
            row.setdefault('looks', int(row['fresh_visits']) + int(row['deferred']))
            for name in got: got[name] += int(row[name])
    return got


def many(server, n, connect=Resp):
    socks = [connect(server.port) for _ in range(n)]
    for s in socks: s.sock.settimeout(20)
    return socks


def cost(run, server, label):
    seen = {}
    with Resp(server.port) as c:
        c.sock.settimeout(20)
        for n in (60, 600):
            socks, spent = many(server, n), dict.fromkeys(('looks', 'fresh_visits'), 0)
            for _ in range(3):
                before = passes(c)
                c.sock.sendall(frame('DEBUG', 'SLEEP', '0.1'))   # the pipelines are all there when it ends
                for s in socks: s.sock.sendall(GET64)
                c.read()
                for s in socks:
                    for _ in range(64): s.read()
                after = passes(c)
                for name in spent: spent[name] += after[name] - before[name]
            seen[n] = round(spent['looks'] / max(1, spent['fresh_visits']), 1)
            for s in socks: s.__exit__()
    run.check(f'{label}: connections looked at per turn, with 60 and with 600 waiting', seen,
              lambda v: v[600] < 2 * v[60])


def order(run, server, label, n=300, batches=6):
    socks = many(server, n)
    poll = select.epoll()
    left, done, at = {}, [0] * n, [[[0] * n] for _ in range(n)]
    text = frame('PING') * 64
    need = len(b'+PONG\r\n') * 64
    with Resp(server.port) as c:
        c.sock.settimeout(20)
        before = passes(c)
        c.sock.sendall(frame('DEBUG', 'SLEEP', '0.1'))
        for i, s in enumerate(socks):
            s.sock.sendall(text)
            left[s.sock.fileno()] = [i, need]
            poll.register(s.sock.fileno(), select.EPOLLIN)
        twice, open_ = None, n
        while open_ and not twice:
            events = poll.poll(20)
            if not events:
                twice = 'a connection hangs'
                break
            ready = []
            for fd, _ in events:
                i, rest = left[fd]
                rest -= len(socks[i].sock.recv(rest))
                left[fd][1] = rest
                if not rest: ready.append(i)
            for i in ready: done[i] += 1
            for i in ready:
                # Since the last but one reply of this connection it has been served twice.
                if len(at[i]) >= 2 and done[i] >= 3:
                    waits = [d for d in range(n) if d != i and done[d] <= at[i][-2][d] < batches]
                    if waits: twice = f'{waits[0]} got nothing while {i} was served twice'
                at[i].append(list(done))
                if done[i] == batches:
                    poll.unregister(socks[i].sock.fileno())
                    open_ -= 1
                else:
                    left[socks[i].sock.fileno()][1] = need
                    socks[i].sock.sendall(text)
        c.read()
        run.check(f'{label}: {n} connections, {batches} pipelines each, nobody is served twice while another waits', twice, None)
        run.check(f'{label}: somebody was refused a turn', passes(c)['deferred'] - before['deferred'], lambda v: v > n)
    poll.close()
    for s in socks: s.__exit__()


def storm(run, server, label, rounds, connect=Resp, n=120, swap=True):
    r = random.Random(label)
    socks, count = many(server, n, connect), [0] * n
    happened = dict.fromkeys(('kill', 'gone', 'pause', 'swap', 'config', 'pieces'), 0)
    wrong = None
    with Resp(server.port) as c:
        c.sock.settimeout(20)
        ids = [s.cmd('CLIENT', 'ID') for s in socks]
        before = passes(c)
        for turn in range(rounds):
            if turn % 2: c.sock.sendall(frame('DEBUG', 'SLEEP', '0.01'))
            sent = [r.choice((1, 1, 8, 64, 64, 200)) for _ in socks]
            rest = []
            for i, s in enumerate(socks):
                data = frame('INCR', f'n{i}') * sent[i]
                cut = r.randrange(1, len(data)) if r.random() < .3 else len(data)
                s.sock.sendall(data[:cut])
                if cut < len(data): rest.append((s, data[cut:]))
            happened['pieces'] += len(rest)
            if turn % 2: c.read()
            dead = set()
            for _ in range(r.randrange(4)):
                what = r.random()
                if what < .3:
                    i = r.randrange(n)
                    if c.cmd('CLIENT', 'KILL', 'ID', ids[i]): dead.add(i)
                    happened['kill'] += 1
                elif what < .5:
                    c.cmd('CLIENT', 'PAUSE', r.randrange(1, 9), r.choice(('ALL', 'WRITE')))
                    if r.random() < .5: c.cmd('CLIENT', 'UNPAUSE')
                    happened['pause'] += 1
                elif what < .7 and swap:
                    c.cmd('SWAPDB', '1', '2')
                    happened['swap'] += 1
                else:
                    c.cmd('CONFIG', 'SET', 'slowlog-log-slower-than', r.randrange(10000, 20000))
                    happened['config'] += 1
            for i in range(n):
                if r.random() < .02 and i not in dead:
                    socks[i].__exit__()
                    dead.add(i)
                    happened['gone'] += 1
            for s, data in rest:
                try: s.sock.sendall(data)
                except OSError: pass
            for i, s in enumerate(socks):
                got = count[i]
                try:
                    for _ in range(sent[i]):
                        reply = s.read()
                        if reply != got + 1:
                            wrong = f'round {turn}: connection {i} got {reply!r} after {got}'
                            break
                        got += 1
                except TimeoutError:
                    wrong = f'round {turn}: connection {i} hangs behind {got}, of {count[i] + sent[i]}'
                except (OSError, AssertionError, ValueError):
                    if i not in dead: wrong = f'round {turn}: connection {i} was closed'
                if wrong: break
                if i in dead:
                    s.__exit__()
                    socks[i] = s = connect(server.port)
                    s.sock.settimeout(20)
                    ids[i] = s.cmd('CLIENT', 'ID')
                    now = c.cmd('GET', f'n{i}')
                    # What was accepted has run, each command once; what was not, is gone with the connection.
                    while (again := c.cmd('GET', f'n{i}')) != now: now = again
                    now = int(now or 0)
                    if not got <= now <= count[i] + sent[i]: wrong = f'round {turn}: key {i} is {now}, seen {got}, sent {count[i] + sent[i]}'
                    got = now
                count[i] = got
            if wrong: break
        run.check(f'{label}: {rounds} rounds, every reply once and in order', wrong, None)
        run.check(f'{label}: everything happened', happened, lambda v: all(k == 'swap' and not swap or v[k] for k in v))
        run.check(f'{label}: somebody was refused a turn', passes(c)['deferred'] - before['deferred'], lambda v: v > 0)
    for s in socks:
        try: s.__exit__()
        except OSError: pass


def paused(run, server, label, n=400):
    socks = many(server, n)
    with Resp(server.port) as c, Resp(server.port) as reader:
        c.sock.settimeout(20)
        reader.sock.settimeout(20)
        for mode in ('ALL', 'WRITE'):
            c.cmd('CLIENT', 'PAUSE', '1500', mode)
            for s in socks: s.sock.sendall(frame('SET', 'k', 'v') * 3)
            time.sleep(.3)
            before = sum(cpu(server).values())
            began = time.monotonic()
            if mode == 'WRITE':
                worst = 0
                for _ in range(100):
                    t = time.monotonic()
                    reader.cmd('GET', 'k')
                    worst = max(worst, time.monotonic() - t)
                run.check(f'{label}: a reader goes on beside {n} held writers', worst, lambda v: v < .5)
            time.sleep(.6)
            busy = (sum(cpu(server).values()) - before) / (time.monotonic() - began)
            run.check(f'{label}: {n} connections held by PAUSE {mode}, CPUs busy', round(busy, 2), lambda v: v < .3)
            got = [[s.read() for _ in range(3)] for s in socks]
            run.check(f'{label}: all of them go on after PAUSE {mode}', got, [[b'OK'] * 3] * n)
        # The first pause is over, a milder one begins before any worker has noticed.
        for s in socks: s.sock.sendall(frame('GET', 'k'))
        run.check(f'{label}: replies afterwards', [s.read() for s in socks], [b'v'] * n)
    for s in socks: s.__exit__()


def sized(size, name, key):
    """A command of three parts and just so many bytes; the length of the key makes up for the digits."""
    return next(x for pad in range(8) for n in range(size) if len(x := frame(name, key + 'x' * pad, 'v' * n)) == size)


def window(run, server, label):
    ends_at_once = [('SET', True), ('GETX', False), ('SET', False)]     # QUEUED, an error, and one that runs
    stood = []
    for (name, multi), size in product(ends_at_once, (64, 128, 256)):
        with Resp(server.port) as s:
            if multi: assert s.cmd('MULTI') == b'OK'
            s.sock.settimeout(3)
            s.sock.sendall(sized(size, name, 'k') * (64 * 30))
            try:
                for _ in range(64 * 30): s.read()
            except TimeoutError:
                stood.append(f'{"MULTI, " if multi else ""}{name} of {size} B')
    run.check(f'{label}: full windows with more in the socket, connections that stand still', stood, [])


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--rounds', type=int, default=60)
    p.add_argument('--cases', default='cost,order,storm,paused,window')
    p.add_argument('--legs', default='')
    args = p.parse_args()
    cases, cores = args.cases.split(','), args.cores
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (min(hard, max(soft, 8192)), hard))
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary)
    cert, key = args.output / 'cert.pem', args.output / 'key.pem'
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-subj', '/CN=localhost', '-days', '30',
                    '-keyout', key, '-out', cert], check=True, capture_output=True)
    tls = ['--tls-port', str(args.port + 1), '--tls-cert-file', str(cert), '--tls-key-file', str(key), '--tls-auth-clients', 'no']
    legs = [('uring', 16, []), ('epoll', 16, ['--net-io', 'epoll']), ('uring-db1', 1, []), ('epoll-db1', 1, ['--net-io', 'epoll']),
            ('strict', 16, ['--strict-order', '1']), ('strict-epoll-db1', 1, ['--strict-order', '1', '--net-io', 'epoll']),
            ('readlocal', 16, ['--read-local', '1']), ('reorder', 16, ['--reorder', '1']),
            ('clientlb', 16, ['--client-lb', '1']), ('always', 16, ['--appendonly', 'yes', '--appendfsync', 'always']),
            ('uring-tls', 16, tls), ('epoll-tls', 16, ['--net-io', 'epoll', *tls])]
    first = cores.replace('-', ',').split(',')[0]
    for label, args.databases, extra in legs:
        if args.legs and label not in args.legs.split(','): continue
        how = Tls if 'tls' in label else Resp
        try:
            one = [case for case in ('cost', 'order', 'paused', 'window') if case in cases and how is Resp and 'always' not in label]
            if one:
                args.cores = first       # one worker, whose pass can give one turn
                with Server(run, label + '-one', '1s', extra=extra + ['--enable-debug-command', 'yes']) as server:
                    if 'cost' in one: cost(run, server, label)
                    if 'order' in one: order(run, server, label)
                    if 'paused' in one: paused(run, server, label)
                    if 'window' in one: window(run, server, label)
            args.cores = cores
            if 'storm' in cases:
                with Server(run, label, '1s', extra=extra + ['--enable-debug-command', 'yes']) as server:
                    storm(run, server, label, args.rounds, how, swap=args.databases > 1)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed every case', False, True)
    failures = run.finish()
    print(f'walk_line: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
