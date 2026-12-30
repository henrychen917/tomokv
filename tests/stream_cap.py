#!/usr/bin/env python3
"""A capped stream: trims give the replies of Redis 7.4, and a capped XADD costs what a plain one costs.

`XADD ... MAXLEN ~ n` and `MINID ~ id` are how a stream is kept at a size. A stream at its cap asks
on every XADD whether its head node can go, and the answer is no for all but one call in a node's
worth of them. The node's own counters and its last ID give that answer; the server read and copied
every record of the node to learn it (20,000 XADDs at the cap: 298 ms against 57 ms without a trim,
Redis 74 against 56). An exact trim read every node it dropped as well.

Replies: for three node sizes a seeded stream of XADD with every trim form, XTRIM, XDEL, XSETID and
group reads goes to Redis 7.4 and to the candidate. Every reply and, at intervals, the whole state
(XLEN, XRANGE, XINFO STREAM and GROUPS) must be equal; only the radix-tree fields, which describe
each server's own layout, are masked.

Cost: the time of a capped XADD must not depend on the size of a node. Streams with nodes of 50 and
of 2,000 entries are held at their cap by pipelined XADDs; the larger nodes may cost twice the
smaller (they cost the same now, and forty times as much when every XADD read its head node). Nor
may it depend on how many nodes the stream has: with nodes of two entries every second XADD drops
a head node, and a stream of 200,000 nodes may cost twice what one of 1,000 nodes costs (the
directory of the nodes was moved and renumbered at every drop: twenty times). The fastest of
several rounds is compared, and each arm is its own control for the machine's speed."""
import argparse
import itertools
from pathlib import Path
import random
import sys
import time
import traceback

from authfix import Resp, Run, Server

NODES = (2, 7, 100)
SMALL, LARGE, ROUNDS, BATCH = 50, 2000, 7, 4000
FEW, MANY = 1000, 200000  # nodes of two entries each


def pairs(flat):
    return dict(zip(flat[0::2], flat[1::2]))


def mask(command, reply):
    if command[0] == 'XINFO' and command[1] == 'STREAM' and isinstance(reply, list):
        whole = pairs(reply)
        for key in (b'radix-tree-keys', b'radix-tree-nodes'):
            whole[key] = 'layout'
        return sorted(whole.items(), key=lambda item: item[0])
    return reply


def workload(seed, node, steps):
    r = random.Random(seed * 1000 + node)
    commands, next_id = [('CONFIG', 'SET', 'stream-node-max-entries', node)], 1

    def some():
        return f'{r.randrange(1, next_id + 2)}-0'

    def trim():
        if r.random() < .55:
            words = ['MAXLEN', *r.choice(((), ('~',), ('~',), ('=',))),
                     r.choice((0, 1, node, node + 1, 3 * node, r.randrange(0, 6 * node + 40)))]
        else:
            words = ['MINID', *r.choice(((), ('~',), ('~',), ('=',))), some()]
        if '~' in words and r.random() < .35:
            words += ['LIMIT', r.choice((0, 1, node - 1, node, node + 1, 2 * node, 10 * node, 100000))]
        return words

    def state(key):
        commands.extend((('XLEN', key), ('XRANGE', key, '-', '+'), ('XINFO', 'STREAM', key),
                         ('XINFO', 'GROUPS', key), ('XREVRANGE', key, '+', '-', 'COUNT', 2)))

    for step in range(steps):
        key = r.choice(('s', 's', 's', 't'))
        kind = r.random()
        if kind < .50:
            fields = r.choice((('f', 'v'), ('f', 'v'), ('f', f'v{next_id}', 'g', 'w'), (f'h{next_id % 3}', 'x')))
            commands.append(('XADD', key, *(('NOMKSTREAM',) if r.random() < .03 else ()),
                             *(trim() if r.random() < .6 else ()), f'{next_id}-0', *fields))
            next_id += 1
        elif kind < .62:
            commands.append(('XTRIM', key, *trim()))
        elif kind < .72:
            commands.append(('XDEL', key, *(some() for _ in range(r.randrange(1, 4)))))
        elif kind < .80:
            commands.append(r.choice((('XLEN', key), ('XRANGE', key, '(' + some(), '+', 'COUNT', 4),
                                      ('XRANGE', key, '-', '+', 'COUNT', 3), ('XINFO', 'STREAM', key),
                                      ('XREVRANGE', key, '+', '-', 'COUNT', 3))))
        elif kind < .86:
            commands.append(r.choice((('XGROUP', 'CREATE', key, 'g', r.choice(('0', '$', some())), 'MKSTREAM'),
                                      ('XREADGROUP', 'GROUP', 'g', 'c', 'COUNT', 3, 'STREAMS', key, '>'),
                                      ('XINFO', 'GROUPS', key), ('XAUTOCLAIM', key, 'g', 'd', 0, '0', 'COUNT', 5))))
        elif kind < .88:
            commands.append(('DEL', key))
        if step % 97 == 0:
            state('s')
            state('t')
    state('s')
    state('t')
    return commands


def pipeline(c, commands):
    c.sock.sendall(b''.join(b'*%d\r\n' % len(a) + b''.join(b'$%d\r\n%s\r\n' % (len(x), x) for x in a)
                            for a in ([str(x).encode() for x in command] for command in commands)))
    return [c.read() for _ in commands]


