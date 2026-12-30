#!/usr/bin/env python3
"""`maxmemory` is one budget for the server: nothing is refused or evicted far below it.

The limit was once cut into a fixed quota per shard (and, with read-local, a fixed credit per
worker). A value larger than `maxmemory / shards` was refused on an empty server, a shard with one
large key refused or evicted while the server was nearly empty, a write that was going to be
refused evicted keys first, and replacing writes under read-local were refused at a few percent
of the limit. Every case here runs the same commands against Redis 7.4 with the same limit: what
Redis accepts without evicting, TomoKV accepts without evicting. See docs/design/memory-and-eviction.md."""
import argparse
import itertools
from pathlib import Path
import socket
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server

KB, MB = 1024, 1024 * 1024
OOM = "OOM command not allowed when used memory > 'maxmemory'."


def frame(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args)


def pipeline(c, commands, chunk=500):
    """Replies of `commands`, sent `chunk` at a time so that neither side's buffer fills."""
    replies = []
    for at in range(0, len(commands), chunk):
        part = commands[at:at + chunk]
        c.sock.sendall(b''.join(frame(*command) for command in part))
        replies += [c.read() for _ in part]
    return replies


def is_oom(reply):
    return isinstance(reply, dict) and reply.get('error', '').startswith('OOM')


def info(c, field):
    for line in c.cmd('INFO').decode().split('\r\n'):
        if line.startswith(field + ':'):
            return int(line.split(':', 1)[1])
    return None


def limit(c, policy, bytes_):
    assert c.cmd('CONFIG', 'SET', 'maxmemory', '0') == b'OK'
    assert c.cmd('FLUSHALL') == b'OK'
    assert c.cmd('CONFIG', 'SET', 'maxmemory-policy', policy) == b'OK'
    assert c.cmd('CONFIG', 'SET', 'maxmemory', str(bytes_)) == b'OK'
    return info(c, 'evicted_keys')


def large_values(run, label, c, policy):
    """A value above maxmemory / shards on a server that is nearly empty (audit STORE.2 T1,
    cmddata1.19 T22). 64 MB and 16 shards: the quota was 4 MiB."""
    evicted = limit(c, policy, 64 * MB)
    for name, size in (('256k', 256 * KB), ('1m', MB), ('3m', 3 * MB), ('8m', 8 * MB), ('16m', 16 * MB)):
        run.check(f'{label} {policy}: SET of {name} at a few percent of 64 MB',
                  c.cmd('SET', 'value:' + name, b'x' * size), b'OK')
    replies = pipeline(c, [('RPUSH', 'list', b'y' * KB)] * 6000)
    run.check(f'{label} {policy}: a list grows to 6 MB by 1 KiB pushes',
              sum(isinstance(r, int) for r in replies), 6000)
    run.check(f'{label} {policy}: APPEND of one byte to the 8 MiB value',
              c.cmd('APPEND', 'value:8m', 'z'), 8 * MB + 1)
    run.check(f'{label} {policy}: MULTI / SETBIT / EXEC on the 8 MiB value',
              [c.cmd('MULTI'), c.cmd('SETBIT', 'value:8m', 7, 1), c.cmd('EXEC')],
              [b'OK', b'QUEUED', [0]])
    run.check(f'{label} {policy}: nothing was evicted for it', info(c, 'evicted_keys') - evicted, 0)
    run.check(f'{label} {policy}: every key is there', c.cmd('DBSIZE'), 6)
    limit(c, policy, 64 * MB)
    for how in (('EVAL', "return redis.call('SET', KEYS[1], 'v')", 1), ('EVAL', "#!lua\nreturn redis.call('SET', KEYS[1], 'v')", 1)):
        c.cmd('FLUSHALL')
        run.check(f'{label} {policy}: a script writes the first key of 64 shards, {how[1][:5].strip()}',
                  [r for r in (c.cmd(*how, f's:{i}') for i in range(200)) if r != b'OK'], [])


