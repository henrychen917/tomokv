#!/usr/bin/env python3
"""A paused read together with a feature that shares its state (docs/design/long-reads.md, "Features").

usage: v13_pause_pairs.py PORT TEST...     the server is started by the caller, and flushed here

 tracking   client tracking: a write during the pause; its invalidation arrives, and behind the reply
 script     a long read inside EVAL and MULTI/EXEC: the reply of the plain read, and no pause
 many N     N long reads at once: all right; how long GETs of another process wait meanwhile
 together   GET, long read, GET in one pipeline: in order
 kill       CLIENT KILL, a closed socket, FLUSHALL and BGSAVE while reads of nine kinds are paused
 moves      shards change their owner (DEBUG HANDOFF; --enable-debug-command yes) under paused reads
 held       with --reorder 1: reads that are held back and reads that are paused on one worker
 objects    the key of a paused read is deleted, expired, renamed, replaced, trimmed: the reader answers
            the object of its start
 packed     two readers of each packed type while one field, member, score or element changes per write
 torn       a writer goes through a large string with SETRANGE and BITFIELD: every paused GETRANGE and
            DUMP shows one instant of it
 parts      a read of large keys on several shards of one worker: that is one task, and each part pauses by itself
 atomics    moves and transactions over several shards and snapshots go on, in the containers that are read
            and beside them: every long read pauses all the same, and shows one instant
 silent     nobody else asks anything: who waits for a paused read is rung by its end, a sleep has no limit
 views      with --read-local 1: the view of a large hash is built go by go, beside writes, moves and FLUSHALL, and
            nobody waits for it (docs/design/long-reads.md, "Views")
"""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import _lib
import os
import random
import re
import socket
import struct
import sys
import threading
import time

from v13_pause_diff import Conn, canon_set, enc, info

port = 0
bad = 0


def ok(cond, text):
    global bad
    bad += not cond
    print('%s %s' % ('ok  ' if cond else 'FAIL', text))


def values(raw):
    """A reply of one bulk string, or of an array of them, as what they hold."""
    if raw[:1] == b'$':
        return None if raw[1:2] == b'-' else raw[raw.index(b'\r\n') + 2:-2]
    out, at = [], raw.index(b'\r\n') + 2
    while at < len(raw):
        end = raw.index(b'\r\n', at)
        n = int(raw[at + 1:end])
        out.append(raw[end + 2:end + 2 + n] if n >= 0 else None)
        at = end + 2 + (n + 2 if n >= 0 else 0)
    return out


def fill(c, n=200000):
    c.cmd('FLUSHALL')
    for j in range(0, n, 1000):
        c.pipe([('RPUSH', 'big') + tuple(('e%d' % i for i in range(j, j + 1000))), ('HSET',
                'bigh') + tuple((x for i in range(j, j + 1000) for x in ('f%d' % i, 'v%d' % i)))])


def tracking():
    """A key is written while a read of it is paused. The client caches what it reads: the invalidation has to arrive, and after the reply (or the old rows stay cached)."""
    c = Conn(port)
    fill(c)
    containers(c, 60000)
    g = {}
    cases = {'HGETALL': (('HGETALL', 'bigh'), lambda v: ('HSET', 'bigh', 'f1', v)), 'LRANGE': (('LRANGE', 'big',
            0, -1), lambda v: ('LSET', 'big', 1, v)), 'SMEMBERS': (('SMEMBERS', 's1'), lambda v: ('SADD', 's1',
            v)), 'ZRANGE': (('ZRANGE', 'z1', 0, -1), lambda v: ('ZADD', 'z1', 5, v)), 'SUNION': (('SUNION',
            's1', 's2'), lambda v: ('SADD', 's2', v)), 'SORT_RO': (('SORT_RO', 'big', 'ALPHA'),
            lambda v: ('LSET', 'big', 1, v))}
    good = True
    for name, (read, write) in cases.items():
        during = after_reply = before_reply = lost = old = 0
        for i in range(12):
            t = Conn(port)
            t.cmd('HELLO', 3)
            t.cmd('CLIENT', 'TRACKING', 'ON')
            val = 'v%s%d' % (name, i)
            t.s.sendall(enc(*read))
            time.sleep(0.002)
            c.cmd(*write(val))
            paused = info(c, 'long_yield_pins') > 0
            first = t.raw()
            t.s.settimeout(1.0)
            try:
                second = t.raw()
            except (socket.timeout, TimeoutError):
                second = None
            t.s.close()
            reply = first if first[:1] != b'>' else second
            if not paused:
                continue
            during += 1
            old += reply is not None and val.encode() not in reply
            if first[:1] == b'>':
                before_reply += 1
            elif second is None:
                lost += 1
            else:
                after_reply += 1
        g[name] = '%d writes during a pause: invalidation after the reply %d, before it %d, never %d (reply shows the state before the write: %d)' % (during,
                after_reply, before_reply, lost, old)
        good = good and (not lost) and (not (before_reply and old))
        print('     tracking %-8s %s' % (name, g[name]))
    ok(good, 'client tracking: no cached reply stays without its invalidation')


def script():
    c = Conn(port)
    fill(c)
    before = info(c, 'long_yield_commands')
    plain = c.cmd('LRANGE', 'big', 0, -1)
    mid = info(c, 'long_yield_commands')
    ev = c.cmd('EVAL', "return redis.call('LRANGE', KEYS[1], 0, -1)", 1, 'big')
    ex = c.pipe([('MULTI',), ('LRANGE', 'big', 0, -1), ('HGETALL', 'bigh'), ('EXEC',)])[-1]
    after = info(c, 'long_yield_commands')
    ok(ev == plain, 'EVAL returns the reply of the plain read')
    ok(ex.startswith(b'*2\r\n' + plain), 'EXEC returns it too')
    ok(mid - before == 1 and after == mid, 'the plain read paused (%d), the atomic units did not (%d)' % (mid - before,
            after - mid))


