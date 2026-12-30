#!/usr/bin/env python3
"""Old versions of a key do not pile up while cleanup is held (docs/design/versions.md).

Situations in which cleanup of versions used to stop, each with the load that then made one
version per write, and what a write without a version of its own still owes its connection:
  cut    a read over several shards is held at its read point; one MSET above it, then plain SETs
         of one of its keys. The held read must still answer from before the MSET.
  own    a plain write changes a version that another connection made: its connection reads it at
         once, and with strict order it is answered only when everybody can read it.
  save   a BGSAVE captures the shards; one MSET, then plain SETs of one of its keys.
  pause  a BITCOUNT of a large string is paused while EXECs write the string, alone on its
         connection and in a pipeline with a GET behind it. Its connection must give the read
         point back, or every version made meanwhile stays.
Counts come from INFO (atomic_entries: version records ever made; atomic_pending_entries: those
alive; used_memory). No rate and no latency is asserted."""
import argparse
from pathlib import Path
import select
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server


def frame(*args):
    args = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n' % len(a) + a + b'\r\n' for a in args)


def pipeline(c, frames):
    c.sock.sendall(b''.join(frames))
    return [c.read() for _ in frames]


def stat(c, *names):
    text = c.cmd('INFO').decode(errors='replace')
    rows = dict(line.split(':', 1) for line in text.split('\r\n') if ':' in line and not line.startswith('#'))
    return [int(rows.get(n, 0)) if rows.get(n, '0').lstrip('-').isdigit() else rows.get(n) for n in names]


def spread_keys(c, prefix, want):
    """`want` keys on pairwise different shards."""
    found, seen = [], set()
    for start in range(0, 4000, 100):
        batch = ['%s:%d' % (prefix, i) for i in range(start, start + 100)]
        for key, (shard, _owner) in zip(batch, c.cmd('DEBUG', 'SHARDS', *batch)):
            if shard not in seen:
                seen.add(shard)
                found.append(key)
                if len(found) == want:
                    return found
    raise AssertionError('no %d shards for %s' % (want, prefix))


def wait(predicate, seconds):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(.02)
    return predicate()


def held_read(client, keys, label):
    """Sends a read over several keys that takes its read point and waits. Gives what reads the answer.
    With local reads the connection's own worker can serve an MGET, later and at a newer point. An
    EXEC of GETs takes its point when it is sent, in every mode."""
    if 'rl1' not in label:
        client.sock.sendall(frame('MGET', *keys))
        return client.read
    client.sock.sendall(frame('MULTI') + b''.join(frame('GET', k) for k in keys) + frame('EXEC'))
    return lambda: [client.read() for _ in range(len(keys) + 2)][-1]


def held_cut(run, label, server, strict):
    with server.client() as ctl, server.client() as reader, server.client() as writer:
        reader.sock.settimeout(15)
        keys = spread_keys(ctl, 'cut', 8)
        ctl.cmd('MSET', *sum(([k, 'old'] for k in keys), []))
        wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 5)
        ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 2000000)
        answer = held_read(reader, keys, label)       # for two seconds
        time.sleep(.1)
        ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 0)
        run.check(label + ' cut: MSET above the held read point', ctl.cmd('MSET', *sum(([k, 'new'] for k in keys), [])), b'OK')
        made, = stat(ctl, 'atomic_entries')
        replies = []
        for chunk in range(8):
            replies += pipeline(writer, [frame('SET', keys[0], 'plain-%d-%d' % (chunk, i)) for i in range(500)])
        made_after, alive = stat(ctl, 'atomic_entries', 'atomic_pending_entries')
        run.check(label + ' cut: 4000 plain SETs answered', replies.count(b'OK'), 4000)
        run.check(label + ' cut: 4000 plain SETs of one key make at most one version', made_after - made, lambda n: n <= 1)
        run.check(label + ' cut: versions alive stay those of the one MSET and one plain write', alive, lambda n: n <= 10)
        got = answer()
        if strict:
            # The strict reader takes no cut when it is sent: it may answer from after the MSET,
            # but then from all of it.
            whole = got == [b'old'] * 8 or (got[0] != b'old' and got[1:] == [b'new'] * 7)
            run.check(label + ' cut: the held read answers from one side of the MSET', (whole, got), (True, got))
        else:
            run.check(label + ' cut: the held read answers from before the MSET, whole', got, [b'old'] * 8)
        run.check(label + ' cut: the key has its last plain value', ctl.cmd('GET', keys[0]), b'plain-7-499')
        run.check(label + ' cut: the other keys have the MSET', ctl.cmd('MGET', *keys[1:]), [b'new'] * 7)
        run.check(label + ' cut: versions drain', wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 10), True)
        run.check(label + ' cut: no accounting underflow', stat(ctl, 'atomic_gauge_underflows')[0], 0)


