#!/usr/bin/env python3
"""What a server at its memory limit still has to do (docs/design/memory-and-eviction.md). One case per rule:

evict   Eviction frees what it evicts, whatever type it is. An evicted or deleted collection is
        destroyed row by row; its bytes stayed charged until the last row, and the writes that
        needed them were refused (audit STORE.1, T21 and T15).
save    A cache at its limit goes on evicting and expiring while a snapshot is captured. Both were
        switched off, so nearly every write during a BGSAVE was refused (audit STORE.3, T3).
frees   A command that frees memory, or needs none, is never refused for memory: DEL in EXEC,
        EXPIRE, and a multi-key write is charged what it adds (audit TXN.2, STORE.14, ATOMICS.10).
        An EXEC is asked once, when it begins.
search  The search for a victim visits only keys that may be evicted, in tables that follow their
        population down (audit STORE.5, STORE.8, STORE.9).

Cases run on Redis 7.4 too where it has the same limit to observe."""
import argparse
from pathlib import Path
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server
from memory_budget import KB, MB, info, is_oom, legs, limit, pipeline


def refused(replies):
    return sum(is_oom(r) for r in replies)


def settled(c, field, wanted, seconds=5):
    """The value of an INFO field once `wanted` accepts it, or its last value."""
    deadline = time.monotonic() + seconds
    while True:
        value = info(c, field)
        if wanted(value) or time.monotonic() > deadline:
            return value
        time.sleep(.05)


def collection(kind, key, rows=12):
    name = lambda j: 'member-%04d-%s' % (j, 'v' * 30)
    return {'string': ('SET', key, 'v' * 700),
            'hash': ('HSET', key) + tuple(x for j in range(rows) for x in (name(j), 'v' * 40)),
            'list': ('RPUSH', key) + tuple(name(j) for j in range(rows)),
            'set': ('SADD', key) + tuple(name(j) for j in range(rows)),
            'zset': ('ZADD', key) + tuple(x for j in range(rows) for x in (str(j), name(j)))}[kind]


def evict(run, label, c, oracle):
    size = 24 * MB
    for kind in ('string', 'hash', 'list', 'set', 'zset'):
        for rows in ((12,) if kind == 'string' else (12, 600)):
            evicted = limit(c, 'allkeys-lru', size)
            n = 0
            while info(c, 'evicted_keys') == evicted and n < 100000:
                n += 200
                bad = refused(pipeline(c, [collection(kind, f'fill:{n + j}', rows) for j in range(200)], 50))
                run.check(f'{label}: filling with {kind} of {rows}, refused', bad, 0) if bad else None
            writes = 4000 if rows == 12 else 400
            bad = 0
            for at in range(0, writes, 16):
                bad += refused(pipeline(c, [collection(kind, f'new:{at + j}', rows) for j in range(16)], 16))
            run.check(f'{label}: allkeys-lru at the limit, {writes} writes of {kind} of {rows} elements, refused', bad, 0)
            run.check(f'{label}: {kind} of {rows}: used_memory within the limit',
                      settled(c, 'used_memory', lambda n: n <= size * 1.001), lambda n: n <= size * 1.001)
    # Room that a delete has just made is there for the next write, without an eviction policy too.
    for policy in ('noeviction', 'allkeys-lru'):
        for command in ('DEL', 'UNLINK'):
            if oracle and (policy, command) == ('noeviction', 'UNLINK'):
                continue  # Redis refuses until a background thread has freed the value
            limit(c, policy, size)
            for at in range(0, 80000, 1000):
                fields = tuple(x for j in range(at, at + 1000) for x in ('f%08d' % j, 'v' * 64))
                assert not isinstance(c.cmd('HSET', 'big', *fields), dict)
            n = 0
            while not refused(pipeline(c, [('SET', f's:{n + j}', 'x' * 400) for j in range(200)], 200)):
                n += 200
                if policy == 'allkeys-lru' and info(c, 'evicted_keys'):
                    break
                assert n < 200000
            here = c.cmd('EXISTS', 'big')
            if policy == 'allkeys-lru' and not here:
                continue
            run.check(f'{label} {policy}: {command} of an 80,000-field hash', c.cmd(command, 'big'), 1)
            replies = pipeline(c, [('SET', f'n:{j}', 'y' * 400) for j in range(5000)], 5000)
            run.check(f'{label} {policy}: 5,000 writes right behind the {command}, refused', refused(replies), 0)


