#!/usr/bin/env python3
"""The commands a worker runs itself while a script is busy.

Past `busy-reply-threshold` every worker answers BUSY, except to the commands Redis lets through:
AUTH, HELLO, the two KILLs, FUNCTION STATS, the SHUTDOWN forms that do not save, and QUIT and
RESET. The worker that holds the script runs them from inside the script, every other worker from
its ordinary pass. QUIT ended the server there with SIGSEGV at the connection's next visit: its
handler marks the connection closing, which forgets that the command was already consumed, and the
pass consumed it a second time.

Every case is sent on a connection of each worker, so both passes see it. Asked of each: the replies
of Redis 7.4, the connection left as Redis leaves it (closed, or answering PING), and a server that
still runs and answers a fresh connection. A last busy script is ended by SHUTDOWN NOSAVE and the
process must exit 0."""
import argparse
import itertools
import os
from pathlib import Path
import re
import socket
import sys
import time
import traceback

from authfix import Run, Server, is_error

SPIN = 'while true do end'
LIBRARY = "#!lua name=busyserved\nredis.register_function('busyserved_spin', function(keys, args) while true do end end)\n"


def frame(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args)


# name -> (what is written, one item per write; how many replies; whether the server closes).
# What follows a QUIT in the same write is never read: one reply, then the end of the stream.
CASES = {
    'RESET': ([frame('RESET')], 1, False),
    'HELLO 3': ([frame('HELLO', '3')], 1, False),
    'HELLO 2': ([frame('HELLO', '2')], 1, False),
    'HELLO with an unsupported version': ([frame('HELLO', '9')], 1, False),
    'AUTH without a password set': ([frame('AUTH', 'nobody')], 1, False),
    'SHUTDOWN ABORT': ([frame('SHUTDOWN', 'ABORT')], 1, False),
    'SHUTDOWN with an unknown word': ([frame('SHUTDOWN', 'SOMEHOW')], 1, False),
    'FUNCTION STATS': ([frame('FUNCTION', 'STATS')], 1, False),
    'the KILL of the other kind': (None, 1, False),  # filled per period
    'PING': ([frame('PING')], 1, False),
    'CLIENT ID': ([frame('CLIENT', 'ID')], 1, False),
    'a read and a write': ([frame('GET', 'busyserved:k') + frame('SET', 'busyserved:k', 'v')], 2, False),
    'wrong arity': ([frame('GET')], 1, False),
    'MULTI and DISCARD': ([frame('MULTI') + frame('DISCARD')], 2, False),
    'EXEC of a queued PING': ([frame('MULTI') + frame('PING') + frame('EXEC')], 3, False),
    'QUIT': ([frame('QUIT')], 1, True),
    'QUIT as an inline command': ([b'QUIT\r\n'], 1, True),
    'QUIT with an argument': ([frame('QUIT', 'now')], 1, True),
    'QUIT with a PING behind it': ([frame('QUIT') + frame('PING')], 1, True),
    'QUIT behind a PING': ([frame('PING') + frame('QUIT')], 2, True),
    'QUIT in two writes': ([b'*1\r\n$4\r\nQU', b'IT\r\n'], 1, True),
    'QUIT inside MULTI': ([frame('MULTI') + frame('QUIT')], 2, True),
}


def reply(c):
    """One reply, or why there is none."""
    try:
        return c.read()
    except AssertionError as exc:
        missing = exc.args and isinstance(exc.args[0], tuple) and exc.args[0][-1] == b''
        return 'closed' if missing else 'bad reply %r' % (exc.args,)
    except socket.timeout:
        return 'no reply'
    except OSError as exc:
        return 'closed' if isinstance(exc, ConnectionError) else type(exc).__name__


def comparable(value):
    """Replies as Redis and TomoKV can agree on them: HELLO names the server and the connection,
    FUNCTION STATS and an error of a killed script carry times, digests and lines."""
    if isinstance(value, list):
        if value[:2] in ([b'server', b'redis'], ['server', 'redis']):
            return ['HELLO', value[value.index(b'proto') + 1]]
        if value and value[0] == b'running_script':
            running = value[1]
            if isinstance(running, list):
                running = [b'<ms>' if i and running[i - 1] == b'duration_ms' else x
                           for i, x in enumerate(running)]
            return [b'running_script', running]
        return [comparable(v) for v in value]
    if isinstance(value, dict):
        return {'error': re.sub(r'script: [0-9a-f]{40}', 'script: <sha>', value['error'])}
    return value