def second_writer(run, label, server, strict):
    """A connection reads its own write when another connection made the key's newest version."""
    with server.client() as ctl:
        ctl.sock.settimeout(20)
        spread, owners = [], {}
        for start in range(0, 2000, 100):
            batch = ['two:%d' % i for i in range(start, start + 100)]
            for key, (_shard, owner) in zip(batch, ctl.cmd('DEBUG', 'SHARDS', *batch)):
                owners.setdefault(owner, []).append(key)
        first, second = sorted(owners)[:2]
        key, busy, other = owners[first][0], owners[first][1], owners[second][0]
        held, spare = [], []
        while len(held) < 4:           # all on one worker, and not on the one that will be busy
            c = server.client()
            c.sock.settimeout(20)
            (held if c.cmd('DEBUG', 'IO-THREAD') == second else spare).append(c)
            assert len(spare) < 400, 'no connections on the second worker'
        group, maker, mine, script = held
        try:
            for _ in range(3):
                ctl.cmd('MSET', key, 'base', other, 'base')
                wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 5)
                script.sock.sendall(frame('EVAL', 'local i=0 while i<40000000 do i=i+1 end return i', 1, busy))
                time.sleep(.1)         # what follows queues behind the script, in this order
                group.sock.sendall(frame('MSET', key, 'group', other, 'group'))
                time.sleep(.02)
                maker.sock.sendall(frame('SET', key, 'made'))
                time.sleep(.02)
                got = pipeline(mine, [frame('SET', key, 'mine'), frame('GET', key), frame('MGET', key, other),
                                      frame('APPEND', key, '+'), frame('GET', key)])
                for c in (script, group, maker):
                    c.read()
                # the MSET may be decided in between and win, but nothing older may show
                run.check(label + ' own: SET, GET, MGET, APPEND, GET of one pipeline',
                          (got[1], got[2][0], got[4]),
                          lambda v: v[0] in (b'mine', b'group') and v[1] in (b'mine', b'group') and
                          v[2] in (b'mine+', b'group', b'group+'))
            if strict:
                # A reply may come only when everybody sees the write. Others see a version from its
                # ticket on, and that is held back here.
                ctl.cmd('MSET', key, 'base', other, 'base')
                wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 5)
                run.check(label + ' own: hold the watermark', ctl.cmd('DEBUG', 'STRICT-M-HOLD', 'on'), b'OK')
                try:
                    group.sock.sendall(frame('MSET', key, 'group', other, 'group'))
                    time.sleep(.1)
                    maker.sock.sendall(frame('SET', key, 'made'))
                    time.sleep(.1)
                    mine.sock.sendall(frame('SET', key, 'mine'))
                    time.sleep(.2)
                    early = select.select([mine.sock], [], [], 0)[0]
                    run.check(label + ' own: another connection still reads the old value', ctl.cmd('GET', key), b'base')
                    run.check(label + ' own: and the writer has no reply yet', bool(early), False)
                finally:
                    ctl.cmd('DEBUG', 'STRICT-M-HOLD', 'off')
                run.check(label + ' own: all three writes are answered', [c.read() for c in (group, maker, mine)], [b'OK'] * 3)
                run.check(label + ' own: the last one stands', ctl.cmd('GET', key), b'mine')
        finally:
            for c in held + spare:
                c.__exit__()