def save(run, label, c, port, oracle):
    size = 64 * MB
    limit(c, 'allkeys-lru', size)
    value = b'v' * 1000
    n = 0
    while info(c, 'evicted_keys') == 0:
        pipeline(c, [('SET', f'k:{n + j}', value) for j in range(2000)], 500)
        n += 2000
    done, tally, errors = [False], {'during': 0, 'refused': 0}, []

    def writer():
        try:
            with Resp(port) as w, Resp(port) as watch:
                w.sock.settimeout(60)
                m = 0
                while not done[0]:
                    before = info(watch, 'rdb_bgsave_in_progress')
                    replies = pipeline(w, [('SET', f'w:{m + j}', value) for j in range(200)], 200)
                    m += 200
                    if before and info(watch, 'rdb_bgsave_in_progress'):
                        tally['during'] += 200
                        tally['refused'] += refused(replies)
        except Exception as exc:
            errors.append(repr(exc))

    thread = threading.Thread(target=writer)
    thread.start()
    saves, deadline = 0, time.monotonic() + 30
    evicted = info(c, 'evicted_keys')
    while tally['during'] < 20000 and time.monotonic() < deadline and thread.is_alive():
        assert not isinstance(c.cmd('BGSAVE'), dict)
        saves += 1
        settled(c, 'rdb_bgsave_in_progress', lambda n: n == 0, 60)
    done[0] = True
    thread.join()
    run.check(f'{label}: the writer finished', errors, [])
    run.check(f'{label}: writes seen during a save', tally['during'], lambda n: n > 0)
    run.check(f'{label}: writes at the limit during a save, refused', tally['refused'], 0)
    run.check(f'{label}: keys are evicted for them', info(c, 'evicted_keys') - evicted, lambda n: n > 0)
    run.check(f'{label}: the last save was good', c.cmd('INFO').decode().find('rdb_last_bgsave_status:ok') >= 0, True)
    run.check(f'{label}: used_memory within the limit',
              settled(c, 'used_memory', lambda n: n <= size * 1.001), lambda n: n <= size * 1.001)


def fill(c, size, value=b'v' * 1000):
    limit(c, 'noeviction', size)
    prepared = [('RPUSH', 'list', *'abcdefgh'), ('SADD', 'set', *'abcdefgh'), ('SET', 'plain', 'x' * 100),
                ('HSET', 'hash', *'abcdefgh'), ('ZADD', 'zset', 1, 'a', 2, 'b', 3, 'c', 4, 'd'),
                ('SET', 'counter', 5), ('XADD', 'stream', '1-1', 'f', 'v'), ('XADD', 'stream', '1-2', 'f', 'v'),
                ('XGROUP', 'CREATE', 'stream', 'g', 0)] + [('SET', f'v:{i}', b'v' * 1000) for i in range(64)]
    assert not any(isinstance(r, dict) for r in pipeline(c, prepared)), 'prepared'
    n = 0
    while refused(pipeline(c, [('SET', f'fill:{n + j}', value) for j in range(200)], 200)) < 200:
        n += 200
        assert n < 1000000
    return n


