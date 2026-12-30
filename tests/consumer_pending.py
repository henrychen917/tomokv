#!/usr/bin/env python3
"""Consumer groups with many consumers: the replies of Redis 7.4, at the cost of what ONE consumer holds.

A group kept one map of pending entries and nothing per consumer, so a question about one consumer
walked the pending entries of all: `XINFO CONSUMERS` and `XINFO STREAM FULL` cost consumers x
pending in one uninterrupted step (200,000 pending and 500 consumers: seconds, with every key of
that worker waiting), and XREADGROUP with an ID, XPENDING with a consumer and XGROUP DELCONSUMER
were linear in the group's pending entries. Each consumer now has an index of its own rows.

Replies: a seeded stream of valid group commands over twelve consumers goes to Redis 7.4 and to the
candidate; every reply must be equal. Only what a clock decides is masked: idle times, and delivery
or seen times within an hour of now (a time that XCLAIM TIME set is compared as it is).

Cost: 200,000 pending entries held by 500 consumers on both servers. Every command that asks about
one consumer, or about each of them once, may take ten times what Redis needs for it or ten plain
round trips on the same connection, whichever is longer; before the index they took 17 to 850
times that. A minimum over repeats is compared, so a busy machine does not fail the test."""
import argparse
import itertools
from pathlib import Path
import random
import select
import sys
import time
import traceback

from authfix import Resp, Run, Server

NOW_MS = int(time.time() * 1000)
CONSUMERS = 12
PENDING, HOLDERS = 200000, 500
SLACK, REPEATS = 10, 5


def clock(value):
    """A time that the server's clock chose is not comparable; one that a command set is."""
    return 'clock' if isinstance(value, int) and abs(value - NOW_MS) < 3600000 else value


def pairs(flat):
    return dict(zip(flat[0::2], flat[1::2]))


def mask(command, reply):
    if not isinstance(reply, list): return reply
    name = command[0] + (' ' + command[1] if command[0] == 'XINFO' else '')
    if name == 'XPENDING' and len(command) > 3:
        return [[row[0], row[1], 'idle', row[3]] for row in reply]
    if name == 'XINFO CONSUMERS':
        return [[b'idle' if key in (b'idle', b'inactive') and isinstance(value, int) and value >= 0 else value
                 for key, value in zip(row[0::2], row[1::2])] for row in reply]
    if name == 'XINFO STREAM':
        whole = pairs(reply)
        for key in (b'radix-tree-keys', b'radix-tree-nodes'):  # the layout of each server's own log
            whole[key] = 'layout'
        groups = []
        for group in whole.get(b'groups', []):
            group = pairs(group)
            group[b'pending'] = [[row[0], row[1], clock(row[2]), row[3]] for row in group[b'pending']]
            consumers = []
            for consumer in group[b'consumers']:
                consumer = pairs(consumer)
                for key in (b'seen-time', b'active-time'):
                    consumer[key] = clock(consumer[key])
                consumer[b'pending'] = [[row[0], clock(row[1]), row[2]] for row in consumer[b'pending']]
                consumers.append(sorted(consumer.items()))
            group[b'consumers'] = consumers
            groups.append(sorted(group.items()))
        whole[b'groups'] = groups
        return sorted(whole.items())
    return reply