def pairs(run, label, server):
    """What other features see of a write in place is what they see of any write. Every step runs on
    a key that has versions, held by a read point, and on a key that never had one."""
    with server.client() as ctl, server.client() as reader, server.client() as w, server.client() as x, \
            server.client() as events, server.client() as tracked:
        for c in (reader, x, events, tracked):
            c.sock.settimeout(15)
        kept, bare = spread_keys(ctl, 'pair', 8), spread_keys(ctl, 'bare', 8)
        ctl.cmd('CONFIG', 'SET', 'notify-keyspace-events', 'KEA')
        ctl.cmd('MSET', *sum(([k, 'old'] for k in kept), []))
        for k in bare:
            ctl.cmd('SET', k, 'old')
        wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 5)
        ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 3000000)
        answer = held_read(reader, kept, label)
        time.sleep(.1)
        ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 0)
        ctl.cmd('MSET', *sum(([k, 'new'] for k in kept), []))
        for k in kept + bare:
            w.cmd('SET', k, 'v')                      # the version that the next writes change
        made, = stat(ctl, 'atomic_entries')

        seen = {}
        for name, keys in (('kept', kept), ('bare', bare)):
            out = seen[name] = []
            a, b, c, d, e, f, g, h = keys
            x.cmd('WATCH', a)
            w.cmd('SET', a, 'other')
            out.append(('WATCH', pipeline(x, [frame('MULTI'), frame('SET', a, 'mine'), frame('EXEC')])[-1], w.cmd('GET', a)))
            x.cmd('WATCH', a)
            out.append(('WATCH, untouched', pipeline(x, [frame('MULTI'), frame('SET', a, 'mine'), frame('EXEC')])[-1]))
            events.cmd('SUBSCRIBE', '__keyspace@0__:' + b)
            w.cmd('SET', b, '1')
            w.cmd('INCR', b)
            w.cmd('DEL', b)
            w.cmd('SET', b, 'short', 'PX', '20')
            time.sleep(.06)
            w.cmd('SET', b, 'long')
            got = [events.read()[2] for _ in range(7)]
            # Before 1.3 already, `expired` of a key with versions can come behind the `set` that
            # replaced it. Only the control checks the order.
            out.append(('events', sorted(got)))
            order = got
            events.cmd('UNSUBSCRIBE')
            w.cmd('DEL', c)
            x.sock.sendall(frame('BLPOP', c, '5'))
            time.sleep(.05)
            w.cmd('RPUSH', c, 'pushed')
            out.append(('BLPOP', x.read()[1]))
            w.cmd('RPUSH', c, 'p', 'q', 'r')
            out.append(('list', w.cmd('LPOP', c), w.cmd('LRANGE', c, 0, -1), w.cmd('TYPE', c)))
            w.cmd('SET', d, 'abc')
            out.append(('string', w.cmd('APPEND', d, 'def'), w.cmd('SETRANGE', d, 1, 'XY'), w.cmd('GETDEL', d), w.cmd('EXISTS', d)))
            w.cmd('DEL', e)
            out.append(('hash', w.cmd('HSET', e, 'f', 1, 'g', 2), w.cmd('HINCRBY', e, 'f', 5), w.cmd('HGETALL', e), w.cmd('HDEL', e, 'f', 'g'),
                        w.cmd('EXISTS', e)))
            out.append(('deadline', w.cmd('EXPIRE', f, 100), w.cmd('TTL', f), w.cmd('PERSIST', f), w.cmd('TTL', f)))
            out.append(('script', w.cmd('EVAL', "redis.call('SET',KEYS[1],'s'); return redis.call('GET',KEYS[1])", 1, g), w.cmd('GET', g)))
            tracked.sock.sendall(frame('HELLO', 3) + frame('CLIENT', 'TRACKING', 'ON') + frame('GET', h))
            data = b''
            while not data.endswith(b'$1\r\nv\r\n'):  # until the server has read the key for this client
                data += tracked.sock.recv(65536)
            w.cmd('SET', h, 'changed')
            deadline, data = time.monotonic() + 3, b''
            while b'invalidate' not in data and time.monotonic() < deadline:
                if select.select([tracked.sock], [], [], .1)[0]:
                    data += tracked.sock.recv(65536)
            out.append(('invalidated', h.encode() in data and data.count(b'invalidate')))
        run.check(label + ' pairs: a key with versions behaves like a key without', seen['kept'], seen['bare'])
        run.check(label + ' pairs: the control itself: WATCH aborts, events, wake, invalidation',
                  (seen['bare'][0][1], seen['bare'][1][1], seen['bare'][3][1], seen['bare'][-1][1]), (None, [b'OK'], b'pushed', 1))
        run.check(label + ' pairs: the events in order', order,
                  [b'set', b'incrby', b'del', b'set', b'expire', b'expired', b'set'])
        after, = stat(ctl, 'atomic_entries')
        run.check(label + ' pairs: the writes went in place, but for a lapsed value, an EXEC and a script', after - made, lambda n: n <= 10)
        run.check(label + ' pairs: the read point held all the time', answer(), lambda v: v == [b'old'] * 8 or 'strict1' in label)
        ctl.cmd('CONFIG', 'SET', 'notify-keyspace-events', '')
        run.check(label + ' pairs: versions drain', wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 10), True)
        ctl.cmd('FLUSHALL')


