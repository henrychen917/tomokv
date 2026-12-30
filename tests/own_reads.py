#!/usr/bin/env python3
"""A read covers what its connection has seen: every state that an earlier command of it has made or found.

One client writes a growing number to k0 and k1 with MSET, so both always hold the same one. Another client
sends a command that writes, or looks at the newest state to decide whether to, and that tells the number
it has found on k0. Right behind it, in the same pipeline, come reads. None of them may show an older number,
and MGET has to show the same one twice: whoever has seen a half of an MSET sees the other half as well. A read
with a cut from before the first command ran fails both. A third client writes other keys all the time, which
holds the watermark back.

k0 is on one worker, k1, k4 and k5 on others, k2 and k3 in the shard of k0."""
import argparse
from pathlib import Path
import random
import sys
import threading
import time
import traceback

from authfix import Run, Server
from step_sleep import connect_off, owned_keys
from versions_kept import frame, pipeline, stat

LOOK = "return redis.call('GET',KEYS[1])"


def patterns(k0, k1, k2, k3, k4, k5):
    """name: commands. What each says about k0, or about k0 and k1: a number, a pair, or a transaction's list."""
    both, one = ('MGET', k0, k1), ('GET', k0)
    return {
        'INCRBY, MGET': [('INCRBY', k0, 0), both],
        'INCRBY, MGET, GET': [('INCRBY', k0, 0), both, one, ('INCRBY', k0, 0), one, both],
        'SET NX GET, GET, MGET': [('SET', k0, 'never', 'NX', 'GET'), one, both],
        # They look at k0 and write elsewhere, in its shard or in another one.
        'COPY, GET, MGET': [('COPY', k0, k2, 'REPLACE'), ('GET', k2), one, both],
        'COPY, MGET in the shard': [('COPY', k0, k2, 'REPLACE'), ('GET', k2), ('MGET', k0, k0)],
        'COPY to another shard, GET, MGET': [('COPY', k0, k4, 'REPLACE'), ('GET', k4), one, both],
        'BITOP, GET, MGET': [('BITOP', 'OR', k2, k0, k3), ('GET', k2), one, both],
        'EXEC that writes, MGET, GET': [('MULTI',), one, ('SET', k4, 1), ('EXEC',), both, one],
        'EXEC that reads, MGET, GET': [('MULTI',), one, ('GET', k1), ('EXEC',), both, one],
        'EVAL of one key, GET, EVAL_RO, MGET': [('EVAL', LOOK, 1, k0), one, ('EVAL', LOOK, 1, k0), ('EVAL_RO', LOOK, 1, k0), both],
        'EVAL in one shard, GET, MGET': [('EVAL', LOOK, 2, k0, k2), one, both],
        'EVAL, GET, MGET': [('EVAL', LOOK, 2, k0, k1), one, both],
        'EVAL_RO, GET, MGET': [('EVAL_RO', LOOK, 2, k0, k1), one, both],
        # What the connection has seen of another key says nothing about k0: GET must not run ahead of MGET.
        'another key, GET, MGET': [('INCRBY', k5, 1), one, both, ('INCRBY', k5, 1), one, both],
        'INCRBY, MGET in the shard, MGET': [('INCRBY', k0, 0), ('MGET', k0, k0), both, one],
    }


def shown(commands, replies, other):
    """The numbers of k0 and k1 in the order in which they were shown: (k0, k1 or None)."""
    for command, reply in zip(commands, replies):
        if command[0] in ('MULTI', 'COPY', 'BITOP') or reply == b'QUEUED' or command[1:2] == (other,): continue
        if command[0] == 'MGET': yield int(reply[0]), int(reply[1])
        elif command[0] == 'EXEC': yield int(reply[0]), None
        else: yield int(reply), None


def wrong(commands, replies, other):
    last = 0
    for first, second in shown(commands, replies, other):
        if first < last or second not in (None, first): return True
        last = first
    return False


def fallback(server, workers):
    """Change the pair after parsing and before the first local copy.

    The reader holds the pass cut. The new MSET therefore stays on the pending
    filter. Its ticket can be confirmed by the scatter, ahead of both GETs'
    original stamps. A following EXPIRE must not move these reads at parse time.
    """
    names = ('read_local_mget_fallback_atomic_pending', 'read_local_mget_fallback_context_route',
             'read_local_mget_fallback_inflight_write')
    with server.client() as ctl:
        for attempt in range(3):
            a, b = (owned_keys(ctl, worker, 10)[-1 - attempt] for worker in workers[:2])
            for key in (a, b):
                assert ctl.cmd('SET', key, 1) == b'OK'
            commands = [('MGET', a, b), ('GET', b), ('MGET', b, a), ('GET', a),
                        ('EXPIRE', a, 3600), ('LCS', a, b)]
            with connect_off(server, workers[0], workers[1:2]) as reader, \
                    connect_off(server, reader.cmd('DEBUG', 'IO-THREAD'), ()) as writer:
                assert reader.cmd('MGET', a, b) == [b'1', b'1']
                before = stat(ctl, *names)
                assert ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 50000) == b'OK'
                try:
                    reader.sock.sendall(b''.join(frame(*cmd) for cmd in commands))
                    time.sleep(.01)
                    assert writer.cmd('MSET', a, 2, b, 2) == b'OK'
                    replies = [reader.read() for _ in commands]
                finally:
                    assert ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 0) == b'OK'
                pending, routed, write = [n - old for n, old in zip(stat(ctl, *names), before)]
                assert not write, ('EXPIRE crossed the MGET fence', write, replies)
                assert not wrong(commands[:4], replies[:4], None), replies
                if pending and routed:
                    assert replies == [[b'2', b'2'], b'2', [b'2', b'2'], b'2', 1, b'2'], replies
                    return
    raise AssertionError('no MGET fallback with queued followers in three fresh attempts')