def workload(seed, steps):
    """Valid commands only: what differs from Redis in the order of argument errors is not this test."""
    r = random.Random(seed)
    commands, next_id = [], 1

    def add(count):
        nonlocal next_id
        for _ in range(count):
            commands.append(('XADD', 's', f'{next_id}-0', 'f', f'v{next_id}'))
            next_id += 1

    def who():
        return f'c{r.randrange(CONSUMERS)}'

    def some():
        return f'{r.randrange(1, next_id + 2)}-0'

    add(300)
    commands.append(('XGROUP', 'CREATE', 's', 'g', '0'))
    for _ in range(steps):
        kind = r.random()
        if kind < .22:
            commands.append(('XREADGROUP', 'GROUP', 'g', who(), 'COUNT', r.randrange(1, 9),
                             *(('NOACK',) if r.random() < .05 else ()), 'STREAMS', 's', '>'))
        elif kind < .34:
            commands.append(('XREADGROUP', 'GROUP', 'g', who(), *(('COUNT', r.randrange(1, 20)) if r.random() < .8 else ()),
                             'STREAMS', 's', r.choice(('0', '0-0', some(), some()))))
        elif kind < .46:
            commands.append(('XACK', 's', 'g', *(some() for _ in range(r.randrange(1, 7)))))
        elif kind < .58:
            options = []
            if r.random() < .3: options.append('JUSTID')
            if r.random() < .3: options.append('FORCE')
            if r.random() < .2: options += ['RETRYCOUNT', r.randrange(0, 9)]
            form = r.random()
            if form < .2: options += ['IDLE', 600000]
            elif form < .4: options += ['TIME', r.randrange(1000, 2000)]
            if r.random() < .1: options += ['LASTID', some()]
            # min-idle 0 takes every named row; a day takes none of the rows delivered just now.
            commands.append(('XCLAIM', 's', 'g', who(), r.choice((0, 0, 0, 86400000)),
                             *(some() for _ in range(r.randrange(1, 6))), *options))
        elif kind < .66:
            commands.append(('XAUTOCLAIM', 's', 'g', who(), r.choice((0, 0, 300000)), r.choice(('0', '0-0', some())),
                             'COUNT', r.randrange(1, 12), *(('JUSTID',) if r.random() < .3 else ())))
        elif kind < .76:
            form = r.random()
            if form < .2: commands.append(('XPENDING', 's', 'g'))
            elif form < .5: commands.append(('XPENDING', 's', 'g', '-', '+', r.randrange(1, 30)))
            elif form < .8: commands.append(('XPENDING', 's', 'g', r.choice(('-', some())), r.choice(('+', some())),
                                             r.randrange(1, 30), r.choice((who(), who(), 'nobody'))))
            elif form < .9: commands.append(('XPENDING', 's', 'g', 'IDLE', 0, '(' + some(), '+', 50, who()))
            else: commands.append(('XPENDING', 's', 'g', 'IDLE', 300000, '-', '+', 1000))
        elif kind < .84:
            commands.append(r.choice((('XINFO', 'CONSUMERS', 's', 'g'), ('XINFO', 'GROUPS', 's'),
                                      ('XINFO', 'STREAM', 's', 'FULL', 'COUNT', r.choice((0, 1, 3, 10))),
                                      ('XINFO', 'STREAM', 's', 'FULL'))))
        elif kind < .88:
            commands.append(('XGROUP', r.choice(('DELCONSUMER', 'DELCONSUMER', 'CREATECONSUMER')), 's', 'g', who()))
        elif kind < .97:
            add(r.randrange(1, 6))
        else:
            # The group steps back: entries that are pending are delivered again, to anyone.
            commands.append(('XGROUP', 'SETID', 's', 'g', some()))
    # Entries that are gone while pending: claims drop their rows, whoever holds them. No history
    # read follows a deletion here (its delivery count is another difference from Redis).
    for _ in range(40):
        commands.append(('XDEL', 's', *(some() for _ in range(3))))
        commands.append(('XAUTOCLAIM', 's', 'g', who(), 0, some(), 'COUNT', 8, *(('JUSTID',) if r.random() < .5 else ())))
        commands.append(('XCLAIM', 's', 'g', who(), 0, some(), some(), 'FORCE'))
        commands.append(('XPENDING', 's', 'g', '-', '+', 12, who()))
    commands.append(('XTRIM', 's', 'MINID', f'{next_id // 3}-0'))
    commands.append(('XAUTOCLAIM', 's', 'g', who(), 0, '0', 'COUNT', 1000, 'JUSTID'))
    return commands


def state(c, rows, when):
    """Everything a client can ask about the group, and about a copy and a restored dump of it."""
    def ask(*command):
        rows.append((when, command, mask(command, c.cmd(*command))))
    for key in ('s', 'copy', 'restored'):
        if key == 'copy': ask('COPY', 's', 'copy', 'REPLACE')
        if key == 'restored':
            rows.append((when, ('RESTORE',), c.cmd('RESTORE', 'restored', 0, c.cmd('DUMP', 's'), 'REPLACE')))
        ask('XINFO', 'STREAM', key, 'FULL', 'COUNT', 0)
        ask('XINFO', 'CONSUMERS', key, 'g')
        ask('XPENDING', key, 'g')
        for consumer in [f'c{i}' for i in range(CONSUMERS)] + ['nobody']:
            ask('XPENDING', key, 'g', '-', '+', 100000, consumer)