def reserved(run, label, server):
    """A script and an EXEC that only reads reserve their keys, for as long as they wait for a busy
    worker or run. A write to such a key needs a version of its own once for each of them, and not
    every time. They still read one instant."""
    script = "local r={} for i,k in ipairs(KEYS) do r[i]=redis.call('GET',k) end return r"
    with server.client() as ctl, server.client() as reader, server.client() as w:
        reader.sock.settimeout(20)
        w.sock.settimeout(20)
        keys = spread_keys(ctl, 'resv', 8)
        for name, hook, frames in (
                ('EXEC', 'ATOMIC-FANOUT-DEFER', [frame('MULTI')] + [frame('GET', k) for k in keys] + [frame('EXEC')]),
                ('script', 'SCRIPT-STAGE-DEFER', [frame('EVAL', script, 8, *keys)])):
            pipeline(w, [frame('SET', k, 'old') for k in keys])
            wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 5)
            ctl.cmd('DEBUG', hook, 1200000)
            reader.sock.sendall(b''.join(frames))
            time.sleep(.1)
            ctl.cmd('DEBUG', hook, 0)
            before, = stat(ctl, 'atomic_entries')
            for i in range(0, 800, 8):
                pipeline(w, [frame('SET', k, f'new{i}') for k in keys])
            made = stat(ctl, 'atomic_entries')[0] - before
            run.check(f'{label} reserved by a waiting {name}: versions made by 800 writes to its 8 keys', made, lambda n: n <= 24)
            run.check(f'{label} reserved by a waiting {name}: the last write is read back', w.cmd('MGET', *keys), [b'new792'] * 8)
            got = [reader.read() for _ in frames][-1]
            run.check(f'{label} reserved by a waiting {name}: it reads one instant', got,
                      lambda v: v and len(v) == 8 and len(set(v)) == 1)
            run.check(f'{label} reserved by a waiting {name}: and the versions go',
                      wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 5), True)
        ctl.cmd('FLUSHALL')