def loads(run, label, c, oracle):
    """Whatever installs saved data does not ask for room, as in Redis: the next write is judged."""
    for policy in ('noeviction', 'allkeys-lru'):
        limit(c, policy, 0)
        pipeline(c, [('SET', f'k:{i}', b'v' * 1000) for i in range(12000)], 1000)
        for kind in ('hash', 'list', 'set', 'zset'):
            assert not isinstance(c.cmd(*collection(kind, kind, 600)), dict)
        c.cmd('SET', 'deadline', 'v', 'EX', '1000')
        assert c.cmd('CONFIG', 'SET', 'maxmemory', str(6 * MB)) == b'OK'
        for how in ('RELOAD', 'LOADAOF'):
            if policy != 'noeviction' and how == 'LOADAOF':
                continue  # what is left of the data is evicted already
            if how == 'LOADAOF':
                assert c.cmd('CONFIG', 'SET', 'appendonly', 'yes') == b'OK'
                settled(c, 'aof_rewrite_in_progress', lambda n: n == 0, 30)
            run.check(f'{label} {policy}: DEBUG {how} with 12 MB of data under a limit of 6 MB', c.cmd('DEBUG', how), b'OK')
            if policy == 'noeviction':
                run.check(f'{label} {policy}: every key is there after {how}', c.cmd('DBSIZE'), 12005)
                run.check(f'{label} {policy}: a value, a collection and a deadline after {how}',
                          (c.cmd('GET', 'k:7'), c.cmd('HLEN', 'hash'), c.cmd('ZCARD', 'zset'), c.cmd('TTL', 'deadline') > 0),
                          (b'v' * 1000, 600, 600, True))
                run.check(f'{label} {policy}: the next write is judged after {how}', is_oom(c.cmd('SET', 'new', 'v')), True)
                run.check(f'{label} {policy}: what frees memory is served after {how}', c.cmd('DEL', 'none'), 0)
            else:
                run.check(f'{label} {policy}: a write after {how} is served', settled_write(c), b'OK')
                if not oracle:  # Redis counts its client buffers in
                    run.check(f'{label} {policy}: the limit holds again after {how}',
                              settled(c, 'used_memory', lambda n: n <= 6 * MB), lambda n: n <= 6 * MB)
        c.cmd('CONFIG', 'SET', 'appendonly', 'no')


def settled_write(c):
    """Redis evicts for a write; what a load brought can take it a few."""
    for _ in range(200):
        reply = c.cmd('SET', 'new', 'v')
        if reply == b'OK':
            break
        time.sleep(.02)
    return reply


def frees(run, label, c, port, oracle):
    # What eight single commands may do, one command for the eight keys may do. Redis counts its
    # client buffers in, so to the byte there is nothing to compare with.
    if not oracle:
        fill(c, 16 * MB)
        names = [f'v:{i}' for i in range(8)]
        for what, commands in (
                ('DEL of 8 keys, then MSET of the same 8', [('DEL', *names), ('MSET', *(x for n in names for x in (n, b'v' * 1000)))]),
                ('MSET over 8 values of the same size', [('MSET', *(x for n in names for x in (n, b'w' * 1000)))]),
                ('8 DEL, then 8 SET', [('DEL', n) for n in names] + [('SET', n, b'x' * 1000) for n in names])):
            bad = sum(refused(pipeline(c, commands)) for _ in range(300))
            run.check(f'{label}: at the limit 300 times {what}, refused', bad, 0)
        run.check(f'{label}: used_memory at the limit', settled(c, 'used_memory', lambda n: n <= 16 * MB),
                  lambda n: 16 * MB - 2 * KB < n <= 16 * MB)
        limit(c, 'noeviction', 32 * MB)
        big = b'b' * (6 * MB)
        run.check(f'{label}: two values of 6 MB below a limit of 32 MB', c.cmd('MSET', 'big:1', big, 'big:2', big), b'OK')
        run.check(f'{label}: replaced together 20 times, refused',
                  refused([c.cmd('MSET', 'big:1', big, 'big:2', big) for _ in range(20)]), 0)

    size = 16 * MB
    fill(c, size)
    run.check(f'{label}: at the limit a new key is refused', is_oom(c.cmd('SET', 'one more', b'v' * 1000)), True)
    stamp = int(time.time()) + 1000
    one = [(('EXPIRE', 'plain', 1000), 1), (('PEXPIRE', 'plain', 1000000), 1), (('EXPIREAT', 'plain', stamp), 1),
           (('PERSIST', 'plain'), 1), (('GETEX', 'plain', 'EX', 1000), b'x' * 100), (('EXPIRE', 'counter', 1000), 1),
           (('LPOP', 'list'), b'a'), (('RPOP', 'list'), b'h'), (('LREM', 'list', 0, 'b'), 1), (('LTRIM', 'list', 0, 3), b'OK'),
           (('SREM', 'set', 'a'), 1), (('HDEL', 'hash', 'a'), 1), (('ZREM', 'zset', 'a'), 1), (('ZPOPMIN', 'zset'), [b'b', b'2']),
           (('XREADGROUP', 'GROUP', 'g', 'me', 'COUNT', 1, 'STREAMS', 'stream', '>'), [[b'stream', [[b'1-1', [b'f', b'v']]]]]),
           (('XCLAIM', 'stream', 'g', 'you', 0, '1-1', 'JUSTID'), [b'1-1']), (('XACK', 'stream', 'g', '1-1'), 1),
           (('XDEL', 'stream', '1-1'), 1), (('RENAME', 'v:1', 'v:one'), b'OK'), (('DEL', 'v:2'), 1), (('UNLINK', 'v:3'), 1),
           (('DEL', *[f'v:{i}' for i in range(8, 16)]), 8)]
    for command, wanted in one:
        run.check(f'{label}: at the limit {" ".join(map(str, command))[:40]}', c.cmd(*command), wanted)

    # The same inside EXEC, each time with the server filled up again.
    refill = lambda tag: pipeline(c, [('SET', f'{tag}:{j}', b'v' * 1000) for j in range(200)], 200)
    inside = [([('DEL', 'v:20')], [1]), ([('UNLINK', 'v:21')], [1]), ([('LPOP', 'list')], [b'c']), ([('SREM', 'set', 'b')], [1]),
              ([('HDEL', 'hash', 'c')], [1]), ([('ZREM', 'zset', 'c')], [1]), ([('EXPIRE', 'plain', 500)], [1]),
              ([('PERSIST', 'plain')], [1]), ([('GET', 'counter'), ('DEL', 'v:22')], [b'5', 1]),
              ([('DEL', 'v:23', 'v:24', 'v:25', 'v:26')], [4]), ([('RENAME', 'v:27', 'v:renamed')], [b'OK'])]
    for number, (commands, wanted) in enumerate(inside):
        refill(f'again{number}')
        c.cmd('MULTI')
        queued = [c.cmd(*command) for command in commands]
        run.check(f'{label}: at the limit MULTI, {" and ".join(command[0] for command in commands)}, EXEC',
                  (queued, c.cmd('EXEC')), ([b'QUEUED'] * len(commands), wanted))
    if not oracle: together(run, label, c, port)
    loads(run, label, c, oracle)