def mixed(reader, a, b, x, y, rounds):
    """Every read of the shared pair includes a. Private keys have an exact serial oracle."""
    rng = random.Random(13)
    own = {x: None, y: None}
    assert reader.cmd('DEL', x, y) in (0, 1, 2)
    first = last = int(reader.cmd('GET', a))
    for turn in range(rounds):
        chosen = rng.choice((x, y))
        token = str(turn).encode()
        # LCS on two identical strings returns their complete value on the owners.
        rest = [('GET', a), ('MGET', a, b, x, y), ('SET', chosen, token),
                ('MSET', x, token, y, token), ('DEL', rng.choice((x, y))),
                ('EXPIRE', rng.choice((x, y)), 0), ('LCS', a, b),
                ('GET', chosen), ('SET', a, b'never', 'NX', 'GET'), ('MGET', a, b)]
        rng.shuffle(rest)
        commands = [('MGET', a, b), ('GET', a), ('MGET', b, a)] + rest + [('MGET', a, b, x, y)]
        replies = pipeline(reader, [frame(*cmd) for cmd in commands])
        for cmd, reply in zip(commands, replies):
            name, key = cmd[:2]
            if name == 'MGET':
                assert reply[0] == reply[1] and reply[2:] == [own[k] for k in cmd[3:]], (commands, replies)
                value = reply[0]
            elif key == a:
                value = reply
            else:
                if name == 'SET':
                    expected, own[key] = b'OK', token
                elif name == 'MSET':
                    expected, own[x], own[y] = b'OK', token, token
                elif name == 'GET':
                    expected = own[key]
                else:
                    expected, own[key] = int(own[key] is not None), None
                assert reply == expected, (cmd, expected, commands, replies)
                continue
            assert int(value) >= last, (last, cmd, commands, replies)
            last = int(value)
    return last - first


def case(run, server, label, rounds):
    with server.client() as c:
        workers = sorted({who for _, who in c.cmd('DEBUG', 'SHARDS', *(f'k{i}' for i in range(400)))})
        k0, k2, k3 = owned_keys(c, workers[0], 3)
        k1, k5 = owned_keys(c, workers[1], 2)
        k4, k6 = owned_keys(c, workers[2 % len(workers)], 5)[3:]  # others, also with two workers
        local = label in ('readlocal', 'readlocal-reorder')
        if local:
            fallback(server, workers)
        c.cmd('MSET', k0, 10000000, k1, 10000000, k3, '\0' * 8)
    stop, number = threading.Event(), [10000000]

    def write(client, commands):
        while not stop.is_set():
            client.sock.sendall(b''.join(commands()))
            for _ in range(8): client.read()

    def pairs():
        for _ in range(8):
            number[0] += 1
            yield frame('MSET', k0, number[0], k1, number[0])

    with connect_off(server, workers[0], ()) as piped, connect_off(server, workers[0], ()) as writer, \
            connect_off(server, workers[1], ()) as other:
        threads = [threading.Thread(target=write, args=(writer, pairs)),
                   threading.Thread(target=write, args=(other, lambda: [frame('MSET', k5, 1, k6, 1)] * 8))]
        for thread in threads: thread.start()
        try:
            if local:
                progress = mixed(piped, k0, k1, k2, k4, rounds)
                run.check(f'{label}: writer advanced during {rounds} mixed pipelines',
                          progress, lambda value: value > 0)
            for name, commands in patterns(k0, k1, k2, k3, k4, k5).items():
                text, bad = b''.join(frame(*command) for command in commands), []
                for _ in range(rounds // 4):
                    piped.sock.sendall(text * 4)
                    for _ in range(4):
                        replies = [piped.read() for _ in commands]
                        if wrong(commands, replies, k5): bad.append(list(shown(commands, replies, k5)))
                run.check(f'{label}: {name}: {len(bad)} of {rounds} wrong', bad[:2], [])
        finally:
            stop.set()
            for thread in threads: thread.join()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--rounds', type=int, default=2000)
    p.add_argument('--legs', default='')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary)
    legs = [('uring', 1, []), ('epoll', 16, ['--net-io', 'epoll']), ('readlocal', 1, ['--read-local', '1']),
            ('readlocal-reorder', 16, ['--read-local', '1', '--reorder', '1']),
            ('reorder', 16, ['--reorder', '1']), ('strict', 1, ['--strict-order', '1'])]
    for label, args.databases, extra in legs:
        if args.legs and label not in args.legs.split(','): continue
        try:
            with Server(run, label, '1s', extra=extra + ['--enable-debug-command', 'yes']) as server:
                case(run, server, label, args.rounds)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed every case', False, True)
    failures = run.finish()
    print(f'own_reads: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