def clients(run, label, server):
    """A client that waits, does not read its replies or has gone keeps no version back. And bytes
    that are on their way to a client do not change, although the key is written in place."""
    with server.client() as ctl, server.client() as w:
        w.sock.settimeout(20)
        keys, streams = spread_keys(ctl, 'cl', 8), spread_keys(ctl, 'st', 3)
        big = [spread_keys(ctl, 'big', 2)[i] for i in (0, 1)]
        for s in streams:
            w.cmd('XADD', s, '1-1', 'f', 'v')
        value = b'a' * (4 << 20)
        read = [frame('MGET', *keys), frame('GET', keys[0])]
        cases = {
            'blocked in XREAD': read + [frame('XREAD', 'BLOCK', 0, 'STREAMS', *streams, *['$'] * 3)] + read,
            'blocked in BLPOP': read + [frame('BLPOP', 'none:1', 'none:2', 0)] + read,
            'waiting for replicas': read + [frame('WAIT', 1, 0)] + read,
            'subscribed': read + [frame('SUBSCRIBE', 'channel')],
            'in MULTI': [frame('WATCH', *keys), frame('MULTI'), frame('MGET', *keys), frame('GET', keys[1])],
            'half a command': read + [b'*2\r\n$3\r\nGET\r\n$9\r\nab'],
            'not reading': [frame('GET', big[0])] * 16 + read,
        }
        w.cmd('SET', big[0], value)
        for name, frames in cases.items():
            with server.client() as c:
                c.sock.sendall(b''.join(frames))
                time.sleep(.1)
                for i in range(20):
                    w.cmd('MSET', *sum(([k, f'{name}{i}'] for k in keys), []))
                run.check(f'{label} clients: {name}: its reads keep nothing back',
                          wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 3), True)
        run.check(f'{label} clients: gone: nothing stays', wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 3), True)
        # The key gets a version from the MSET, which the writes behind it change in place. The held read
        # keeps the versions, so that this is what happens.
        ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 1500000)
        with server.client() as holder, server.client() as c:
            holder.sock.settimeout(20)
            c.sock.settimeout(20)
            answer = held_read(holder, keys, label)
            time.sleep(.1)
            ctl.cmd('DEBUG', 'ATOMIC-FANOUT-DEFER', 0)
            for key in big:
                w.cmd('MSET', key, value, keys[0], 'x', keys[1], 'y')
                w.cmd('SET', key, value)
            w.cmd('DEL', big[1])
            w.cmd('SET', big[1], value)
            c.sock.sendall(frame('GET', big[0]) + frame('GET', big[1]))
            time.sleep(.1)
            w.cmd('SETRANGE', big[0], 100, 'CHANGED')
            w.cmd('APPEND', big[0], 'tail')
            w.cmd('SETBIT', big[1], 7, 1)
            w.cmd('SET', big[1], 'short')
            run.check(f'{label} clients: a reply on its way keeps its bytes', [c.read() == value, c.read() == value], [True, True])
            run.check(f'{label} clients: and the next read has the new ones', (w.cmd('GETRANGE', big[0], 98, 108), w.cmd('STRLEN', big[0]),
                      w.cmd('GET', big[1])), (b'aaCHANGEDaa', len(value) + 4, b'short'))
            answer()
        ctl.cmd('FLUSHALL')


def during_save(run, label, server):
    with server.client() as ctl, server.client() as writer:
        ctl.sock.settimeout(30)
        keys = spread_keys(ctl, 'save', 8)
        value = 'v' * 100
        for start in range(0, 300000, 5000):
            pipeline(ctl, [frame('SET', 'pop:%d' % i, value) for i in range(start, start + 5000)])
        burst = [frame('SET', keys[0], 'plain-%d' % i) for i in range(3000)]
        seen = None
        for _attempt in range(4):     # the capture has to outlast the burst to say anything
            wait(lambda: stat(ctl, 'rdb_bgsave_in_progress')[0] == 0, 30)
            ctl.cmd('BGSAVE')
            mset = ctl.cmd('MSET', *sum(([k, 'group'] for k in keys), []))
            made, = stat(ctl, 'atomic_entries')
            replies = pipeline(writer, burst)
            made_after, running = stat(ctl, 'atomic_entries', 'rdb_bgsave_in_progress')
            if running == 1:
                seen = (mset, replies.count(b'OK'), made_after - made)
                break
        run.check(label + ' save: a capture outlasted the burst', seen is not None, True)
        if seen:
            run.check(label + ' save: the MSET and 3000 plain SETs were answered', seen[:2], (b'OK', 3000))
            run.check(label + ' save: 3000 plain SETs of one key make at most one version', seen[2], lambda n: n <= 1)
        run.check(label + ' save: the save ends', wait(lambda: stat(ctl, 'rdb_bgsave_in_progress')[0] == 0, 60), True)
        run.check(label + ' save: and succeeded', stat(ctl, 'rdb_last_bgsave_status')[0], 'ok')
        run.check(label + ' save: values', ctl.cmd('MGET', *keys), [b'plain-2999'] + [b'group'] * 7)
        run.check(label + ' save: versions drain', wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 10), True)
        ctl.cmd('FLUSHALL')


