#!/usr/bin/env python3
"""What ends a transaction in Redis ends it here.

Four differences left a connection inside MULTI, or its keys watched, where Redis had ended the
transaction, and one queued what Redis refuses:

  EXEC refused before it ran (a wrong number of arguments, no permission, a busy script while the
      connection watches keys): the queue and the watches stayed. The next commands were QUEUED,
      MULTI was "nested", and a later transaction failed on the old watches.
  QUIT inside MULTI was queued instead of run.
  A command with an unknown subcommand, or a subcommand with a wrong number of arguments, was
      queued and failed inside EXEC while its neighbours ran. Redis refuses it when it is queued,
      and EXEC aborts.
  While a script is busy, DISCARD, UNWATCH and RESET of a connection with watches answered BUSY.

Every sequence is sent step by step to Redis 7.4 and to the candidate and each reply compared,
with the steps that show the state afterwards: PING (QUEUED or PONG), MULTI (nested or OK), and a
transaction on a key that another connection has written (nil if the watch is still there). The
sequences of the busy script run on a connection of every worker.

Known and left: WATCH while a script is busy answers BUSY (it has to reach the owners of its keys),
and PUBSUB inside EXEC answers an error of its own."""
import argparse
import itertools
import os
from pathlib import Path
import sys
import time
import traceback

from authfix import Run, Server, is_error

K, W = 'mends:k', 'mends:w'
# Steps: a list is a command of the connection under test. '@' in front: sent by another connection.
AFTER = [['PING'], ['MULTI'], ['SET', W, 'mine'], ['EXEC'], ['GET', W], ['DISCARD']]
PLAIN = {
    'EXEC with an argument': [['MULTI'], ['SET', K, 1], ['EXEC', 'now'], ['PING'], ['GET', K], ['EXEC'], ['DISCARD']],
    'EXEC with an argument, keys watched': [['WATCH', W], ['MULTI'], ['SET', K, 1], ['EXEC', 'now'], ['@SET', W, 'other'], *AFTER],
    'EXEC with an argument, keys watched, no MULTI': [['WATCH', W], ['EXEC', 'now'], ['@SET', W, 'other'], *AFTER],
    'other transaction commands with a wrong number of arguments': [
        ['MULTI'], ['SET', K, 1], ['MULTI', 'x'], ['DISCARD', 'x'], ['UNWATCH', 'x'], ['WATCH'], ['EXEC'], ['GET', K]],
    'QUIT inside MULTI': [['WATCH', W], ['MULTI'], ['SET', K, 1], ['QUIT'], ['PING'], ['@GET', K]],
    'QUIT and what follows it in one write': [['MULTI'], ['SET', K, 1], ['+', ['QUIT'], ['EXEC'], ['PING']], ['@GET', K]],
    'RESET inside MULTI': [['WATCH', W], ['MULTI'], ['SET', K, 1], ['RESET'], ['@SET', W, 'other'], *AFTER, ['@GET', K]],
    'subcommands that exist are queued and run': [
        ['SET', K, 'v'], ['MULTI'], ['CONFIG', 'GET', 'maxmemory-policy'], ['CLIENT', 'GETNAME'], ['SCRIPT', 'EXISTS', 'x'],
        ['OBJECT', 'ENCODING', K], ['FUNCTION', 'STATS'], ['MEMORY', 'USAGE', 'mends:none'], ['XINFO', 'STREAM', K],
        ['ACL', 'WHOAMI'], ['CLIENT', 'SETNAME', 'mends'], ['CLIENT', 'GETNAME'], ['EXEC']],
}
for words in (['CONFIG', 'NOSUCH'], ['CLIENT', 'NOSUCH'], ['SCRIPT', 'NOSUCH'], ['FUNCTION', 'NOSUCH'], ['MEMORY', 'NOSUCH'],
              ['XGROUP', 'NOSUCH', K], ['XINFO', 'NOSUCH', K], ['OBJECT', 'NOSUCH', K], ['COMMAND', 'NOSUCH'], ['ACL', 'NOSUCH'],
              ['PUBSUB', 'NOSUCH'], ['LATENCY', 'NOSUCH'], ['SLOWLOG', 'NOSUCH'],
              ['CLIENT', 'SETNAME'], ['CLIENT', 'KILL'], ['SCRIPT', 'EXISTS'], ['FUNCTION', 'DELETE'], ['OBJECT', 'ENCODING'],
              ['XINFO', 'STREAM'], ['XGROUP', 'CREATE', K], ['CONFIG', 'GET'], ['CONFIG', 'SET', 'maxmemory-policy'],
              ['MEMORY', 'USAGE'], ['ACL', 'SETUSER'], ['LATENCY', 'HISTORY'], ['COMMAND', 'COUNT', 'x']):
    PLAIN['queued: ' + ' '.join(words)] = [['MULTI'], ['SET', K, 1], words, ['PING'], ['EXEC'], ['GET', K], words]