def probe_process(q, stop):
    p = Conn(port)
    lat = []
    while not stop.is_set():
        t = time.perf_counter()
        p.cmd('GET', 'k')
        lat.append(time.perf_counter() - t)
        time.sleep(0.0002)
    q.put(lat)


def many(n):
    import multiprocessing as mp, selectors
    c = Conn(port)
    m = 20000
    c.cmd('FLUSHALL')
    c.cmd('SET', 'k', 'v')
    for j in range(0, m, 1000):
        c.cmd('RPUSH', 'big', *['e%d' % i for i in range(j, j + 1000)])
    want = c.cmd('LRANGE', 'big', 0, -1)
    conns = [Conn(port) for _ in range(n)]
    ctx = mp.get_context('fork')
    q, stop = (ctx.Queue(), ctx.Event())
    sel = selectors.DefaultSelector()
    got = {x: [] for x in conns}
    size = {x: 0 for x in conns}
    for x in conns:
        x.s.setblocking(False)
        sel.register(x.s, selectors.EVENT_READ, x)
    pr = ctx.Process(target=probe_process, args=(q, stop))
    pr.start()
    time.sleep(0.2)
    s0 = info(c, 'long_yield_slices')
    req = enc('LRANGE', 'big', 0, -1)
    t0 = time.perf_counter()
    for x in conns:
        x.s.send(req)
    left = n
    while left:
        for key, _ in sel.select():
            x = key.data
            d = x.s.recv(1 << 20)
            got[x].append(d)
            size[x] += len(d)
            if size[x] >= len(want):
                sel.unregister(x.s)
                left -= 1
    dt = time.perf_counter() - t0
    stop.set()
    lat = q.get()
    pr.join()
    good = sum((b''.join(v) == want for v in got.values()))
    lat = sorted(lat[len(lat) // 20:])
    s1 = info(c, 'long_yield_slices')
    ok(good == n and info(c, 'long_yield_pins') == 0, '%d LRANGE of %d rows at once: %d right, %.0f ms for all, %d slices; GETs of another process meanwhile: %d, median %.2f ms, p99 %.2f, max %.2f' % (n,
            m, good, dt * 1000.0, s1 - s0, len(lat), lat[len(lat) // 2] * 1000.0,
            lat[int(len(lat) * 0.99)] * 1000.0, lat[-1] * 1000.0))


def kill():
    c = Conn(port)
    n = 200000
    fill(c, n)
    for j in range(0, n, 1000):
        c.pipe([('SADD', 's1') + tuple(('m%d' % i for i in range(j, j + 1000))), ('SADD',
                's2') + tuple(('m%d' % (i + 500) for i in range(j, j + 1000))), ('GEOADD',
                'g') + tuple((x for i in range(j, j + 1000) for x in ('%f' % (i % 170 + i * 1e-05),
                '%f' % (i % 80), 'g%d' % i)))])
    c.pipe([('XADD', 'x', '%d-0' % (i + 1), 'f', i) for i in range(50000)])
    c.cmd('SETRANGE', 'b', 64 << 20, 'x')
    reads = [('SUNION', 's1', 's2'), ('SORT', 'big', 'ALPHA'), ('GEOSEARCH', 'g', 'FROMLONLAT', 5, 5,
            'BYRADIUS', 9000, 'km', 'ASC'), ('DUMP', 'bigh'), ('XRANGE', 'x', '-', '+'), ('BITPOS', 'b', 1),
            ('GETRANGE', 'b', 0, -1), ('HGETALL', 'bigh'), ('ZUNION', 2, 's1', 's2')]
    for how in ('CLIENT KILL', 'close', 'FLUSHALL', 'BGSAVE'):
        before = info(c, 'long_yield_commands')
        for r in reads:
            x = Conn(port)
            cid = x.cmd('CLIENT', 'ID')[1:].strip().decode()
            x.s.sendall(enc(*r))
            time.sleep(0.003)
            if how == 'CLIENT KILL':
                c.cmd('CLIENT', 'KILL', 'ID', cid)
            elif how == 'close':
                x.s.close()
            elif how == 'BGSAVE':
                c.cmd('BGSAVE')
                x.raw()
            elif r is reads[-1]:
                c.cmd('FLUSHALL')
            else:
                x.raw()
        for _ in range(200):
            if info(c, 'long_yield_pins') == 0 and b'rdb_bgsave_in_progress:0' in c.cmd('INFO', 'persistence'):
                break
            time.sleep(0.05)
        ok(info(c, 'long_yield_pins') == 0 and c.cmd('PING') == b'+PONG\r\n',
                '%s during %d long reads of 9 kinds: %d paused, versions left %d, server alive' % (how,
                len(reads), info(c, 'long_yield_commands') - before, info(c, 'long_yield_pins')))
        if how == 'FLUSHALL':
            return kill_rest(c)


def kill_rest(c):
    ok(c.cmd('DBSIZE') == b':0\r\n', 'after FLUSHALL the store is empty')


def together():
    c = Conn(port)
    fill(c)
    c.cmd('SET', 'a', '1')
    c.cmd('SET', 'z', '2')
    want = c.cmd('LRANGE', 'big', 0, -1)
    x = Conn(port)
    other = Conn(port)
    lat = []
    for _ in range(20):
        x.s.sendall(enc('GET', 'a') + enc('LRANGE', 'big', 0, -1) + enc('GET', 'z'))
        t = time.perf_counter()
        r = other.cmd('GET', 'a')
        lat.append(time.perf_counter() - t)
        got = [x.raw() for _ in range(3)]
        if got != [b'$1\r\n1\r\n', want, b'$1\r\n2\r\n']:
            return ok(False, 'replies of one pipeline in order')
    ok(True, 'GET, long read, GET in one pipeline: replies in order; a GET of another connection meanwhile: median %.2f ms, max %.2f ms' % (sorted(lat)[10] * 1000.0,
            max(lat) * 1000.0))
FORMS = [('SUNION', 's1', 's2'), ('SINTER', 's1', 's2'), ('SDIFF', 's1', 's2'), ('ZUNION', 2, 'z1', 'z2',
        'WITHSCORES'), ('ZINTER', 2, 'z1', 'z2'), ('SORT', 'big', 'ALPHA'), ('LRANGE', 'big', 0, -1),
        ('HGETALL', 'bigh'), ('DUMP', 'bigh'), ('XRANGE', 'x', '-', '+'), ('GEOSEARCH', 'g', 'FROMLONLAT', 5, 5,
        'BYRADIUS', 9000, 'km', 'ASC'), ('BITPOS', 'b', 1), ('SMEMBERS', 's1'), ('ZRANGE', 'z1', 0, -1)]


def canon(form, raw):
    return canon_set(raw) if form[0] in ('SUNION', 'SINTER', 'SDIFF', 'SMEMBERS') else raw


def containers(c, n=60000):
    fill(c, n)
    for j in range(0, n, 1000):
        r = range(j, j + 1000)
        c.pipe([('SADD', 's1') + tuple(('m%d' % i for i in r)), ('SADD',
                's2') + tuple(('m%d' % (i + n // 2) for i in r)), ('ZADD',
                'z1') + tuple((x for i in r for x in (i % 97, 'm%d' % i))), ('ZADD',
                'z2') + tuple((x for i in r for x in (-(i % 13), 'm%d' % (i + n // 2)))), ('GEOADD',
                'g') + tuple((x for i in r for x in ('%f' % (i % 170 + i * 1e-05), '%f' % (i % 80),
                'g%d' % i)))])
    c.pipe([('XADD', 'x', '%d-0' % (i + 1), 'f', i) for i in range(20000)])
    c.cmd('SETRANGE', 'b', 16 << 20, 'x')
    return {f: canon(f, c.cmd(*f)) for f in FORMS}


def moves(secs=12.0):
    """Shards change their owner all the time (DEBUG HANDOFF) while parts and answers are paused on them."""
    c = Conn(port)
    want = containers(c)
    stop = [False]
    wrong = []
    n = [0, 0]
    before = info(c, 'long_yield_commands')
    status = lambda: dict((x.split('=') for x in c.cmd('DEBUG', 'HANDOFF').split(b'\r\n')[1].decode().split()))
    m0 = int(status()['moved'])

    def reader(seed):
        x = Conn(port)
        rnd = random.Random(seed)
        while not stop[0]:
            f = rnd.choice(FORMS)
            got = canon(f, x.cmd(*f))
            n[0] += 1
            if got != want[f]:
                wrong.append(f)

    def counter(seed):
        x = Conn(port)
        v = {}
        while not stop[0]:
            ks = ['n:%d:%d' % (seed, i) for i in range(20)]
            r = x.pipe([('INCR', k) for k in ks] + [('GET', k) for k in ks])
            n[1] += len(r)
            for i, k in enumerate(ks):
                v[k] = v.get(k, 0) + 1
                t = b'%d' % v[k]
                if r[i] != b':' + t + b'\r\n' or r[20 + i] != b'$%d\r\n%s\r\n' % (len(t), t):
                    wrong.append(k)

    def mover():
        x = Conn(port)
        rnd = random.Random(5)
        shards = info(x, 'placement_shards')
        while not stop[0]:
            x.cmd('DEBUG', 'HANDOFF', rnd.randrange(shards), rnd.randrange(4))
            time.sleep(0.002)
    ts = [threading.Thread(target=reader, args=(i,)) for i in range(4)] + [threading.Thread(target=counter,
            args=(i,)) for i in range(3)] + [threading.Thread(target=mover)]
    for t in ts:
        t.start()
    time.sleep(secs)
    stop[0] = True
    for t in ts:
        t.join()
    st = status()
    left = info(c, 'long_yield_pins')
    paused = info(c, 'long_yield_commands') - before
    moved = int(st['moved']) - m0
    ok(not wrong and left == 0 and (moved > 0) and (paused > 0),
            'shard moves while reads are paused: %d long replies and %d short ones right (%d wrong), %d paused, %d shards moved, %s lifted, versions left %d' % (n[0],
            n[1], len(wrong), paused, moved, st['lifted'], left))


def spanned_pause(before, held, sample, after):
    # The held queue was nonempty or admitted work between the two
    # observations of this worker. If more reads remain than arrived in
    # between, at least one old read spanned the observation.
    return (before['pending'] > 0 and
            before['owner'] == held['owner'] == sample['owner'] == after['owner'] and
            (sample['held_now'] > 0 or sample['held_admissions'] > held['held_admissions']) and
            0 <= after['admissions'] - before['admissions'] < after['pending'])


def held_during_pause(attempts, depth):
    # DEBUG on a shard can drain its held queue. First start a batch that
    # pauses, then send a fresh batch to the same bitmap from another client.
    # REORDER-STATE reads the published queue without dispatching a shard command.
    def connect():
        return _lib.Conn('127.0.0.1', port)

    def client(wanted):
        return closing(_lib.landed(connect, lambda c: c.must('DEBUG', 'IO-THREAD'), wanted))

    def trial(ctl, first, second, key, shard):
        batch = _lib.encode('BITCOUNT', key) * depth

        def paused():
            body = ctl.must('DEBUG', 'LONG-YIELD-DIAGNOSTICS', shard)
            return {k: int(v) for k, v in (line.split(':') for line in body.decode().splitlines())}

        def queue(owner):
            for line in ctl.must('DEBUG', 'REORDER-STATE').decode().splitlines():
                row = dict(item.split('=') for item in line.split())
                if int(row['owner']) == owner:
                    return {k: int(row[k]) for k in ('owner', 'held_now', 'held_admissions')}
            raise AssertionError(f'missing reorder owner {owner}')

        first.raw(batch)
        for _ in range(depth):
            before = paused()
            if before['pending']:
                break
        held = queue(before['owner'])
        second.raw(batch)
        for _ in range(depth):
            sample = queue(before['owner'])
            if sample['held_now'] or sample['held_admissions'] > held['held_admissions']:
                break
        after = paused()
        for reader in (first, second):
            for _ in range(depth):
                # SETRANGE writes just 'x' past the zero-filled gap.
                assert reader.read() == ord('x').bit_count()
        return spanned_pause(before, held, sample, after)

    # A local batch can bypass the held queue, and each worker learns its
    # own command costs. Change the bitmap owner as well as the producer
    # instead of repeating a placement that never puts a read on hold.
    with closing(connect()) as probe:
        topo = _lib.topology(probe)
        assert len(topo.owners) > 1, 'the held batch needs a second worker'
        buckets = _lib.owner_buckets(probe, 'paused-bitmap', min(attempts, len(topo.owners)), topo=topo)
        keys = [bucket[0] for bucket in buckets.values()]
        size = probe.must('STRLEN', 'b')
        for attempt in range(attempts):
            key = keys[attempt % len(keys)]
            (shard, owner), = _lib.shards_of(probe, [key])
            producers = [tid for tid in topo.owners if tid != owner]
            sender = producers[attempt % len(producers)]
            assert probe.must('SETRANGE', key, size - 1, 'x') == size
            try:
                with client(owner) as ctl, client(owner) as first, client(sender) as second:
                    if trial(ctl, first, second, key, shard):
                        return True
            finally:
                assert probe.must('DEL', key) == 1
    return False


def held():
    """--reorder 1: observe a held queue beside a paused read on the same worker."""
    c = Conn(port)
    want = containers(c, 30000)
    c.cmd('SET', 'k', 'v')
    # Keep the original mixed pipelines. Reuse their round count and depth
    # as the bounded fresh-connection budget for the directed overlap.
    clients, rounds, depth = 16, 12, 6
    overlap = held_during_pause(rounds, depth)
    before = info(c, 'long_yield_commands')
    admitted = info(c, 'reorder_held_admissions')

    def run(seed):
        x = Conn(port)
        try:
            rnd = random.Random(seed)
            replies = 0
            for turn in range(rounds):
                fs = [rnd.choice(FORMS) for _ in range(depth)]
                cmds = [y for f in fs for y in (('GET', 'k'), f, ('INCR', 'n%d' % seed))]
                r = x.pipe(cmds)
                for i, f in enumerate(fs):
                    assert canon(f, r[3 * i + 1]) == want[f], f
                    assert r[3 * i] == b'$1\r\nv\r\n'
                    assert r[3 * i + 2] == b':%d\r\n' % (turn * depth + i + 1)
                replies += len(r)
            return replies
        finally:
            x.s.close()

    # A failed worker must fail the row even when the other pipelines drain.
    with ThreadPoolExecutor(max_workers=clients) as pool:
        replies = sum(pool.map(run, range(clients)))
    paused = info(c, 'long_yield_commands') - before
    admissions = info(c, 'reorder_held_admissions') - admitted
    pins = info(c, 'long_yield_pins')
    ok(overlap and paused > 0 and admissions > 0 and pins == 0,
       'reordering: %d replies right, %d paused, %d held admissions, overlap %s, pins left %d' %
       (replies, paused, admissions, overlap, pins))


def objects():
    """The object of a paused read goes away or changes completely: the reader answers the one of its start."""
    n = 200000
    rows = lambda verb, per: [(verb, 'obj') + tuple(x for i in range(j,
            j + 1000) for x in per(i)) for j in range(0, n, 1000)]
    kinds = {'list': (rows('RPUSH', lambda i: ('e%07d' % i,)), ('LRANGE', 'obj', 0, -1), ('LTRIM', 'obj', 5,
            6)),
             'set': (rows('SADD', lambda i: ('e%07d' % i,)), ('SMEMBERS', 'obj'), ('SPOP', 'obj', n - 2)),
             'zset': (rows('ZADD', lambda i: (i, 'e%07d' % i)), ('ZRANGE', 'obj', 0, -1), ('ZREMRANGEBYRANK',
                     'obj', 2, -1)),
             'hash': (rows('HSET', lambda i: ('f%d' % i, 'v%d' % i)), ('HGETALL', 'obj'), ('HSET', 'obj', 'f7',
                     'other')),
             'string': ([('SETRANGE', 'obj', 32 << 20, 'x')], ('GETRANGE', 'obj', 0, -1), ('SETRANGE', 'obj',
                     77, 'other'))}
    c, k = Conn(port), Conn(port)
    for kind, (build, read, change) in kinds.items():
        wrong, paused = [], 0
        for event in [('DEL', 'obj'), ('UNLINK', 'obj'), ('PEXPIRE', 'obj', 1), ('RENAME', 'obj', 'other'),
                      ('SET', 'obj', 'x'), ('FLUSHALL',), change]:
            c.cmd('FLUSHALL')
            c.pipe(build)
            want = canon_set(c.cmd(*read)) if kind == 'set' else c.cmd(*read)
            before = info(c, 'long_yield_commands')
            r = Conn(port)
            r.s.sendall(enc(*read))
            for _ in range(1000):  # on a busy machine the event could overtake the read
                if info(c, 'long_yield_commands') != before:
                    break
            k.cmd(*event)
            got = canon_set(r.raw()) if kind == 'set' else r.raw()
            if got != want:
                wrong.append(event[0])
            paused += info(c, 'long_yield_commands') - before
            r.s.close()
        left = info(c, 'long_yield_pins')
        ok(not wrong and paused and (not left),
                '%s: %d paused reads answer the object of their start (wrong: %s), versions left %d' % (
            kind, paused, wrong, left))


def packed():
    """Two readers of one packed key. Check every reply against an independent
    history, including the half step between removing and adding a set member."""
    depth = 32

    def run(c, kind, key):
        count = 1000 if kind == 'LRANGE' else 2048  # a pack of a list has 8 KB at most, as in Redis
        fields = [b'f%04d' % i for i in range(count)]

        def canonical(rows):
            assert isinstance(rows, list)
            if kind == 'SMEMBERS':
                return tuple(sorted(rows))
            if kind == 'LRANGE':
                return tuple(rows)
            assert len(rows) == 2 * count
            pairs = list(zip(rows[::2], rows[1::2]))
            return tuple(sorted(pairs) if kind == 'HGETALL' else pairs)

        def state():
            if kind == 'SMEMBERS':
                return tuple(sorted(k + v for k, v in items.items()))
            if kind == 'LRANGE':
                return tuple(k + v for k, v in items.items())
            if kind == 'HGETALL':
                return tuple(sorted(items.items()))
            return tuple(sorted(items.items(), key=lambda pair: (pair[1], pair[0])))

        items = dict.fromkeys(fields, b'0')
        for at in range(0, count, 256):
            group = fields[at:at + 256]
            if kind == 'HGETALL':
                n = c.must('HSET', key, *(x for k in group for x in (k, 0)))
            elif kind == 'SMEMBERS':
                n = c.must('SADD', key, *(k + b'0' for k in group))
            elif kind == 'LRANGE':
                n = c.must('RPUSH', key, *(k + b'0' for k in group)) - at
            else:
                n = c.must('ZADD', key, *(x for k in group for x in (0, k)))
            assert n == len(group)
        assert c.must('OBJECT', 'ENCODING', key) == b'listpack'
        query = (kind, key, *{'ZRANGE': (0, -1, 'WITHSCORES'), 'LRANGE': (0, -1)}.get(kind, ()))
        possible = {state(): 0}
        writes = []
        for field in fields[::count // 16]:
            if kind == 'SMEMBERS':
                del items[field]
                writes.append(('SREM', key, field + b'0'))
                possible[state()] = len(writes)
                writes.append(('SADD', key, field + b'1'))
            elif kind == 'HGETALL':
                writes.append(('HSET', key, field, 1))
            elif kind == 'LRANGE':
                writes.append(('LSET', key, fields.index(field), field + b'1'))
            else:
                writes.append(('ZADD', key, 1, field))
            items[field] = b'1'
            possible[state()] = len(writes)

        (shard, _), = _lib.shards_of(c, [key])

        def sample():
            raw = c.must('DEBUG', 'LONG-YIELD-DIAGNOSTICS', shard)
            return dict((k, int(v)) for k, v in (line.split(':') for line in raw.decode().splitlines()))

        def reader():
            return closing(_lib.Conn('127.0.0.1', port))

        # The same owner must still have more reads pending than it has
        # admitted since the first sample. One of them spanned the write.
        with reader() as first, reader() as second:
            batch = _lib.encode(*query) * depth
            first.raw(batch)
            second.raw(batch)
            for _ in range(depth):
                before = sample()
                if before['pending']:
                    break
            answer = {'SMEMBERS': 1, 'LRANGE': b'OK'}.get(kind, 0)
            assert c.must(*writes[0]) == answer
            after = sample()
            armed = (before['pending'] > 0 and before['owner'] == after['owner'] and
                     0 <= after['admissions'] - before['admissions'] < after['pending'])
            first.raw(batch)
            second.raw(batch)
            for write in writes[1:]:
                assert c.must(*write) == answer
            for client in (first, second):
                for i in range(2 * depth):
                    actual = canonical(client.read())
                    assert actual in possible, (kind, i, 'mixed state')
                    assert i < depth or possible[actual] > 0, (kind, i, 'stale after first write')
                assert canonical(client.must(*query)) == state()
        assert c.must('OBJECT', 'ENCODING', key) == b'listpack'
        return armed

    with closing(_lib.Conn('127.0.0.1', port)) as writer:
        writer.must('FLUSHALL')
        for kind in ('HGETALL', 'SMEMBERS', 'ZRANGE', 'LRANGE'):
            for trial in range(32):
                if run(writer, kind, f'packed-{kind}-{trial}'):
                    break
            else:
                raise AssertionError(f'no packed {kind} pin spanned a write')
            ok(True, f'packed {kind}: {4 * depth} replies, write during a pause on attempt {trial + 1}')


def torn(secs=8.0):
    """At any instant the first places of the value carry round r + 1 and the rest round r."""
    places, step = 2000, 4099
    c = Conn(port)
    c.cmd('FLUSHALL')
    c.cmd('SETRANGE', 'text', places * step - 1, 'x')
    stop, bad_reads = [False], []
    writes, reads = [0], {'GETRANGE': 0, 'part': 0, 'DUMP': 0}

    def writer():
        w, r = Conn(port), 0
        while not stop[0]:
            r += 1
            for base in range(0, places, 50):
                w.pipe([('SETRANGE', 'text', i * step, struct.pack('>I', r)) if i % 3 else
                        ('BITFIELD', 'text', 'SET', 'u32', i * step * 8, r) for i in range(base, base + 50)])
                writes[0] += 50
                if stop[0]:
                    return

    def reader(kind):
        x = Conn(port)
        first, count = (1000, 400) if kind == 'part' else (0, places)
        query = ('DUMP', 'text') if kind == 'DUMP' else ('GETRANGE', 'text', first * step,
                (first + count) * step - 1)
        while not stop[0]:
            raw = x.cmd(*query)
            at = raw.index(b'\r\n') + 2 + (6 if kind == 'DUMP' else 0)  # DUMP: type and length in front
            stamps = [struct.unpack_from('>I', raw, at + i * step)[0] for i in range(count)]
            if any(a < b for a, b in zip(stamps, stamps[1:])) or stamps[0] - stamps[-1] > 1:
                bad_reads.append((kind, stamps[0], stamps[-1]))
            reads[kind] += 1
    writer_first = threading.Thread(target=writer)
    writer_first.start()
    time.sleep(0.5)  # the first round is over: every place carries a stamp
    before = info(c, 'long_yield_commands')
    threads = [threading.Thread(target=reader, args=(kind,)) for kind in reads for _ in range(2)]
    for t in threads:
        t.start()
    time.sleep(secs)
    stop[0] = True
    for t in threads + [writer_first]:
        t.join()
    paused, left = info(c, 'long_yield_commands') - before, info(c, 'long_yield_pins')
    ok(not bad_reads and paused and (not left),
            '%s reads while %d writes went through the value: %d not of one instant %s, %d paused, versions left %d' % (
        reads, writes[0], len(bad_reads), bad_reads[:3], paused, left))


def parts(n=20000, keys=8):
    """All that a read has to do on one worker comes as one task. Each shard's part of it is long here."""
    c = Conn(port)
    c.cmd('FLUSHALL')
    strict = c.cmd('CONFIG', 'GET', 'strict-order').endswith(b'\r\n1\r\n')
    for k in range(keys):
        for j in range(0, n, 1000):
            r = range(j, j + 1000)
            c.pipe([('SADD', 's%d' % k) + tuple('m%d' % (i + k * 100) for i in r),
                    ('ZADD', 'z%d' % k) + tuple(x for i in r for x in (i % 97, 'm%d' % (i + k * 100)))])
    s, z = ['s%d' % k for k in range(keys)], ['z%d' % k for k in range(keys)]
    bad_, paused = [], {}
    for q in (('SUNION', *s), ('SINTER', *s), ('SDIFF', *s), ('SINTERCARD', keys, *s), ('ZUNION', keys, *z, 'WITHSCORES'),
              ('ZINTER', keys, *z), ('ZDIFF', keys, *z), ('ZINTERCARD', keys, *z)):
        before = info(c, 'long_yield_commands')
        got = c.cmd(*q)
        paused[q[0]] = info(c, 'long_yield_commands') - before
        whole = c.pipe([('MULTI',), q, ('EXEC',)])[-1][4:]  # a unit runs in one step
        if canon_set(got) != canon_set(whole):
            bad_.append(q[0])
    # Half of the shards that the keys can lie on, at least: a part per shard, and none forgotten.
    ok(not bad_ and (strict or min(paused.values()) >= keys // 2) and not info(c, 'long_yield_pins'),
       'reads of %d large keys: parts and answers that paused %s, wrong %s' % (keys, paused, bad_ or 'none'))


def silent(rounds=8):
    """No sleep has a limit (docs/design/sleep-and-wakeup.md). A wake that is lost does not show while other connections keep the
    workers awake, so here one read is paused, one other command waits for it or goes on beside it, and nobody
    asks anything until both are answered. A move of the shard is watched from a worker that has no part in it."""
    c = Conn(port)
    containers(c)
    reads = {'big': ('LRANGE', 'big', 0, -1), 'bigh': ('HGETALL', 'bigh'), 's1': ('SUNION', 's1', 's2'),
             'z1': ('ZRANGE', 'z1', 0, -1, 'WITHSCORES')}
    writes = {'big': ('LSET', 'big', 3, 'x'), 'bigh': ('HSET', 'bigh', 'f3', 'x'), 's1': ('SADD', 's1', 'x'),
              'z1': ('ZADD', 'z1', 7, 'x')}
    workers = {}
    for _ in range(128):
        x = Conn(port)
        workers.setdefault(int(x.cmd('DEBUG', 'IO-THREAD')[1:]), x)
    status = lambda x: dict(w.split('=') for w in x.cmd('DEBUG', 'HANDOFF').split(b'\r\n')[1].decode().split())
    reader, other = Conn(port), Conn(port)
    reader.s.settimeout(20)
    other.s.settimeout(20)
    before = info(c, 'long_yield_commands')
    lost, ended, open_ = [], {'moved': 0, 'lifted': 0}, []
    for i in range(rounds):
        for key, read in reads.items():
            for beside in (writes[key], ('BGSAVE',), ('MSET', 'big1', i, 'big2', i, 'big3', i, 'big4', i)):
                reader.s.sendall(enc(*read))
                time.sleep(0.001)
                try:
                    other.cmd(*beside)
                    reader.raw()
                except (socket.timeout, TimeoutError):
                    lost.append((key, beside[0]))
                    reader, other = Conn(port), Conn(port)
                    reader.s.settimeout(20)
                    other.s.settimeout(20)
            shard, owner = (int(x) for x in re.findall(rb':(\d+)', c.cmd('DEBUG', 'SHARDS', key)))
            to = next(w for w in workers if w != owner)
            watch = next(x for w, x in workers.items() if w not in (owner, to))
            was = status(watch)
            reader.s.sendall(enc(*read))
            time.sleep(0.001)
            started = watch.cmd('DEBUG', 'HANDOFF', shard, to).startswith(b'+')
            reader.raw()
            time.sleep(0.05)  # who has to act was rung by now, or sleeps on
            now = status(watch)
            for how in ended:
                ended[how] += int(now[how]) - int(was[how])
            if started and all(now[how] == was[how] for how in ended):
                open_.append(key)
    paused = info(c, 'long_yield_commands') - before
    ok(not lost and paused, 'nobody else asks: %d reads paused, without a reply: %s' % (paused, lost or 'none'))
    ok(not open_ and ended['moved'], 'moves of the shard that is read: %d done, %d called off, still open after the read: %s' %
       (ended['moved'], ended['lifted'], open_ or 'none'))
    ok(not info(c, 'park_wakes_missing') and not info(c, 'long_yield_pins'), 'no wake was missing, versions left %d' %
       info(c, 'long_yield_pins'))


def views(secs=6.0):
    """Readers on every worker, writers and moves on hashes of all sizes. Each field counts its writes: a reader never sees less
    than was answered before it asked, nor more than was sent. Then FLUSHALL in the middle of builds, and the longest wait of a short
    command beside them."""
    sizes = {'hv:10': (10, 100), 'hv:100': (100, 20), 'hv:1000': (1000, 8), 'hv:3000': (3000, 8), 'hv:9000': (9000, 8),
             'hv:wide': (3, 9000)}
    c = Conn(port)
    c.cmd('FLUSHALL')
    text = lambda n, size: (b'%d:' % n).ljust(size, b'.')
    seen = lambda value: int(value.split(b':')[0])

    def fill(first):
        for key, (fields, size) in sizes.items():
            for at in range(0, fields, 500):
                c.cmd('HSET', key, *(x for f in range(at, min(fields, at + 500)) for x in ('f%d' % f, text(first, size))))
    fill(0)
    sent = {k: [0] * n for k, (n, _) in sizes.items()}
    answered = {k: [0] * n for k, (n, _) in sizes.items()}
    stop, wrong, reads = [False], [], [0]
    built = info(c, 'read_local_hash_views_built')
    hits = info(c, 'read_local_hash_hits')

    def reader(seed):
        x, rnd = Conn(port), random.Random(seed)
        while not stop[0]:
            key = rnd.choice(list(sizes))
            fields = sizes[key][0]
            whole = rnd.random() < (0.3 if fields <= 1000 else 0.03)
            asked = range(fields) if whole else [rnd.randrange(fields) for _ in range(rnd.choice((1, 1, 1, 5)))]
            before = [answered[key][f] for f in asked]
            if whole:
                rows = values(x.cmd('HGETALL', key))
                got = dict(zip(rows[::2], rows[1::2]))
                found = [got.get(b'f%d' % f) for f in asked]
            elif len(asked) == 1:
                found = [values(x.cmd('HGET', key, 'f%d' % asked[0]))]
            else:
                found = values(x.cmd('HMGET', key, *('f%d' % f for f in asked)))
            for f, low, value in zip(asked, before, found):
                if value is None or not low <= seen(value) <= sent[key][f]:
                    wrong.append((key, f, low, value and value[:20], sent[key][f]))
            reads[0] += 1

    def writer():
        x, rnd = Conn(port), random.Random(99)
        while not stop[0]:
            key = rnd.choice(list(sizes))
            fields, size = sizes[key]
            f = rnd.randrange(fields)
            sent[key][f] += 1
            x.cmd('HSET', key, 'f%d' % f, text(sent[key][f], size))
            answered[key][f] = sent[key][f]
            time.sleep(rnd.choice((0, 0.001, 0.01)))

    def mover():
        x, rnd = Conn(port), random.Random(5)
        shards = [int(re.findall(rb':(\d+)', x.cmd('DEBUG', 'SHARDS', key))[0]) for key in sizes]
        while not stop[0]:
            x.cmd('DEBUG', 'HANDOFF', rnd.choice(shards), rnd.randrange(4))
            time.sleep(0.02)
    ts = [threading.Thread(target=reader, args=(i,)) for i in range(5)] + [threading.Thread(target=writer),
                                                                          threading.Thread(target=mover)]
    for t in ts:
        t.start()
    time.sleep(secs)
    stop[0] = True
    for t in ts:
        t.join()
    built, hits = info(c, 'read_local_hash_views_built') - built, info(c, 'read_local_hash_hits') - hits
    ok(not wrong and built > 20 and hits > 200, '%d reads beside writes and moves, %d answered from %d views: wrong %s' %
       (reads[0], hits, built, wrong[:3] or 'none'))
    # Everything goes in the middle of a build. What is read then is what was written then.
    stale = 0
    for i in range(1, 25):
        key = list(sizes)[i % len(sizes)]
        for _ in range(2 + i % 7):
            c.cmd('HGETALL', key)
        c.cmd('FLUSHALL')
        fill(i)
        for _ in range(30):
            stale += seen(values(c.cmd('HGET', key, 'f2'))) != i
    ok(not stale, 'FLUSHALL in the middle of builds: %d old values' % stale)
    # HLENs pay for the build of a large view that each write makes necessary. None of them does all of it. The slow log has the
    # time of each command by the clock of the server, also that of a read of all fields in one step, inside EXEC. A field
    # takes some 57 bytes of the view, and the bytes for views are divided among the shards.
    fields, rounds = min(8000, info(c, 'hash_view_limit') // info(c, 'placement_shards') // 64 // 500 * 500), 9
    for at in range(0, fields, 500):
        c.cmd('HSET', 'hv:hold', *(x for f in range(at, at + 500) for x in ('f%d' % f, 'v' * 8)))
    c.cmd('CONFIG', 'SET', 'slowlog-max-len', '10000')
    c.cmd('CONFIG', 'SET', 'slowlog-log-slower-than', '0')

    def times(name):  # an entry: number, time, duration, arguments
        return [int(n) for n in re.findall(rb':\d+\r\n:\d+\r\n:(\d+)\r\n\*2\r\n\$\d+\r\n' + name, c.cmd('SLOWLOG', 'GET', '10000'))]
    c.cmd('SLOWLOG', 'RESET')
    for _ in range(rounds):
        c.pipe([('MULTI',), ('HGETALL', 'hv:hold'), ('EXEC',)])
    whole = sorted(times(b'HGETALL'))[rounds // 2]
    longest = []
    built = info(c, 'read_local_hash_views_built')
    for i in range(rounds):
        c.cmd('HSET', 'hv:hold', 'f1', '%08d' % i)
        c.cmd('SLOWLOG', 'RESET')
        for _ in range(10):
            c.pipe([('HLEN', 'hv:hold')] * 500)
        longest.append(max(times(b'HLEN')))
    built = info(c, 'read_local_hash_views_built') - built
    c.cmd('CONFIG', 'SET', 'slowlog-log-slower-than', '10000')
    ok(built >= rounds and sorted(longest)[rounds // 2] < whole / 2,
       '%d views of %d fields, paid by HLENs: the longest of those held its worker for %d us, a read of all fields takes %d us' %
       (built, fields, sorted(longest)[rounds // 2], whole))
    c.cmd('FLUSHALL')


def atomics(n=60000, reads=25):
    """The versions that atomic writes and captures keep on a shard are no reason to read in one step."""
    c = Conn(port)
    c.cmd('FLUSHALL')
    strict = c.cmd('CONFIG', 'GET', 'strict-order').endswith(b'\r\n1\r\n')
    name = lambda i: 'e%07d' % (i % n)
    for j in range(0, n, 1000):
        r = range(j, j + 1000)
        c.pipe([('RPUSH', 'q') + tuple(name(i) for i in r), ('SADD', 's') + tuple(name(i) for i in r),
                ('ZADD', 'z') + tuple(x for i in r for x in (i, name(i))),
                ('HSET', 'h') + tuple(x for i in r for x in (name(i), 0)),
                ('HSET', 'deadlines') + tuple(x for i in r for x in (name(i), 0))])
    c.cmd('HPEXPIRE', 'deadlines', 10 ** 9, 'FIELDS', 2, name(1), name(n // 2))
    size = 8 << 20
    c.cmd('SETRANGE', 'b', size, 'x')
    stamp, first, last = '%08d', name(0), name(n - 1)
    # One writer each. A round is atomic, or leaves one element between two keys.
    unit = lambda r, *cmds: [('MULTI',), *cmds, ('INCR', 'n%d' % (r % 8)), ('EXEC',)]
    rounds = {
        'LMOVE': lambda r: [('LMOVE', 'q', 'w%d' % (r % 8), 'LEFT', 'RIGHT'), ('LMOVE', 'w%d' % (r % 8), 'q', 'LEFT', 'RIGHT')],
        'SMOVE': lambda r: [('SMOVE', 's', 't%d' % (r % 8), name(r)), ('SMOVE', 't%d' % (r % 8), 's', name(r))],
        'EXEC z': lambda r: unit(r, ('ZADD', 'z', -r, first), ('ZADD', 'z', n + r, last)),
        'EXEC h': lambda r: unit(r, ('HSET', 'h', first, r), ('HSET', 'h', last, r)),
        'EXEC b': lambda r: unit(r, ('SETRANGE', 'b', 0, stamp % r), ('SETRANGE', 'b', size - 8, stamp % r)),
        'MSET': lambda r: [('MSET',) + tuple(x for k in range(8) for x in ('m%d' % (r * 8 + k & 1023), r))],
        'BGSAVE': lambda r: [('BGSAVE',), ('SET', 'k', r)]}
    stop, count = [False], dict.fromkeys(rounds, 0)

    def write(kind):
        x = Conn(port)
        while not stop[0]:
            count[kind] += 1
            x.pipe(rounds[kind](count[kind]))
    rows = lambda raw: raw.split(b'\r\n')[2::2]

    def queue(raw):  # the numbers go on by one, and at most one element is on its way
        got = [int(x[1:]) for x in rows(raw)]
        return n - 1 <= len(got) <= n and all((b - a) % n in (1, 2) for a, b in zip(got, got[1:])) and sum((b - a) % n == 2 for a, b in zip(got, got[1:])) <= 1

    def ends(raw):
        got = rows(raw)
        return len(got) == 2 * n and (int(got[1]) == 0 or -int(got[1]) == int(got[-1]) - n)

    def fields(raw):
        got = rows(raw)
        row = dict(zip(got[::2], got[1::2]))
        return len(row) == n and row[first.encode()] == row[last.encode()]

    all_of_them = lambda raw: len(rows(raw)) == n == len(set(rows(raw)))

    def copy(raw):
        x = Conn(port)
        x.cmd('RESTORE', 'copy', 0, raw[raw.index(b'\r\n') + 2:-2], 'REPLACE')
        return queue(x.cmd('LRANGE', 'copy', 0, -1))
    queries = {('LRANGE', 'q', 0, -1): queue, ('LPOS', 'q', 'none', 'COUNT', 0): lambda raw: raw == b'*0\r\n',
               ('LPOS', 'q', 'none', 'RANK', -1, 'COUNT', 0): lambda raw: raw == b'*0\r\n', ('DUMP', 'q'): copy,
               ('SORT_RO', 'q', 'ALPHA'): lambda raw: n - 1 <= len(rows(raw)) <= n and rows(raw) == sorted(set(rows(raw))),
               ('SMEMBERS', 's'): lambda raw: n - 1 <= len(set(rows(raw))) == len(rows(raw)) <= n,
               ('ZRANGE', 'z', 0, -1, 'WITHSCORES'): ends, ('HGETALL', 'h'): fields,
               ('HRANDFIELD', 'h', n): all_of_them, ('HKEYS', 'deadlines'): all_of_them,
               ('HRANDFIELD', 'deadlines', n - 1): lambda raw: len(rows(raw)) == n - 1 == len(set(rows(raw))),
               ('GETRANGE', 'b', 0, size - 1): lambda raw: raw[10:18] in (raw[-10:-2], bytes(8)),
               ('BITCOUNT', 'b'): lambda raw: raw[:1] == b':'}
    if strict:  # the engine of several keys answers in one step there, and SORT is one of its commands
        queries = {q: right for q, right in queries.items() if q[0] != 'SORT_RO'}
    ts = [threading.Thread(target=write, args=(kind,)) for kind in rounds]
    for t in ts:
        t.start()
    whole, wrong = {}, []
    for query, right in queries.items():
        copies = reads if query[0] == 'DUMP' else 0  # its check reads a list, too
        # A slice is as long as some commands of this load, and while those are long these rows can be one slice.
        # That passes. A state in which the server does not pause does not: it misses in every round.
        for _ in range(4):
            before = info(c, 'long_yield_commands')
            for _ in range(reads):
                if not right(c.cmd(*query)):
                    wrong.append(query[0])
            paused = info(c, 'long_yield_commands') - before
            if paused >= reads + copies:
                break
        else:
            whole[' '.join(map(str, query))] = '%d of %d' % (paused, reads + copies)
    stop[0] = True
    for t in ts:
        t.join()
    left = info(c, 'long_yield_pins')
    ok(not whole and not wrong and not left,
            '%d reads of %d kinds beside atomic writes %s: all paused (but %s), not of one instant: %s, versions left %d' % (
        reads * len(queries), len(queries), count, whole or 'none', wrong or 'none', left))


def main():
    global port
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    port, tests = int(sys.argv[1]), sys.argv[2:]
    while tests:
        name = tests.pop(0)
        if name == 'many':
            many(int(tests.pop(0)))
        else:
            globals()[name]()
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