def together(run, label, c, port):
    """EXECs of 8 connections that write the same 8 keys and pass the limit together. Each is let in
    or refused when it begins, also after a conflict made it start again: a command in its middle is
    not refused, and what one of them did is there."""
    limit(c, 'noeviction', 16 * MB)
    assert not refused(pipeline(c, [('SET', f'base:{i}', b'v' * 1000) for i in range(8000)], 1000))
    own, shared = [f'own:{i}' for i in range(8)], [f'shared:{i}' for i in range(8)]
    conns = [Resp(port) for _ in own]
    encode = lambda *args: b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n%s\r\n' % (len(a), a) for a in (x if isinstance(x, bytes) else str(x).encode() for x in args))
    wrong, whole, over, again = [], 0, 0, info(c, 'atomic_txn_retries')
    for n in range(60):
        c.cmd('DEL', 'log', *own, *shared)
        frames = [b''.join(encode(*x) for x in (
            ('MULTI',), ('MSET', *(x for key in shared for x in (key, b'%d' % i * 20000))), ('SET', own[i], b'o' * 1200000),
            ('RPUSH', 'log', i), ('EXEC',))) for i in range(8)]
        threads = [threading.Thread(target=conn.sock.sendall, args=(frame,)) for conn, frame in zip(conns, frames)]
        for conn in conns: conn.sock.settimeout(60)
        for t in threads: t.start()
        entered = 0
        for conn in conns:
            assert conn.read() == b'OK'
            queued, reply = [conn.read() for _ in range(3)], conn.read()
            if isinstance(reply, list) and not refused(queued) and reply[:2] == [b'OK', b'OK'] and isinstance(reply[2], int): entered += 1
            elif not (isinstance(reply, dict) and ('because of: OOM' in reply['error'] or
                                                   refused(queued) and 'previous errors' in reply['error'])):
                wrong.append((n, queued, str(reply)[:120]))
        for t in threads: t.join()
        whole += entered
        over += info(c, 'used_memory') > 16 * MB
        if c.cmd('LLEN', 'log') != entered: wrong.append((n, entered, 'let in, but in the list', c.cmd('LLEN', 'log')))
    for conn in conns: conn.sock.close()
    print(f'{label}: {whole} of 480 EXECs let in, above the limit after {over} of 60 rounds, {info(c, "atomic_txn_retries") - again} started again', flush=True)
    run.check(f'{label}: 480 EXECs that pass the limit together: refused in their middle, or in parts', wrong[:3], [])
    run.check(f'{label}: rounds that ended above the limit', over, lambda n: n > 0)