# One user loses EXEC between MULTI and EXEC.
ACL = {
    'EXEC without permission': [['AUTH', 'mends', 'x'], ['MULTI'], ['SET', K, 1], ['@ACL', 'SETUSER', 'mends', '-exec'], ['EXEC'],
                                ['PING'], ['DISCARD'], ['GET', K], ['@ACL', 'SETUSER', 'mends', '+exec'], *AFTER],
    'EXEC without permission, keys watched': [
        ['AUTH', 'mends', 'x'], ['WATCH', W], ['MULTI'], ['SET', K, 1], ['@ACL', 'SETUSER', 'mends', '-exec'], ['EXEC'],
        ['PING'], ['@ACL', 'SETUSER', 'mends', '+exec'], ['@SET', W, 'other'], *AFTER],
}

# name -> (before the script is busy, while it is). Afterwards another connection writes W and AFTER follows.
BUSY = {
    'EXEC, keys watched': ([['WATCH', W], ['MULTI'], ['SET', K, 1]], [['EXEC']]),
    'EXEC, keys watched, no MULTI': ([['WATCH', W]], [['EXEC']]),
    'EXEC with an argument, keys watched': ([['WATCH', W], ['MULTI'], ['SET', K, 1]], [['EXEC', 'now']]),
    'EXEC behind a queued UNWATCH': ([['WATCH', W], ['MULTI']], [['UNWATCH'], ['EXEC']]),
    'EXEC, nothing watched': ([['MULTI'], ['SET', K, 1]], [['EXEC']]),
    'DISCARD, keys watched': ([['WATCH', W], ['MULTI'], ['SET', K, 1]], [['DISCARD']]),
    'DISCARD, keys watched, no MULTI': ([['WATCH', W]], [['DISCARD']]),
    'UNWATCH, keys watched': ([['WATCH', W]], [['UNWATCH']]),
    'RESET, keys watched, inside MULTI': ([['WATCH', W], ['MULTI'], ['SET', K, 1]], [['RESET']]),
    'RESET of a connection that once ran a transaction': ([['MULTI'], ['EXEC']], [['RESET']]),
    'QUIT, keys watched, inside MULTI': ([['WATCH', W], ['MULTI'], ['SET', K, 1]], [['QUIT']]),
}


def frame(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args)


def reply(c):
    try:
        return c.read()
    except AssertionError as exc:
        closed = exc.args and isinstance(exc.args[0], tuple) and exc.args[0][-1] == b''
        return 'closed' if closed else 'bad reply %r' % (exc.args,)
    except OSError as exc:
        return 'closed' if isinstance(exc, ConnectionError) else type(exc).__name__


def send(c, other, step):
    """The replies of one step."""
    try:
        if step[0] == '+':  # several commands in one write
            c.sock.sendall(b''.join(frame(*args) for args in step[1:]))
            return [reply(c) for _ in step[1:]]
        if isinstance(step[0], str) and step[0].startswith('@'):
            return ['@', other.cmd(step[0][1:], *step[1:])]
        c.sock.sendall(frame(*step))
        return [reply(c)]
    except OSError as exc:
        return ['closed' if isinstance(exc, ConnectionError) else type(exc).__name__]


