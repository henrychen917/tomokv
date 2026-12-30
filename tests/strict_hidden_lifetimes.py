#!/usr/bin/env python3
"""Strict order: a lifetime ends while a command that found the key alive is decided and nobody can see it yet.

  strict_hidden_lifetimes.py --binary build/tomokv --cores 0-3 --port 23400 --output DIR

DEBUG STRICT-M-HOLD keeps the visible prefix where it is. A command finds k alive, writes another key and is decided.
Then the time of k is up. Whoever is told now that k is gone, and finds the other key as it was, contradicts the
command, which will come and has found k alive. After the hold everybody finds k gone.

The second part: a watched key ends, and an EXEC that only reads comes behind. Its first look finds the key gone, and that is
its answer. It took this for a change under its reads and started over, for ever when the owner of the key was the only one
to be asked (one database).
"""
import argparse
import sys
import time
from pathlib import Path

from _lib import Conn, info
from persist13_lib import Run, Server

TTL = 60  # milliseconds
SCRIPT = "local v=redis.call('GET',KEYS[1]) redis.call('INCR',KEYS[2]) return v"
BOTH = "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}"


def look(port, *command):
    """What a new connection is told."""
    c = Conn('127.0.0.1', port, timeout=0.4)
    try:
        return c.cmd(*command)
    except TimeoutError:
        return 'WAITS'
    finally:
        c.close()


def commands(k, other):
    """Each finds k alive and writes `other`, or k itself."""
    return [
        ('EXEC GET k, INCR', [('MULTI',), ('GET', k), ('INCR', other), ('EXEC',)]),
        ('EXEC GETSET k, INCR', [('MULTI',), ('GETSET', k, 'new'), ('INCR', other), ('EXEC',)]),
        ('script GET k, INCR', [('EVAL', SCRIPT, 2, k, other)]),
        ('COPY k', [('COPY', k, other, 'REPLACE')]),
        ('DEL k and another', [('DEL', k, other)]),
        ('RENAME k', [('RENAME', k, other)]),
        ('GETSET k', [('GETSET', k, 'new')]),
        ('PERSIST k', [('PERSIST', k)]),
    ]


def one(port, z, k, other, unit):
    """What readers are told behind the end of k, and what the command answers after the hold."""
    z.must('DEL', k)
    z.must('SET', other, 0)
    a, setter = Conn('127.0.0.1', port, timeout=20), Conn('127.0.0.1', port, timeout=20)
    try:
        z.must('DEBUG', 'STRICT-M-HOLD', 'on')
        try:
            setter.send('SET', k, 'v', 'PX', TTL)
            time.sleep(0.01)
            for command in unit: a.send(*command)
            time.sleep((TTL + 40) / 1000)
            told = [[look(port, 'GET', k), look(port, 'GET', other)], look(port, 'MGET', k, other),
                    look(port, 'EVAL_RO', BOTH, 2, k, other)]
        finally:
            z.must('DEBUG', 'STRICT-M-HOLD', 'off')
        setter.read()
        return told, [a.read() for _ in unit][-1]
    finally:
        a.close()
        setter.close()


def watched(server, k, other):
    """(what, the answer, tries) for each EXEC that did not say nil at its first try, behind a watched key that is over"""
    z, wrong = server.conn(20), []
    reads = {'GET k': [('GET', k)], 'GET other': [('GET', other)], 'MGET': [('MGET', k, other)], 'no command': [], 'PING': [('PING',)],
             'script': [('EVAL', "return redis.call('GET',KEYS[1])", 1, k)], 'LRANGE': [('LRANGE', other + ':l', 0, -1)]}
    for keys in ([k], [k, other], [k, *(f'none:{i}' for i in range(20))]):
        for name, commands in reads.items():
            c = Conn(z.host, z.port, timeout=2)
            while True:
                c.cmd('SET', k, 'v', 'PX', 5)
                c.cmd('WATCH', *keys)
                if c.cmd('EXISTS', k): break  # it was there when the watch began
                c.cmd('UNWATCH')
            time.sleep(.007)
            before = int(info(z, 'server')['strict_mkread_attempts'])
            for command in (('MULTI',), *commands): c.cmd(*command)
            try:
                answer = c.cmd('EXEC')
            except TimeoutError:
                answer = 'WAITS'
            tries = int(info(z, 'server')['strict_mkread_attempts']) - before
            if answer is not None or tries > 1: wrong.append((f'{name}, {len(keys)} watched', answer, tries))
            c.close()
    z.close()
    return wrong


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True)
    run = Run(args)
    for label, extra in (('ring', []), ('epoll, one database, local reads', ['--net-io', 'epoll', '--databases', '1', '--read-local', '1'])):
        with Server(run, label.split(',')[0], ['--shards', '16', '--strict-order', '1', '--enable-debug-command', 'yes', *extra]) as server:
            z = server.conn(20)
            port = args.port
            names = [f'life:{i}' for i in range(300)]
            places = z.must('DEBUG', 'SHARDS', *names)
            k = names[0]
            others = {'two workers': next(n for n, p in zip(names, places) if p[1] != places[0][1]),
                      'one shard': next(n for n, p in zip(names[1:], places[1:]) if p[0] == places[0][0])}
            for place, other in others.items():
                wrong, blind, left = {}, [], []
                for name, unit in commands(k, other):
                    told, answer = one(port, z, k, other, unit)
                    # It has found k alive (else the case shows nothing). Then nobody was told before that k is gone
                    # and has found the other key as it was.
                    if answer in (0, None) or isinstance(answer, Exception): blind.append((name, answer))
                    for pair in told:
                        if not isinstance(pair, list) or 'WAITS' in pair or pair[0] is None and pair[1] in (b'0', 0):
                            wrong.setdefault(name, []).append(pair)
                    if name not in ('EXEC GETSET k, INCR', 'GETSET k', 'PERSIST k') and look(port, 'EXISTS', k): left.append(name)
                run.check(f'{label}: keys in {place}: every command has found the key alive', blind, [])
                run.check(f'{label}: keys in {place}: whoever is told that a key has ended sees what found it alive', wrong, {})
                run.check(f'{label}: keys in {place}: the key is over when M goes on', left, [])
                run.check(f'{label}: keys in {place}: EXEC of reads behind a watched key that is over: nil, at the first try',
                          watched(server, k, other), [])
            z.close()
    return bool(run.finish('strict_hidden_lifetimes'))


if __name__ == '__main__':
    sys.exit(main())