def cost(c):
    """Milliseconds of the fastest round of BATCH pipelined XADDs in every arm. The arms take turns
    within a round, so a busy moment of the machine does not fall on one of them alone."""
    times = {}

    def node_size(entries):
        assert c.cmd('CONFIG', 'SET', 'stream-node-max-entries', entries) == b'OK'

    def timed(arm, commands):
        start = time.perf_counter()
        pipeline(c, commands)
        times[arm] = min(times.get(arm, 1e9), (time.perf_counter() - start) * 1000)

    assert c.cmd('FLUSHALL') == b'OK'
    assert c.cmd('CONFIG', 'SET', 'stream-node-max-bytes', 0) == b'OK'
    cap = 10 * LARGE
    for node in (SMALL, LARGE):
        # Over the cap by half a node, and the same plain stream beside it. A stream keeps the
        # nodes it has; the setting is switched before every batch for the nodes it adds.
        node_size(node)
        for base in range(0, cap + node // 2, 2000):
            for key in (f'capped{node}', f'plain{node}'):
                pipeline(c, [('XADD', key, f'1-{i + 1}', 'field', f'value-{i}')
                             for i in range(base, min(cap + node // 2, base + 2000))])
    for _ in range(ROUNDS):
        for words, arm in ((('MAXLEN', '~', cap), 'capped by MAXLEN ~'), (('MINID', '~', 1), 'capped by MINID ~'),
                           ((), 'plain')):
            for node in (SMALL, LARGE):
                node_size(node)
                key = ('plain' if arm == 'plain' else 'capped') + str(node)
                timed((arm, node), [('XADD', key, *words, '*', 'field', f'value-{i}') for i in range(BATCH)])
    for node in (SMALL, LARGE):
        assert cap <= c.cmd('XLEN', f'capped{node}') <= cap + 3 * node + 2 * BATCH * ROUNDS

    # Nodes of two entries: every second XADD at the cap drops a head node.
    assert c.cmd('FLUSHALL') == b'OK'
    node_size(2)
    for nodes in (FEW, MANY):
        for base in range(0, 2 * nodes, 5000):
            pipeline(c, [('XADD', f'nodes{nodes}', f'1-{i + 1}', 'field', 'value')
                         for i in range(base, min(2 * nodes, base + 5000))])
    for _ in range(ROUNDS):
        for nodes in (FEW, MANY):
            timed(('head drops', nodes), [('XADD', f'nodes{nodes}', 'MAXLEN', '~', 2 * nodes, '*', 'field', 'value')
                                         for i in range(BATCH)])
    for nodes in (FEW, MANY):
        assert 2 * nodes <= c.cmd('XLEN', f'nodes{nodes}') <= 2 * nodes + 2
    assert c.cmd('CONFIG', 'SET', 'stream-node-max-bytes', 4096) == b'OK'
    assert c.cmd('FLUSHALL') == b'OK'
    return times


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--steps', type=int, default=1500)
    p.add_argument('--part', choices=('replies', 'cost', 'both'), default='both')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    commands = {(seed, node): workload(seed, node, args.steps) for seed in (1, 2) for node in NODES}
    failures, reference = 0, {}
    for binary, oracle in [(args.oracle, True), (args.binary, False)]:
        run = Run(args, binary, oracle)
        legs = [('redis', 0, 16, 0)] if oracle else \
            list(itertools.product(('uring', 'epoll'), (0, 1), (1, 16), (0,))) + [('uring', 0, 16, 1)]
        for engine, strict, databases, read_local in legs:
            args.databases = databases
            label = 'redis' if oracle else f'{engine}-strict{strict}-db{databases}-rl{read_local}'
            extra = [] if oracle else ['--net-io', engine, '--strict-order', str(strict), '--read-local', str(read_local)]
            try:
                with Server(run, label, '1s', extra=extra) as server, Resp(server.port) as c:
                    c.sock.settimeout(60)
                    for which, stream in commands.items():
                        if args.part == 'cost': break
                        assert c.cmd('FLUSHALL') == b'OK'
                        rows = [(command, mask(command, c.cmd(*command))) for command in stream]
                        if oracle:
                            reference[which] = rows
                            trimmed = sum(isinstance(r, int) and r > 0 for command, r in rows if command[0] == 'XTRIM')
                            run.check(f'{which}: redis trimmed in {trimmed} XTRIMs', trimmed > 20, True)
                            continue
                        different = [(command, got, want) for (command, got), (_, want) in zip(rows, reference[which])
                                     if got != want]
                        for command, got, want in different[:3]:
                            print(f'{label} seed/node {which}: {command}\n   here : {got!r:.500}\n   redis: {want!r:.500}',
                                  flush=True)
                        run.check(f'{label}: seed/node {which}: replies that differ from Redis of {len(rows)}',
                                  len(different), 0)
                    if args.part == 'replies': continue
                    ms = cost(c)
                    print(label, ' '.join(f'{arm}/{node}={value:.1f}ms' for (arm, node), value in ms.items()), flush=True)
                    if oracle: continue
                    for arm in ('capped by MAXLEN ~', 'capped by MINID ~'):
                        small, large = ms[arm, SMALL], ms[arm, LARGE]
                        run.check(f'{label}: {BATCH} XADDs {arm}: {large:.1f} ms with nodes of {LARGE}, '
                                  f'{small:.1f} ms with nodes of {SMALL}', large <= 2 * small, True)
                    few, many = ms['head drops', FEW], ms['head drops', MANY]
                    run.check(f'{label}: {BATCH} XADDs that drop {BATCH // 2} head nodes: {many:.1f} ms in a stream '
                              f'of {MANY} nodes, {few:.1f} ms in one of {FEW}', many <= 2 * few, True)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'stream_cap: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
