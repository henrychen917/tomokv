#!/usr/bin/env python3
"""Pipelines of every kind of write over a few keys: does every command get its reply?
pipeline_deadlock.py HOST PORT [SECONDS] [KINDS] [CONNECTIONS DEPTH]

Single writes wait for transactions, transactions for one another and for the writes that came first, and commands of one
connection for their older ones on the same key. If those waits ever close a circle, the commands in it never answer. Each
round sends a pipeline on eight connections (or CONNECTIONS) and reads all replies; none may take longer than WAIT seconds. The keys of a
round lie anywhere, or together in two shards, so that a command with several keys has several in one place. A server whose
CPUs are busy with something else meets more of the orders: run it on as many workers as CPUs, beside another load."""
import collections
import random
import sys
import time

from _lib import Conn, encode, probe_keys

WAIT, KEYS = 10, 6
host, port = sys.argv[1], int(sys.argv[2])
CONNECTIONS, DEPTH = map(int, sys.argv[5:7]) if len(sys.argv) > 6 else (8, 8)
seconds = float(sys.argv[3]) if len(sys.argv) > 3 else 20
ADD = "local r for i=1,#KEYS do r=redis.call('INCRBY',KEYS[i],1) end return r"
KINDS = {
    'incr': lambda k: [('INCRBY', k[0], 1)],
    'set': lambda k: [('SET', k[0], 5)],
    'mset2': lambda k: [('MSET', k[0], 1, k[1], 2)],
    'mset4': lambda k: [('MSET', *(x for key in k[:4] for x in (key, 3)))],
    'del2': lambda k: [('DEL', k[0], k[1])],
    'mget3': lambda k: [('MGET', *k[:3])],
    'eval2': lambda k: [('EVAL', ADD, 2, *k[:2])],
    'eval3': lambda k: [('EVAL', ADD, 3, *k[:3])],
    'exec2': lambda k: [('MULTI',), ('INCRBY', k[0], 1), ('INCRBY', k[1], 1), ('EXEC',)],
    'execm': lambda k: [('MULTI',), ('GET', k[0]), ('MSET', k[1], 1, k[2], 2), ('EXEC',)],
    'rename': lambda k: [('SET', k[0], 7), ('RENAME', k[0], k[1])],
    'copy': lambda k: [('COPY', k[0], k[1], 'REPLACE')],
    'bitop': lambda k: [('BITOP', 'OR', *k[:3])],
}
kinds = sys.argv[4].split(',') if len(sys.argv) > 4 and sys.argv[4] != '-' else list(KINDS)
control = Conn(host, port, timeout=WAIT)


def call(*args):
    control.send(*args)
    return control.read()


def placed(seed):
    """Six keys: anywhere, or three each in two shards."""
    names = [f'pd:{seed}:{i}' for i in range(600)]
    if seed % 2:
        return names[:KEYS]
    shards = collections.defaultdict(list)
    for name, place in zip(names, call('DEBUG', 'SHARDS', *names)):
        shards[tuple(place)].append(name)
    full = [v for v in shards.values() if len(v) >= KEYS // 2]
    return full[0][:KEYS // 2] + full[len(full) // 2][:KEYS // 2]


end = time.monotonic() + seconds
seed = commands = 0
while time.monotonic() < end:
    rng = random.Random(seed)
    # Two or three kinds at a time: a circle needs few of them, and the others would only hide it.
    some = rng.sample(kinds, min(len(kinds), rng.choice((2, 3))))
    keys = placed(seed)
    conns = [Conn(host, port, timeout=WAIT) for _ in range(CONNECTIONS)]
    for _ in range(30):
        batches = [[(kind, KINDS[kind](rng.sample(keys, KEYS))) for kind in rng.choices(some, k=DEPTH)] for _ in conns]
        for conn, batch in zip(conns, batches):
            conn.raw(b''.join(encode(*command) for _, group in batch for command in group))
        stuck = []
        for n, (conn, batch) in enumerate(zip(conns, batches)):
            for at, (kind, group) in enumerate(batch):
                try:
                    for _ in group:
                        conn.read()
                        commands += 1
                except TimeoutError:
                    stuck.append((n, at, [(k, [x for c in g for x in c[1:] if str(x).startswith('pd:')]) for k, g in batch]))
                    break
        if stuck:
            print(f'FAIL seed {seed}, kinds {some}: {len(stuck)} connections get no reply')
            for n, at, batch in stuck:
                print(f'  connection {n} waits at {at}: ' + ' '.join(('*' if i == at else '') + k + '(' + ','.join(x.split(':')[-1] for x in ks) + ')'
                                                                     for i, (k, ks) in enumerate(batch)))
            print('  key -> (shard, owner):', {k.split(':')[-1]: tuple(v) for k, v in zip(keys, call('DEBUG', 'SHARDS', *keys))})
            sys.exit(1)
    for conn in conns:
        conn.close()
    call('DEL', *keys)
    seed += 1
print(f'ok: {commands} commands in {seed} mixes, every one answered')