def refused_write_evicts_nothing(run, label, c):
    """A write must not evict keys and then be refused (audit cmddata1.1 T22b). 96 MB and 16
    shards (the quota was 6 MB), 200 live keys of 20 KB: every write below is larger than the
    quota and fits the server several times over, so it is accepted and nothing may go."""
    evicted = limit(c, 'allkeys-lru', 96 * MB)
    pipeline(c, [('SET', f'live:{i}', b'L' * 20000) for i in range(200)])
    writes = [('SET of 8 MB', ('SET', 'big', b'B' * (8 * MB))),
              ('RPUSH of 8 MB', ('RPUSH', 'l') + (b'v' * 4000,) * 2000),
              ('HSET of 8 MB', ('HSET', 'h') + tuple(x for i in range(2000) for x in (f'f{i}', b'v' * 4000))),
              ('SADD of 8 MB', ('SADD', 's') + tuple((b'm%05d' % i) * 800 for i in range(2000))),
              ('APPEND of 8 MB', ('APPEND', 'str', b'A' * 8000000)),
              ('SETRANGE at 8 MB', ('SETRANGE', 'str2', 8000000, 'x'))]
    for name, write in writes:
        run.check(f'{label}: {name} is accepted', not isinstance(c.cmd(*write), dict), True)
    run.check(f'{label}: no key was evicted', info(c, 'evicted_keys') - evicted, 0)
    run.check(f'{label}: all 200 live keys are there',
              sum(pipeline(c, [('EXISTS', f'live:{i}') for i in range(200)])), 200)


def existing_large_key(run, label, c, policy):
    """A key larger than the old quota that is there when the limit arrives (STORE.2 T1b): its
    shard refused writes at 13 % use (noeviction) or evicted the key (allkeys-lru)."""
    assert c.cmd('CONFIG', 'SET', 'maxmemory', '0') == b'OK' and c.cmd('FLUSHALL') == b'OK'
    assert c.cmd('SET', 'huge', b'h' * (8 * MB)) == b'OK'
    evicted = info(c, 'evicted_keys')
    assert c.cmd('CONFIG', 'SET', 'maxmemory-policy', policy) == b'OK'
    assert c.cmd('CONFIG', 'SET', 'maxmemory', str(64 * MB)) == b'OK'
    time.sleep(.3)
    replies = pipeline(c, [('SET', f'small:{i}', 'v') for i in range(3200)])
    run.check(f'{label} {policy}: 3,200 small writes beside an 8 MiB key at 13 % use',
              sum(r == b'OK' for r in replies), 3200)
    run.check(f'{label} {policy}: the 8 MiB key stays', c.cmd('EXISTS', 'huge'), 1)
    run.check(f'{label} {policy}: nothing was evicted', info(c, 'evicted_keys') - evicted, 0)


def refusal_at_the_limit(run, label, c):
    """noeviction: the first refusal comes when the SERVER is full (STORE.2 T1b, cmddata1.19).
    With 256 quotas the first shard was full at 92 % of the limit."""
    limit(c, 'noeviction', 64 * MB)
    first = None
    for batch in range(400):
        replies = pipeline(c, [('SET', 'key:%07d' % (batch * 1000 + j), b'v' * 200) for j in range(1000)], 1000)
        refused = sum(is_oom(r) for r in replies)
        if refused and first is None:
            first = info(c, 'used_memory')
        if refused == 1000:
            break
    run.check(f'{label}: the first refusal comes at 99 % of maxmemory or later',
              first, lambda used: used is not None and used >= 0.99 * 64 * MB)
    time.sleep(.3)
    # Redis admits by what is used before a command, so it ends a few KB above the limit.
    run.check(f'{label}: used_memory stays at maxmemory',
              info(c, 'used_memory'), lambda used: used <= 64 * MB * 1.001)
    run.check(f'{label}: a command that frees memory is served at the limit', c.cmd('DEL', 'key:0000000'), 1)


def budget_fields(run, label, c):
    """INFO shows the budget: leases cover what is used, within the limit, and come back."""
    limit(c, 'allkeys-lru', 32 * MB)
    replies = pipeline(c, [('SET', f'k:{i}', b'v' * 1000) for i in range(60000)], 1000)
    run.check(f'{label}: a cache at its limit refuses nothing', sum(is_oom(r) for r in replies), 0)
    run.check(f'{label}: and evicts', info(c, 'evicted_keys'), lambda n: n > 0)
    # Several times: what a shard gives back on behalf of another one has to leave the figures, too,
    # although no command follows on it (values that local readers held).
    used = 0
    for fill in range(8):
        pipeline(c, [('SET', f'k:{fill}:{i}', b'v' * 1000) for i in range(20000)], 1000)
        time.sleep(.4)
        used = max(used, info(c, 'used_memory'))
    leased = info(c, 'maxmemory_leased')
    run.check(f'{label}: maxmemory_leased is within maxmemory', leased, lambda n: 0 < n <= 32 * MB)
    run.check(f'{label}: used_memory is within maxmemory', used, lambda n: n <= 32 * MB)
    run.check(f'{label}: maxmemory_free + maxmemory_leased = maxmemory',
              info(c, 'maxmemory_free') + info(c, 'maxmemory_leased') - info(c, 'maxmemory_debt'), 32 * MB)
    run.check(f'{label}: the shards took their leases from the budget',
              info(c, 'maxmemory_lease_grants'), lambda n: 0 < n < 60000)
    # A value larger than what its own shard holds, at the limit: the room comes from all shards.
    run.check(f'{label}: a 6 MB value at the limit', c.cmd('SET', 'large', b'L' * (6 * MB)), b'OK')
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline and (info(c, 'maxmemory_debt') or info(c, 'used_memory') > 32 * MB):
        time.sleep(.05)
    run.check(f'{label}: the server is back within its limit',
              (info(c, 'maxmemory_debt'), info(c, 'used_memory') <= 32 * MB), (0, True))
    run.check(f'{label}: and the value is there', c.cmd('STRLEN', 'large'), 6 * MB)
    # A lower limit is everybody's debt; a higher one is free at once.
    assert c.cmd('CONFIG', 'SET', 'maxmemory', str(16 * MB)) == b'OK'
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline and (info(c, 'maxmemory_debt') or info(c, 'used_memory') > 16 * MB):
        time.sleep(.05)
    run.check(f'{label}: a lowered limit is reached by eviction',
              (info(c, 'maxmemory_debt'), info(c, 'used_memory') <= 16 * MB), (0, True))
    assert c.cmd('CONFIG', 'SET', 'maxmemory', '0') == b'OK'
    time.sleep(.2)
    run.check(f'{label}: without a limit nothing is leased', info(c, 'maxmemory_leased'), 0)