def search(run, label, c, oracle):
    size = 24 * MB
    limit(c, 'volatile-lru', size)
    n = 0
    while not refused(pipeline(c, [('SET', 'p:%07d' % (n + j), 'v' * 40) for j in range(2000)], 1000)):
        n += 2000
    pipeline(c, [('DEL', 'p:%07d' % j) for j in range(20)])
    c.cmd('SET', 'thekey', 'v', 'EX', 100000)
    before = info(c, 'eviction_examined_slots')
    replies = [c.cmd('SET', 'thekey', 'w' * 4000, 'EX', 100000) for _ in range(100)]
    run.check(f'{label}: the only key with a deadline cannot be evicted for itself, refused', refused(replies), 100)
    run.check(f'{label}: slots looked at for 100 refused writes beside {n} keys without a deadline',
              info(c, 'eviction_examined_slots') - before, lambda slots: slots <= 100 * 64)
    # Few keys with a deadline among many without: found, not searched for.
    pipeline(c, [('DEL', 'p:%07d' % j) for j in range(20, 3000)])
    pipeline(c, [('SET', f'ttl:{j}', 'x' * 1000, 'EX', 100000) for j in range(50)])
    while not refused(pipeline(c, [('SET', 'q:%07d' % (n + j), 'v' * 40) for j in range(500)], 500)):
        n += 500
    run.check(f'{label}: every key with a deadline was evicted before a write was refused',
              sum(pipeline(c, [('EXISTS', f'ttl:{j}') for j in range(50)])), lambda left: left <= 1)

    # The tables follow their population down, whichever way the keys leave.
    limit(c, 'noeviction', 512 * MB)
    pipeline(c, [('SET', 'e:%07d' % j, 'v', 'PX', 3000) for j in range(200000)], 2000)
    c.cmd('SET', 'stays', 'v', 'EX', 100000)
    run.check(f'{label}: 200,000 keys expire', settled(c, 'expired_keys', lambda e: e >= 200000, 20), lambda e: e >= 200000)
    run.check(f'{label}: the deadline calendar of the one that is left',
              settled(c, 'expiry_calendar_bytes', lambda b: b < 64 * KB), lambda b: b < 64 * KB)
    capacity = lambda: c.cmd('DEBUG', 'REHASH-STATE')[2]
    deadline = time.monotonic() + 5
    while capacity() > 4096 and time.monotonic() < deadline:
        time.sleep(.05)
    run.check(f'{label}: slots of the table with one key', capacity(), lambda slots: slots <= 4096)


DEBUG = ['--enable-debug-command', 'yes']
CASES = {'evict': [], 'save': [], 'frees': ['--shards', '4', *DEBUG], 'search': ['--shards', '1', *DEBUG]}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--case', choices=sorted(CASES), required=True)
    p.add_argument('--legs', default='all', help='all, or one of: ' + ' '.join(n for n, _ in legs()))
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    failures = 0
    for binary, oracle in [(args.oracle, True), (args.binary, False)]:
        if oracle and args.case == 'search': continue  # looks at the server's own figures
        run = Run(args, binary, oracle)
        for label, extra in ([('redis', [])] if oracle else legs()):
            if not oracle and args.legs not in ('all', label): continue
            args.databases = 1 if 'db1' in label else 16
            try:
                with Server(run, label, '1s', extra=list(extra) + (DEBUG if oracle else CASES[args.case])) as server, \
                        Resp(server.port) as c:
                    c.sock.settimeout(60)
                    if args.case == 'evict': evict(run, label, c, oracle)
                    if args.case == 'save': save(run, label, c, server.port, oracle)
                    if args.case == 'frees': frees(run, label, c, server.port, oracle)
                    if args.case == 'search': search(run, label, c, oracle)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'memory_full {args.case}: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