class Pool:
    """Connections of every worker, placed before the busy period: DEBUG answers BUSY in it."""

    def __init__(self, server, candidate, per):
        self.by = {}
        if not candidate:
            self.by[0] = [server.client() for _ in range(per)]
            return
        # At most one worker per CPU the server may use. New connections go to them in turn.
        workers = len(os.sched_getaffinity(server.process.pid))
        for _ in range(64 * per * workers):
            c = server.client()
            self.by.setdefault(c.cmd('DEBUG', 'IO-THREAD'), []).append(c)
            if len(self.by) == workers and min(len(v) for v in self.by.values()) >= per:
                break
        short = {w: len(v) for w, v in self.by.items() if len(v) < per}
        assert not short, ('too few connections on a worker', workers, short)

    def take(self, worker):
        return self.by[worker].pop()

    def close(self):
        for conns in self.by.values():
            for c in conns:
                c.__exit__()


def wait_busy(server):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        with server.client() as c:
            if is_error(c.cmd('PING'), 'BUSY'):
                return True
        time.sleep(.02)
    return False


def period(run, server, label, function, candidate, rows):
    """One busy script, every case on every worker, the kill, and what the connections are then."""
    kind = 'function' if function else 'script'
    alive = lambda: server.process.poll() is None
    pool = Pool(server, candidate, len(CASES))
    holder = server.client()
    holder.sock.settimeout(10)
    holder.sock.sendall(frame('FCALL', 'busyserved_spin', '0') if function else frame('EVAL', SPIN, '0'))
    run.check(f'{label}: the {kind} becomes busy', wait_busy(server), True)
    other_kill = frame('SCRIPT', 'KILL') if function else frame('FUNCTION', 'KILL')
    open_conns = []
    for name, (writes, count, closes) in CASES.items():
        for worker in sorted(pool.by):
            c = pool.take(worker)
            try:
                for i, chunk in enumerate(writes or [other_kill]):
                    if i: time.sleep(.05)
                    c.sock.sendall(chunk)
                got = [comparable(reply(c)) for _ in range(count)]
            except OSError as exc:
                got = [type(exc).__name__]
            key = f'{kind}, {name}'
            if run.oracle:
                rows[key] = got
            else:
                run.check(f'{label}: worker {worker}: {key}: replies of Redis', got, rows.get(key))
            open_conns.append((name, worker, c, closes))
            if not alive():
                run.check(f'{label}: worker {worker}: {key}: the server runs', False, True)
                return False
    with server.client() as c:
        killed = c.cmd('FUNCTION' if function else 'SCRIPT', 'KILL')
    run.check(f'{label}: the {kind} is killed', killed, b'OK')
    run.check(f'{label}: the killed {kind} answers its caller', comparable(reply(holder)),
              lambda v: is_error(v, 'ERR') and 'killed' in v['error'])
    holder.__exit__()
    for name, worker, c, closes in open_conns:
        if closes:
            c.sock.settimeout(3)
            run.check(f'{label}: worker {worker}: {kind}, {name}: the connection ends', reply(c), 'closed')
        else:
            run.check(f'{label}: worker {worker}: {kind}, {name}: the connection answers',
                      c.cmd('PING') if alive() else 'server gone', b'PONG')
        c.__exit__()
    pool.close()
    try:
        with server.client() as c:
            fresh = c.cmd('PING')
    except (OSError, AssertionError) as exc:
        fresh = repr(exc)
    run.check(f'{label}: a fresh connection is answered after the {kind}', fresh, b'PONG')
    return alive()


def probe(run, label, extra):
    rows = run.reference
    candidate = not run.oracle
    with Server(run, label, '1s', extra=extra + ['--enable-debug-command', 'yes']) as server:
        with server.client() as c:
            assert c.cmd('CONFIG', 'SET', 'busy-reply-threshold', '50') == b'OK'
            assert c.cmd('FUNCTION', 'LOAD', LIBRARY) == b'busyserved'
        for function in (False, True):
            if not period(run, server, label, function, candidate, rows): return
        # The last one is not killed: SHUTDOWN NOSAVE ends the server from another connection.
        holder = server.client()
        holder.sock.sendall(frame('EVAL', SPIN, '0'))
        run.check(f'{label}: the last script becomes busy', wait_busy(server), True)
        with server.client() as c:
            c.sock.sendall(frame('SHUTDOWN', 'NOSAVE'))
            try:
                code = server.process.wait(timeout=8)
            except Exception:
                code = 'still running'
        run.check(f'{label}: SHUTDOWN NOSAVE during a busy script exits 0', code, 0)
        holder.__exit__()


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
        legs = [None] if oracle else itertools.chain(
            itertools.product(('uring', 'epoll'), (0, 1), (1, 16), (0,)), [('uring', 0, 16, 1), ('epoll', 1, 16, 1)])
        for leg in legs:
            if oracle:
                label, extra = 'redis', []
            else:
                engine, strict, databases, read_local = leg
                args.databases = databases
                label = f'{engine}-strict{strict}-db{databases}-rl{read_local}'
                extra = ['--net-io', engine, '--strict-order', str(strict), '--read-local', str(read_local)]
            try:
                probe(run, label, extra)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'busy_served: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