def show(steps, got, expected):
    for step, a, b in zip(steps, got, expected or []):
        if a != b: return f'at {step}: candidate {str(a)[:160]}; Redis {str(b)[:160]}'
    return f'candidate {str(got)[:200]}; Redis {str(expected)[:200]}'


def plain(run, label, server, reference, cases):
    for name, steps in cases.items():
        with server.client() as other:
            assert other.cmd('FLUSHALL') == b'OK'
            c = server.client()
            got = [send(c, other, step) for step in steps]
            c.__exit__()
        if run.oracle:
            reference[name] = got
        else:
            if got != reference.get(name): print('  ', label, name, show(steps, got, reference.get(name)), flush=True)
            run.check(f'{label}: {name}', got == reference.get(name), True)


def workers_of(server, per):
    """Connections of every worker, or of the one Redis has."""
    by = {}
    count = len(os.sched_getaffinity(server.process.pid))
    for _ in range(64 * per * count):
        c = server.client()
        worker = c.cmd('DEBUG', 'IO-THREAD')
        by.setdefault(worker if isinstance(worker, int) else 0, []).append(c)
        if (not isinstance(worker, int) and len(by[0]) >= per) or \
                (len(by) == count and min(len(v) for v in by.values()) >= per):
            break
    return by


def busy(run, label, server, reference):
    with server.client() as other:
        assert other.cmd('FLUSHALL') == b'OK'
        pool = workers_of(server, len(BUSY))
        conns = {(name, worker): pool[worker].pop() for name in BUSY for worker in sorted(pool)}
        got = {key: [send(c, other, step) for step in BUSY[key[0]][0]] for key, c in conns.items()}
        holder = server.client()
        holder.sock.settimeout(10)
        holder.sock.sendall(frame('EVAL', 'while true do end', 0))
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            with server.client() as probe:
                if is_error(probe.cmd('PING'), 'BUSY'): break
            time.sleep(.02)
        for key, c in conns.items():
            got[key] += [send(c, other, step) for step in BUSY[key[0]][1]]
        with server.client() as killer:
            run.check(f'{label}: the busy script is killed', killer.cmd('SCRIPT', 'KILL'), b'OK')
        reply(holder)
        holder.__exit__()
        for key, c in conns.items():
            assert other.cmd('SET', W, 'other') == b'OK'
            got[key] += [send(c, other, step) for step in AFTER]
            c.__exit__()
        for conns_left in pool.values():
            for c in conns_left: c.__exit__()
    for (name, worker), replies in got.items():
        if run.oracle:
            reference['busy: ' + name] = replies
            continue
        expected = reference.get('busy: ' + name)
        if replies != expected:
            print('  ', label, 'worker', worker, name, show(BUSY[name][0] + BUSY[name][1] + AFTER, replies, expected), flush=True)
        run.check(f'{label}: worker {worker}: while a script is busy: {name}', replies == expected, True)


def probe(run, label, extra, reference):
    with Server(run, label, '1s', extra=extra + ['--enable-debug-command', 'yes']) as server:
        with server.client() as c:
            assert c.cmd('CONFIG', 'SET', 'busy-reply-threshold', '50') == b'OK'
        # Before any user exists: with ACL rules a subcommand is looked up for its permission,
        # and the unknown ones were refused there already.
        plain(run, label, server, reference, PLAIN)
        busy(run, label, server, reference)
        with server.client() as c:
            assert c.cmd('ACL', 'SETUSER', 'mends', 'on', 'nopass', '~*', '&*', '+@all') == b'OK'
        plain(run, label, server, reference, ACL)
        plain(run, label, server, reference, {name + ', with ACL rules': steps for name, steps in PLAIN.items()})
        run.check(f'{label}: the server runs', server.process.poll(), None)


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
                probe(run, label, extra, reference)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'multi_ends: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