def replies(c, commands, reload):
    rows = []
    assert c.cmd('FLUSHALL') == b'OK'
    for command in commands[:len(commands) // 2]:
        rows.append(('first half', command, mask(command, c.cmd(*command))))
    state(c, rows, 'midway')
    # The candidate saves and loads everything here. Redis goes straight on: the second half and
    # the final state must not show that the pending rows came from a file.
    if reload: assert c.cmd('DEBUG', 'RELOAD') == b'OK'
    for command in commands[len(commands) // 2:]:
        rows.append(('second half', command, mask(command, c.cmd(*command))))
    state(c, rows, 'at the end')
    return rows


def pipeline(c, commands):
    c.sock.sendall(b''.join(b'*%d\r\n' % len(a) + b''.join(b'$%d\r\n%s\r\n' % (len(x), x) for x in a)
                            for a in ([str(x).encode() for x in command] for command in commands)))
    return [c.read() for _ in commands]


def cost(c):
    """Milliseconds of the fastest of REPEATS runs of each command, and of a plain round trip."""
    assert c.cmd('FLUSHALL') == b'OK'
    c.sock.settimeout(120)
    for base in range(0, PENDING, 5000):
        pipeline(c, [('XADD', 's', f'{i + 1}-0', 'f', 'v') for i in range(base, base + 5000)])
    assert c.cmd('XGROUP', 'CREATE', 's', 'g', '0') == b'OK'
    own = PENDING // HOLDERS
    for base in range(0, HOLDERS, 50):
        pipeline(c, [('XREADGROUP', 'GROUP', 'g', f'c{i}', 'COUNT', own, 'STREAMS', 's', '>')
                     for i in range(base, base + 50)])
    assert c.cmd('XPENDING', 's', 'g')[0] == PENDING

    def timed(*command):
        # Until the first byte of the reply: reading 500 rows takes this client longer than
        # either server needs to write them.
        start = time.perf_counter()
        c.sock.sendall(b'*%d\r\n' % len(command) + b''.join(
            b'$%d\r\n%s\r\n' % (len(x), x) for x in (str(x).encode() for x in command)))
        assert select.select([c.sock], [], [], 120)[0], command
        elapsed = time.perf_counter() - start
        return elapsed * 1000, c.read()

    def fastest(*command):
        best = None
        for _ in range(REPEATS):
            elapsed, reply = timed(*command)
            best = min(best or 1e9, elapsed)
            assert not isinstance(reply, dict), reply
        return best
    last = f'c{HOLDERS - 1}'
    times = {'round trip': fastest('XLEN', 's')}
    for label, command in (
            ('XINFO CONSUMERS', ('XINFO', 'CONSUMERS', 's', 'g')),
            ('XINFO STREAM FULL COUNT 1', ('XINFO', 'STREAM', 's', 'FULL', 'COUNT', 1)),
            ('XPENDING summary', ('XPENDING', 's', 'g')),
            ('XPENDING of the last consumer', ('XPENDING', 's', 'g', '-', '+', 10, last)),
            ('XPENDING of an unknown consumer', ('XPENDING', 's', 'g', '-', '+', 10, 'nobody')),
            ('XREADGROUP history, first rows', ('XREADGROUP', 'GROUP', 'g', 'c0', 'COUNT', 10, 'STREAMS', 's', '0')),
            ('XREADGROUP history, drained', ('XREADGROUP', 'GROUP', 'g', 'c0', 'COUNT', 10, 'STREAMS', 's', f'{own}-0')),
            ('XREADGROUP history, holds nothing', ('XREADGROUP', 'GROUP', 'g', 'idle', 'COUNT', 10, 'STREAMS', 's', '0'))):
        times[label] = fastest(*command)
    # Once each: they change the group.
    times['XGROUP DELCONSUMER'], removed = timed('XGROUP', 'DELCONSUMER', 's', 'g', last)
    assert removed == own, removed
    assert c.cmd('FLUSHALL') == b'OK'
    return times


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--steps', type=int, default=2500)
    p.add_argument('--part', choices=('replies', 'cost', 'both'), default='both')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    commands = {seed: workload(seed, args.steps) for seed in (1, 2)}
    failures, reference, redis_ms = 0, {}, {}
    for binary, oracle in [(args.oracle, True), (args.binary, False)]:
        run = Run(args, binary, oracle)
        legs = [('redis', 0, 16, 0)] if oracle else \
            list(itertools.product(('uring', 'epoll'), (0, 1), (1, 16), (0,))) + [('uring', 0, 16, 1)]
        for engine, strict, databases, read_local in legs:
            args.databases = databases
            label = 'redis' if oracle else f'{engine}-strict{strict}-db{databases}-rl{read_local}'
            extra = [] if oracle else ['--net-io', engine, '--strict-order', str(strict),
                                       '--read-local', str(read_local), '--enable-debug-command', 'yes']
            try:
                with Server(run, label, '1s', extra=extra) as server, Resp(server.port) as c:
                    for seed, stream in commands.items():
                        if args.part == 'cost': break
                        rows = replies(c, stream, reload=not oracle)
                        if oracle:
                            reference[seed] = rows
                            # The stream must reach what it is for: rows that changed hands.
                            run.check(f'seed {seed}: redis claimed and delivered again',
                                      sum(isinstance(r, list) and len(r) > 1 and r[1] not in ([], None)
                                          for _, command, r in rows if command[0] in ('XCLAIM', 'XAUTOCLAIM')) > 50, True)
                            continue
                        different = [(when, command, got, want) for (when, command, got), (_, _, want)
                                     in zip(rows, reference[seed]) if got != want]
                        for when, command, got, want in different[:3]:
                            print(f'{label} seed {seed} {when}: {command}\n   here : {got!r:.600}\n   redis: {want!r:.600}',
                                  flush=True)
                        run.check(f'{label}: seed {seed}, replies that differ from Redis of {len(rows)}', len(different), 0)
                    if args.part == 'replies': continue
                    ms = cost(c)
                    print(label, ' '.join(f'{name}={value:.3f}ms' for name, value in ms.items()), flush=True)
                    if oracle:
                        redis_ms = ms
                        continue
                    for name, value in ms.items():
                        if name == 'round trip': continue
                        allowed = SLACK * max(redis_ms[name], ms['round trip'])
                        run.check(f'{label}: {name} took {value:.3f} ms, allowed {allowed:.3f} '
                                  f'(Redis {redis_ms[name]:.3f}, round trip {ms["round trip"]:.3f})', value <= allowed, True)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'consumer_pending: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