def replacing_writes(run, label, port):
    """read-local: replacing writes of large values far below the limit (audit READLOCAL.1 T32,
    T33). 8 MB, eight values of 100 KB (12 % full), eight connections, depth 64."""
    with Resp(port) as c:
        limit(c, 'noeviction', 8 * MB)
        pipeline(c, [('SET', f'big:{i}', b'v' * 100000) for i in range(8)])
    counts = [None] * 8

    def writer(index):
        try:
            with Resp(port) as c:
                c.sock.settimeout(30)
                replies = []
                for _ in range(8):
                    replies += pipeline(c, [('SET', f'big:{(index + j) % 8}', bytes([97 + index]) * 100000)
                                            for j in range(64)], 64)
                replies += pipeline(c, [('PEXPIRE', f'big:{j % 8}', 10000000) for j in range(32)], 32)
                counts[index] = sum(is_oom(r) for r in replies)
        except Exception as exc:
            counts[index] = repr(exc)

    threads = [threading.Thread(target=writer, args=(i,)) for i in range(8)]
    for t in threads: t.start()
    for t in threads: t.join()
    run.check(f'{label}: 4,096 replacing SETs and 256 PEXPIREs of 100 KB values at 12 % use, refused',
              counts, [0] * 8)
    with Resp(port) as c:
        run.check(f'{label}: used_memory stays within maxmemory', info(c, 'used_memory'), lambda n: n <= 8 * MB)


def probe(run, label, extra, oracle):
    with Server(run, label, '1s', extra=extra) as server:
        with Resp(server.port) as c:
            c.sock.settimeout(30)
            for policy in ('noeviction', 'allkeys-lru'):
                large_values(run, label, c, policy)
                existing_large_key(run, label, c, policy)
            refused_write_evicts_nothing(run, label, c)
            if not oracle: budget_fields(run, label, c)
        # Redis counts the pipelines themselves against an 8 MB limit; the control for this case
        # is the same server without read-local, which refused nothing before either.
        if not oracle: replacing_writes(run, label, server.port)
    with Server(run, label + '-256', '1s', extra=list(extra) + ([] if oracle else ['--shards', '256'])) as server:
        with Resp(server.port) as c:
            c.sock.settimeout(30)
            refusal_at_the_limit(run, label + ' 256 shards', c)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default='all', help='all, or one of: ' + ' '.join(n for n, _ in legs()))
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    failures = 0
    for binary, oracle in [(args.oracle, True), (args.binary, False)]:
        run = Run(args, binary, oracle)
        for label, extra in ([('redis', [])] if oracle else legs()):
            if not oracle and args.legs not in ('all', label): continue
            args.databases = 1 if 'db1' in label else 16
            try:
                probe(run, label, extra, oracle)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'memory_budget: {failures} failed checks', flush=True)
    return bool(failures)


def legs():
    rows = []
    for engine, strict, databases in itertools.product(('uring', 'epoll'), (0, 1), (16, 1)):
        rows.append((f'{engine}-strict{strict}-db{databases}', ['--net-io', engine, '--strict-order', str(strict)]))
    for strict in (0, 1):
        rows.append((f'readlocal-strict{strict}-db16', ['--read-local', '1', '--strict-order', str(strict)]))
    return rows


if __name__ == '__main__':
    sys.exit(main())