def paused_read(run, label, server, piped):
    tag = label + (' pause in a pipeline: ' if piped else ' pause: ')
    size = 16 << 20
    with server.client() as ctl:
        ctl.cmd('FLUSHALL')
        ctl.cmd('SET', 'big', '')
        for _ in range(size >> 20):
            ctl.cmd('APPEND', 'big', b'\0' * (1 << 20))
        ctl.cmd('SET', 'small', 'x')
        wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 5)
        base, = stat(ctl, 'used_memory')
        stop, counts, errors = threading.Event(), {'reads': 0, 'writes': 0}, []

        def reader():
            try:
                with server.client() as c:
                    c.sock.settimeout(30)
                    while not stop.is_set():
                        if piped:
                            got = pipeline(c, [frame('BITCOUNT', 'big'), frame('GET', 'small')])
                            assert isinstance(got[0], int) and got[1] == b'x', got
                        else:
                            assert isinstance(c.cmd('BITCOUNT', 'big'), int)
                        counts['reads'] += 1
            except Exception as exc:
                errors.append(repr(exc))

        def writer():
            try:
                with server.client() as c:
                    c.sock.settimeout(30)
                    bit = 1
                    while not stop.is_set():
                        got = pipeline(c, [frame('MULTI'), frame('SETBIT', 'big', 0, bit),
                                           frame('SETBIT', 'big', size * 8 - 1, bit), frame('EXEC')])
                        assert got[0] == b'OK' and isinstance(got[3], list), got
                        bit ^= 1
                        counts['writes'] += 1
            except Exception as exc:
                errors.append(repr(exc))

        threads = [threading.Thread(target=reader)] + [threading.Thread(target=writer) for _ in range(2)]
        for t in threads:
            t.start()
        peak, end = base, time.monotonic() + 2.5
        while time.monotonic() < end:
            peak = max(peak, stat(ctl, 'used_memory')[0])
            time.sleep(.05)
        stop.set()
        for t in threads:
            t.join()
        run.check(tag + 'no reader or writer failed', errors, [])
        run.check(tag + 'reads and EXECs ran', (counts['reads'] > 0, counts['writes'] > 0), (True, True))
        # Two EXECs in flight hold a copy each and the reader may hold one more: a handful of
        # values. Every version kept for the paused read was 17 to 300 times the value.
        run.check(tag + 'memory stays within a few copies of the value (peak / dataset)',
                  round(peak / base, 1), lambda ratio: ratio < 10)
        run.check(tag + 'versions drain', wait(lambda: stat(ctl, 'atomic_pending_entries')[0] == 0, 10), True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default='uring-0-16-0,epoll-0-16-0,uring-1-16-0,uring-0-1-0,uring-0-16-1,uring-0-16-0-1',
                   help='engine-strict-databases-readlocal[-reorder], comma separated')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, args.binary)
    for leg in args.legs.split(','):
        engine, strict, databases, read_local, *reorder = leg.split('-')
        args.databases = int(databases)
        label = f'{engine}-strict{strict}-db{databases}-rl{read_local}' + '-reorder' * len(reorder)
        extra = ['--net-io', engine, '--strict-order', strict, '--read-local', read_local,
                 '--enable-debug-command', 'yes'] + ['--reorder', '1'] * len(reorder)
        try:
            with Server(run, label, '1s', extra=extra) as server:
                held_cut(run, label, server, strict == '1')
                second_writer(run, label, server, strict == '1')
                pairs(run, label, server)
                clients(run, label, server)
                reserved(run, label, server)
                during_save(run, label, server)
                paused_read(run, label, server, False)
                paused_read(run, label, server, True)
        except Exception:
            traceback.print_exc()
            run.check(label + ': completed every case', False, True)
    failures = run.finish()
    print(f'versions_kept: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
