#!/usr/bin/env python3
"""The events of a key come in the order in which it was changed, whoever changes it (docs/design/keyspace-events.md).

keyspace_event_order.py HOST PORT [ROUNDS] [--exact]
    Two connections change a key at the same moment, one with a group or a SET, one with a DEL. Counts how often the
    last event does not describe the key afterwards. Never in Redis (--exact: here neither). Any server that runs.
keyspace_event_order.py --binary TOMOKV --port P --cores C --output DIR [--legs L,...] [--only SECTION,...]
    Boots the variants and tries, exactly: the pairs above, on each channel and with a pattern over both; a total order
    that the replies of counters show, also while shards move; a mirror that every event has to fit, with groups, moves
    of keys, expiry by a reader and by the cron, and eviction; changes beside an MSET that is not decided yet, and what
    it covers; pushes that serve blocked pops; pipelines that cross, or whose commands take effect in another order; a
    client that does not read, and a slow command ahead of an event. A connection's own events come in the order of its
    commands."""
import argparse
from pathlib import Path
import random
import re
import socket
import sys
import threading
import time
import traceback

from _lib import Conn, RespError, encode, topology

SETS = "return redis.call('SET',KEYS[1],'x')"
SETS_TWO = "redis.call('SET',KEYS[2],'y') return redis.call('SET',KEYS[1],'x')"
SET_DEL = "redis.call('SET',KEYS[1],'x') return redis.call('DEL',KEYS[2])"
PUSH = "redis.call('LPUSH',KEYS[1],'e') return redis.call('SET',KEYS[2],1)"
COUNT_TWO = "local x=redis.call('INCRBYFLOAT',KEYS[1],1) return {x,redis.call('INCRBY',KEYS[2],1)}"
GONE = {b'del', b'expired', b'evicted', b'rename_from'}  # the key is no longer there
STAYS = {b'expire', b'persist'}                          # it is there as before
BOTH = '__key*@0__:*'


class Listener(threading.Thread):
    """What one subscriber gets, as (route, key, event); route 0: keyspace, 1: keyevent."""
    def __init__(self, host, port, *names):
        super().__init__(daemon=True)
        self.c = Conn(host, port, timeout=120)
        self.got = []
        self.c.send('PSUBSCRIBE' if '*' in names[0] else 'SUBSCRIBE', *names)
        for _ in names:
            assert self.c.read()[0].endswith(b'subscribe')
        self.start()

    def run(self):
        try:
            while True:
                channel, message = self.c.read()[-2:]
                kind, name = channel.split(b':', 1)
                self.got.append((0, name, message) if kind.startswith(b'__keyspace') else (1, message, name))
        except (OSError, EOFError, ValueError):
            pass

    def wait(self, done, seconds=30):
        """Until `done(got)` holds. False if it does not in time."""
        end = time.monotonic() + seconds
        while not done(self.got):
            if time.monotonic() > end:
                return False
            time.sleep(.002)
        return True

    def of(self, key, route=None):
        key = key.encode()
        return [(r, e) for r, k, e in list(self.got) if k == key and route in (None, r)]

    def close(self):
        self.c.sock.shutdown(socket.SHUT_RDWR)
        self.join()
        self.c.close()


def slow(key, megabytes):
    """A plain command with an event that takes a millisecond or two for every 2 MB. Unlike a script it lets the later
    ones of its pipeline go ahead in relaxed order."""
    return encode('SETRANGE', key, megabytes << 20, 'x')


def call(conn, *args):
    conn.send(*args)
    reply = conn.read()
    assert not isinstance(reply, RespError), (args, reply)
    return reply


# ---- two changes at the same moment ----------------------------------------------------------------------
GROUPS = {
    'SET': lambda k, o: [('SET', k, 'x')],
    'EVAL of one key': lambda k, o: [('EVAL', SETS, 1, k)],
    'EVAL of two keys': lambda k, o: [('EVAL', SETS_TWO, 2, k, o)],
    'EXEC of one key': lambda k, o: [('MULTI',), ('SET', k, 'x'), ('EXEC',)],
    'EXEC of two keys': lambda k, o: [('MULTI',), ('SET', o, 'y'), ('SET', k, 'x'), ('EXEC',)],
    'MSET': lambda k, o: [('MSET', o, 'y', k, 'x')],
}


def pairs(host, port, rounds, exact, names=(BOTH,), routes=(0, 1)):
    """The first event of a round is that of the writer's own first change. Each change has its event."""
    control, writer, deleter = (Conn(host, port, timeout=10) for _ in range(3))
    ears = Listener(host, port, *names)
    before = call(control, 'CONFIG', 'GET', 'notify-keyspace-events')[1]
    call(control, 'CONFIG', 'SET', 'notify-keyspace-events', 'KEA')
    faults = []
    for name, commands in GROUPS.items():
        wrong = missing = turned = mixed = 0
        for i in range(rounds):
            key, other = f'keo:{len(name)}:{i % 97}', f'keo:other:{i % 89}'
            ears.got.clear()
            call(writer, 'SETRANGE', key, 0, 'before')
            todo = commands(key, other)
            if i % 2:
                deleter.send('DEL', key)
            for command in todo:
                writer.send(*command)
            if not i % 2:
                deleter.send('DEL', key)
            for _ in todo:
                writer.read()
            deleter.read()
            exists = call(control, 'EXISTS', key)
            ears.wait(lambda _: len(ears.of(key)) >= 3 * len(routes), 5)
            for route in routes:
                events = [e.decode() for _, e in ears.of(key, route)]
                if sorted(events) != ['del', 'set', 'setrange']:
                    missing += 1
                    continue
                turned += events[0] != 'setrange' and events.index('set') < events.index('setrange')
                wrong += (events[-1] == 'del') == bool(exists)
            both = ears.of(key)
            mixed += len(routes) == 2 and any(a[1] != b[1] or a[0] > b[0] for a, b in zip(both[::2], both[1::2]))
            call(control, 'DEL', key, other)
            ears.wait(lambda _: exists == 0 or len(ears.of(key)) >= 4 * len(routes), 5)
        bad = missing or turned or exact and (wrong or mixed)
        line = (f"{name}: {rounds} rounds, events missing {missing}, a connection's own order turned {turned}; "
                f"last event does not describe the key: {wrong}; the two channels not in step: {mixed}")
        print(f"{'FAIL' if bad else 'ok  '} {line}", flush=True)
        faults += [line] if bad else []
    call(control, 'CONFIG', 'SET', 'notify-keyspace-events', before)
    ears.close()
    return faults


def paired(host, port, databases):
    """Co-locating two channel families leaves exact names, manual publications and counts intact."""
    key = b'paired__:\x00key'
    writer, sub = Conn(host, port), Conn(host, port)
    try:
        for db in sorted({0, databases - 1}):
            space = f'__keyspace@{db}__:'.encode() + key
            event = f'__keyevent@{db}__:set'.encode()
            other = space + b':other'
            call(writer, 'SELECT', db)
            sub.send('SUBSCRIBE', space, event)
            assert sub.read() == [b'subscribe', space, 1]
            assert sub.read() == [b'subscribe', event, 2]
            assert call(writer, 'PUBSUB', 'NUMSUB', space, event, other) == [space, 1, event, 1, other, 0]
            assert call(writer, 'SET', key, 'x') == b'OK'
            assert call(writer, 'PUBLISH', other, 'unheard') == 0
            for channel in (space, event):
                assert call(writer, 'PUBLISH', channel, 'explicit') == 1
            for channel, message in ((space, b'set'), (event, key), (space, b'explicit'), (event, b'explicit')):
                assert sub.read() == [b'message', channel, message]
            sub.send('UNSUBSCRIBE', space, event)
            assert sub.read() == [b'unsubscribe', space, 1]
            assert sub.read() == [b'unsubscribe', event, 0]
            assert call(writer, 'PUBSUB', 'NUMSUB', space, event) == [space, 0, event, 0]
    finally:
        sub.close()
        writer.close()
    return []


# ---- a total order that the replies show -----------------------------------------------------------------
def counters(host, port, rounds, strict, seed, depth=8):
    """Every change adds 1, so its reply says which change of its key it was. INCRBY and INCRBYFLOAT have events of
    their own. The events of a key must come in exactly this order on both channels, and in strict order those of a
    connection in the order of its commands. (Without it: `alone` and `passed`.)"""
    rng = random.Random(seed)
    keys = [f'count:{seed}:{i}' for i in range(6)]
    conns = [Conn(host, port) for _ in range(8)]
    # Independent consumers on the two routes, plus one listener that checks their interleaving.
    space = Listener(host, port, '__keyspace@0__:*')
    events = Listener(host, port, '__keyevent@0__:incrby', '__keyevent@0__:incrbyfloat')
    ears = Listener(host, port, BOTH)
    truth, mine, total = {k: {} for k in keys}, [[] for _ in conns], 0
    for _ in range(rounds):
        sent = []
        for c in conns:
            batch = []
            for _ in range(depth):
                a, b = rng.sample(keys, 2)
                batch.append((rng.choice(('one', 'one', 'float', 'exec', 'eval')), a, b))
            sent.append(batch)
            c.raw(b''.join(encode('INCRBY', a, 1) if what == 'one' else encode('INCRBYFLOAT', a, 1) if what == 'float'
                           else encode('EVAL', COUNT_TWO, 2, a, b) if what == 'eval' else
                           encode('MULTI') + encode('INCRBY', a, 1) + encode('INCRBYFLOAT', b, 1) + encode('EXEC')
                           for what, a, b in batch))
        for c, batch, log in zip(conns, sent, mine):
            done = []
            for what, a, b in batch:
                for _ in range(3 if what == 'exec' else 0):
                    c.read()
                reply = c.read()
                assert not isinstance(reply, RespError), reply
                if what in ('one', 'float'):
                    done.append((a, int(float(reply)), b'incrby' if what == 'one' else b'incrbyfloat'))
                else:
                    first, second = (b'incrby', b'incrbyfloat') if what == 'exec' else (b'incrbyfloat', b'incrby')
                    done += [(a, int(float(reply[0])), first), (b, int(float(reply[1])), second)]
            log.append(done)
            for key, value, event in done:
                truth[key][value] = event
            total += len(done)
    faults, names = [], {k.encode() for k in keys}
    if not ears.wait(lambda got: len(got) >= 2 * total):
        faults.append(f'{len(ears.got)} of {2 * total} events came')
    for route, listener in enumerate((space, events)):
        listener.wait(lambda got: len(got) >= total)
        for key in keys:
            expected = [(route, truth[key][n]) for n in sorted(truth[key])]
            if listener.of(key) != expected:
                faults.append(f'independent subscriber {route} disagrees with the replies for {key}')
        listener.close()
    time.sleep(.05)
    got = [x for x in ears.got if x[1] in names]
    if len(got) > 2 * total:
        faults.append(f'{len(got)} events for {total} changes')
    at, seen = {}, {k: [0, 0] for k in names}
    for i, (route, key, event) in enumerate(got):
        n = seen[key]
        n[route] += 1
        at[key.decode(), n[route], route] = i
        if truth[key.decode()].get(n[route]) != event:
            faults.append(f'event {n[route]} of {key.decode()} on channel {route} is {event}, the change was '
                          f'{truth[key.decode()].get(n[route])}')
        if n[1] > n[0] or n[0] > n[1] + 1:
            faults.append(f'the two channels of {key.decode()} are not in step at event {n}')
        if len(faults) > 5:
            break
    turned = 0
    for log in mine if not faults else ():
        last = -1
        for done in log:
            here = [at[key, value, 1] for key, value, _ in done]
            turned += sum(x > y for x, y in zip(here, here[1:]))
            if strict and min(here) < last:          # else the earlier one waited for another connection (see `passed`)
                faults.append('an event of a connection comes before one of an earlier pipeline')
            last = max(here)
    if strict and turned:
        faults.append(f'{turned} events of a connection are not in the order of its commands')
    print(f"{'FAIL' if faults else 'ok  '} counters: {total} changes of {len(keys)} keys by {len(conns)} connections, "
          f"{turned} commands of a pipeline turned", *faults[:6], sep='\n     ' if faults else '', flush=True)
    for c in conns:
        c.close()
    ears.close()
    return faults


# ---- a mirror -------------------------------------------------------------------------------------------
def replay(ears, label, exists):
    """Every event has to fit what the events before it say, and in the end the mirror has to be right."""
    faults, alive = [], ({}, {})
    for i, (route, key, event) in enumerate(ears.got):
        if event in GONE:
            if not alive[route].get(key):
                faults.append(f'channel {route}: {event.decode()} of {key.decode()}, which is not there (event {i})')
            alive[route][key] = False
        elif event not in STAYS:
            alive[route][key] = True
    for route in (0, 1):
        for key, there in exists.items():
            if bool(alive[route].get(key.encode())) != bool(there):
                faults.append(f'channel {route}: {key} is {"" if there else "not "}there, the events say the opposite')
    count = {}
    for route, _, event in ears.got:
        count[event] = count.get(event, 0) + route
    print(f"{'FAIL' if faults else 'ok  '} {label}: {len(ears.got) // 2} events: "
          + ', '.join(f'{n} {e.decode()}' for e, n in sorted(count.items(), key=lambda x: -x[1])),
          *faults[:8], sep='\n     ' if faults else '', flush=True)
    return faults


def mirror(host, port, rounds, seed, depth=4, kind=''):
    rng = random.Random(seed)
    keys = [f'mirror:{seed}:{i}' for i in range(8)]
    conns = [Conn(host, port) for _ in range(8)]
    ears = Listener(host, port, BOTH)

    def command():
        a, b, c = rng.sample(keys[:4] if kind else keys, 3)
        if kind == ' on few keys':  # MSETs that are refused and tried again, over values that have lapsed
            return rng.choice(([('MSET', a, 1, b, 2, c, 3)], [('MSET', a, 1, b, 2)], [('MSET', b, 1, c, 2)], [('DEL', a, b)],
                               [('SET', a, 1, 'PX', 1)], [('SET', b, 1, 'PX', 1)], [('SET', c, 1, 'PX', 1)], [('DEL', b, c)],
                               [('MSETNX', a, 1, b, 1)], [('GETDEL', a)], [('PEXPIRE', b, 1)]))
        if kind == ' that move values as they lapse':  # units that are refused for it, and writes over what they leave
            return rng.choice(([('SET', a, 1, 'PX', 1)], [('SET', b, 1, 'PX', 1)], [('RENAME', a, b)], [('COPY', a, b, 'REPLACE')],
                               [('MSET', a, 1, b, 2, c, 3)], [('DEL', a, b)], [('DEL', b)], [('SET', b, 1)], [('INCR', b)],
                               [('BITOP', 'AND', a, b)], [('MULTI',), ('SET', a, 1), ('DEL', b), ('EXEC',)]))
        return rng.choice((
            [('SET', a, 1)], [('SET', a, 1, 'PX', rng.randrange(1, 5))], [('SET', a, 1, 'PX', 1)], [('DEL', a)], [('DEL', a, b)],
            [('MSET', a, 1, b, 2, c, 3)], [('MULTI',), ('SET', a, 1), ('DEL', b), ('EXEC',)], [('EVAL', SET_DEL, 2, a, b)],
            [('RENAME', a, b)], [('COPY', a, b, 'REPLACE')], [('GET', a)], [('MGET', *keys)], [('GETDEL', a)],
            [('PEXPIRE', a, rng.randrange(1, 4))], [('PERSIST', a)], [('MSETNX', a, 1, b, 1)], [('INCR', a)]))
    for _ in range(rounds):
        counts = []
        for c in conns:
            batch = [x for _ in range(depth) for x in command()]
            c.raw(b''.join(encode(*x) for x in batch))
            counts.append(len(batch))
        for c, n in zip(conns, counts):
            for _ in range(n):
                c.read()
    end = time.monotonic() + 10
    while any(call(conns[0], 'PTTL', k) >= 0 for k in keys) and time.monotonic() < end:
        time.sleep(.005)
    exists = {k: call(conns[0], 'EXISTS', k) for k in keys}
    faults = [] if settled(conns, ears) else ['the last events do not come']
    faults += replay(ears, f'mirror, {len(conns)} connections{kind}', exists)
    for c in conns:
        c.close()
    ears.close()
    return faults


def alone(host, port, rounds, seed):
    """Connections that share no key. In relaxed order a later command can take effect before an earlier one on another
    key, but nobody else changes these keys, so the events come in the order of the commands. They have to be those of
    the same commands sent one by one."""
    rng, conns, faults = random.Random(seed), [Conn(host, port) for _ in range(4)], []

    def commands(c):
        keys = [f'{{who}}:{seed}:{c}:{i}' for i in range(10)]
        for _ in range(rounds):
            a, b, d = rng.sample(keys, 3)
            yield from rng.choice((
                [('SET', a, 1), ('DEL', a)], [('INCR', a)], [('INCR', a), ('INCR', b)], [('MSET', a, 1, b, 2, d, 3)], [('DEL', a, b)],
                [('RENAME', a, b)], [('COPY', a, b, 'REPLACE')], [('GETDEL', a)], [('SETEX', a, 100, 1)], [('PERSIST', a)],
                [('MULTI',), ('SET', a, 1), ('DEL', b), ('EXEC',)], [('EVAL', SET_DEL, 2, a, b)], [('MSETNX', a, 1, b, 1)], [('GET', a)]))
    work = [list(commands(c)) for c in range(len(conns))]
    events = {}
    for who in ('one', 'all'):
        ears = Listener(host, port, BOTH)
        sent = [[tuple(str(x).replace('{who}', who) for x in command) for command in its] for its in work]
        if who == 'one':
            for c, its in zip(conns, sent):
                for command in its:
                    c.cmd(*command)
        else:
            for c, its in zip(conns, sent):
                c.raw(b''.join(encode(*command) for command in its))
            for c, its in zip(conns, sent):
                for _ in its:
                    c.read()
        if not settled(conns, ears):
            faults.append(f'{who}: the last events do not come')
        for c in range(len(conns)):
            events[who, c] = [(route, key.split(b':', 1)[1], event) for route, key, event in ears.got
                              if key.startswith(f'{who}:{seed}:{c}:'.encode())]
        ears.close()
    for c in range(len(conns)):
        one, everything = events['one', c], events['all', c]
        at = next((i for i, (x, y) in enumerate(zip(one, everything)) if x != y), None)
        if one != everything:
            faults.append(f'connection {c}: {len(everything)} events instead of {len(one)}' if at is None else
                          f'connection {c}, event {at}: {everything[at]} instead of {one[at]}')
    print(f"{'FAIL' if faults else 'ok  '} alone: {len(conns)} connections with keys of their own, {sum(map(len, work))} commands at once, "
          f"{sum(len(events['all', c]) for c in range(len(conns)))} messages in the order of the commands", *faults[:4], flush=True)
    for c in conns:
        c.close()
    return faults


def beside(host, port, rounds, seed):
    """An MSET keeps nobody from its keys. DEBUG holds it before its decision, once between its parts and once between
    its ticket and the moment when others see it, and meanwhile they change its keys. None of these commands reads what
    it writes. So each value has one author, and the last events of its key have to name the same one."""
    rng, faults = random.Random(seed), []
    author = {b'del': None, b'expire': b's', b'set': b'm'}  # SETEX: set and expire
    conns, ears = [Conn(host, port) for _ in range(6)], Listener(host, port, BOTH)
    for hook in ('ATOMIC-FANOUT-DEFER', 'ATOMIC-COMMIT-DELAY'):
        call(conns[0], 'DEBUG', hook, 300)
        keys = [[f'beside:{hook}:{i}:{k}' for k in range(4)] for i in range(rounds)]
        for few in keys:
            mset = encode('MSET', *(x for key in few for x in (key, 'm')))
            for c in conns:
                c.raw(b''.join(rng.choice((mset, encode('DEL', rng.choice(few)), encode('SETEX', rng.choice(few), 100, 's')))
                               for _ in range(8)))
            for c in conns:
                for _ in range(8):
                    c.read()
        call(conns[0], 'DEBUG', hook, 0)
        if not settled(conns, ears):
            faults.append('the last events do not come')
        last = ({}, {})
        for route, key, event in list(ears.got):
            last[route][key.decode()] = event
        values = {key: call(conns[0], 'GET', key) for few in keys for key in few}
        wrong = [(key, value, route, last[route].get(key)) for key, value in values.items() for route in (0, 1)
                 if author[last[route].get(key, b'del')] != value]
        authors = [sum(v == a for v in values.values()) for a in (b'm', b's', None)]
        print(f"{'FAIL' if wrong else 'ok  '} beside an MSET, {hook}: last change of {len(values)} keys by MSET, SETEX, DEL: "
              f"{authors}; the last event names another one: {len(wrong)}", *wrong[:4], flush=True)
        faults += wrong
        ears.got.clear()
    for c in conns:
        c.close()
    ears.close()
    return faults


def covered(host, port, rounds):
    """A value with a short life is written while an MSET of the same key waits for its decision. The MSET comes after it,
    so when it has lapsed nothing ends: the key lives, and nobody may say that it has expired. Readers of several keys,
    which DEBUG holds up as well, keep the old versions until the next write meets them."""
    mset, other, *readers = (Conn(host, port) for _ in range(5))
    ears, faults, tried = Listener(host, port, BOTH), [], 0
    call(other, 'DEBUG', 'ATOMIC-FANOUT-DEFER', 1500)
    for i in range(rounds):
        keys = [f'covered:{i}:{k}' for k in range(4)]
        reads = [encode('MGET', *(key for key in keys))] * 2
        mset.raw(encode('MSET', *(x for key in keys for x in (key, 'm'))))
        readers[0].raw(b''.join(reads))
        for key in keys:
            other.raw(encode('SET', key, 's' * (1 if i % 2 else 9000), 'PX', 1))  # the worker that reads a long value prepares it
        for c in readers[1:]:
            c.raw(b''.join(reads))
        for key in keys:
            other.read()
        mset.read()
        # Each kind of write meets the lapsed value: one key, two keys at once, several shards, EXEC.
        other.raw(encode('APPEND', keys[0], 'a') + encode('MSET', keys[1], 'n', keys[2], 'n') + encode('MULTI') +
                  encode('APPEND', keys[3], 'e') + encode('EXEC'))
        for _ in range(5):
            other.read()
        for c in readers:
            c.read(), c.read()
        for key in keys:
            call(other, 'SETRANGE', key, 0, 'z')
        ears.wait(lambda _: all((1, b'setrange') in ears.of(key) for key in keys), 10)
        for key in keys:
            events = [e.decode() for r, e in ears.of(key) if r]
            if events[:3] == ['set', 'expire', 'set']:   # else the short-lived value came last, and did expire
                tried += 1
                if 'expired' in events:
                    faults.append(f'{key} lives, its events: {events}')
        ears.got.clear()
    call(other, 'DEBUG', 'ATOMIC-FANOUT-DEFER', 0)
    if not tried:
        faults.append('no short-lived value was covered')
    print(f"{'FAIL' if faults else 'ok  '} covered: {tried} of {4 * rounds} short-lived values under an MSET, none reported as "
          f"the end of its key", *faults[:5], sep='\n     ' if faults else '', flush=True)
    for c in (mset, other, *readers):
        c.close()
    ears.close()
    return faults


def served(host, port, rounds, seed):
    """Each push adds one element and may serve a pop that waits for it, inside a command, an EXEC or a script. The pop
    comes after the push. So whoever counts along never has less than nothing, and a list goes with its last element."""
    rng, faults = random.Random(seed), []
    lists = [f'served:{seed}:{i}' for i in range(4)]
    pushers, poppers = [Conn(host, port) for _ in range(4)], [Conn(host, port) for _ in range(8)]
    ears = Listener(host, port, BOTH)
    for i in range(rounds):
        wanted = [rng.choice(lists) for _ in poppers]
        for c, key in zip(poppers, wanted):
            c.send('BLPOP', key, 0)
        if i % 2:
            time.sleep(.001)  # now they wait
        sent = [0] * len(pushers)
        for n, key in enumerate(wanted):
            c, mark = pushers[n % len(pushers)], f'served:mark:{rng.randrange(8)}'
            todo = rng.choice(([('RPUSH', key, 'e')], [('MULTI',), ('LPUSH', key, 'e'), ('SET', mark, 1), ('EXEC',)],
                               [('EVAL', PUSH, 2, key, mark)]))
            c.raw(b''.join(encode(*x) for x in todo))
            sent[n % len(pushers)] += len(todo)
        for c, n in zip(pushers, sent):
            for _ in range(n):
                c.read()
        for c in poppers:
            c.read()
    if not settled(pushers + poppers, ears):
        faults.append('the last events do not come')
    count, pops, names = ({}, {}), 0, {k.encode() for k in lists}
    for i, (route, key, event) in enumerate(ears.got):
        if key not in names:
            continue
        elements, last = count[route].get(key, (0, False))  # last: it has just lost its last element
        if last != (event == b'del') or event == b'lpop' and not elements:
            faults.append(f'channel {route}: {event.decode()} of {key.decode()} with {elements} elements (event {i})')
        elements += (event in (b'lpush', b'rpush')) - (event == b'lpop')
        count[route][key] = elements, event == b'lpop' and not elements
        pops += event == b'lpop'
    faults += [f'{left} elements left in {key}' for side in count for key, (left, _) in side.items() if left]
    if pops != 2 * rounds * len(poppers):
        faults.append(f'{pops} events for {rounds * len(poppers)} pops')
    print(f"{'FAIL' if faults else 'ok  '} served: {rounds * len(poppers)} pops, each behind its push", *faults[:6],
          sep='\n     ' if faults else '', flush=True)
    for c in pushers + poppers:
        c.close()
    ears.close()
    return faults


def settled(conns, ears):
    """The last event of every connection, and then silence: the owners' own events can still be on their way."""
    marks = [f'mark:{id(ears)}:{i}' for i, _ in enumerate(conns)]
    for c, mark in zip(conns, marks):
        call(c, 'SET', mark, 1)
    came = ears.wait(lambda _: all(len(ears.of(mark)) == 2 for mark in marks))
    size = -1
    while size != len(ears.got):
        size = len(ears.got)
        time.sleep(.1)
    for c, mark in zip(conns, marks):
        call(c, 'DEL', mark)
    return came and ears.wait(lambda _: all(len(ears.of(mark)) == 4 for mark in marks))


def eviction(host, port, rounds, seed):
    """More data than maxmemory allows: every key that goes has an event, in its place."""
    rng = random.Random(seed)
    keys = [f'evict:{seed}:{i}' for i in range(4000)]
    conns = [Conn(host, port) for _ in range(6)]
    policy = call(conns[0], 'CONFIG', 'GET', 'maxmemory-policy')[1]
    used = int(call(conns[0], 'INFO', 'memory').split(b'used_memory:')[1].split(b'\r')[0])
    call(conns[0], 'CONFIG', 'SET', 'maxmemory-policy', 'allkeys-random')
    call(conns[0], 'CONFIG', 'SET', 'maxmemory', used + (8 << 20))
    ears = Listener(host, port, BOTH)
    refused = 0
    for _ in range(rounds):
        for c in conns:
            c.raw(b''.join(encode('SET', rng.choice(keys), 'v' * 8000) if rng.random() < .8 else
                           encode('MSET', rng.choice(keys), 'v' * 4000, rng.choice(keys), 'w' * 4000) for _ in range(8)))
        for c in conns:
            refused += sum(isinstance(c.read(), RespError) for _ in range(8))
    call(conns[0], 'CONFIG', 'SET', 'maxmemory', 0)
    call(conns[0], 'CONFIG', 'SET', 'maxmemory-policy', policy)
    faults = [] if settled(conns, ears) else ['the last events do not come']
    exists = {k: call(conns[0], 'EXISTS', k) for k in keys}
    if not any(e == b'evicted' for _, _, e in ears.got):
        faults.append('nothing was evicted')
    faults += replay(ears, f'eviction, {refused} writes refused', exists)
    for i in range(0, len(keys), 100):
        call(conns[0], 'DEL', *keys[i:i + 100])
    for c in conns:
        c.close()
    ears.close()
    return faults


# ---- who may wait for whom ------------------------------------------------------------------------------
def crossed(host, port, rounds):
    """Each second command can take effect before the first. Then every event waits for another one if a connection's
    later events always wait with its earlier ones, and none comes any more."""
    a, b, ears = Conn(host, port), Conn(host, port), Listener(host, port, BOTH)
    keys = [f'cross:{i}' for i in range(12)]
    rng = random.Random(1)
    for _ in range(rounds):
        k, o = rng.sample(keys, 2)
        a.raw(encode('SET', k, 1) + encode('SET', o, 1))
        b.raw(encode('SETRANGE', o, 0, 'b') + encode('SETRANGE', k, 0, 'b'))
        for c in (a, b):
            c.read(), c.read()
    came = ears.wait(lambda got: len(got) >= 8 * rounds, 20)
    line = f'crossed pipelines: {len(ears.got)} of {8 * rounds} events'
    print(f"{'ok  ' if came else 'FAIL'} {line}", flush=True)
    for c in (a, b):
        c.close()
    ears.close()
    return [] if came else [line]


def seen(conn, key, seconds):
    """When the key was there, or None if it was not in time."""
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if call(conn, 'EXISTS', key):
            return time.monotonic()
        time.sleep(.0005)


def held(host, port, strict):
    """A connection that never reads its replies does not hold up the events of others. A change that took effect behind
    a slow command of its connection has its event late, but keeps its place."""
    faults, early = [], 0
    ears, stuck, other, busy = Listener(host, port, BOTH), *(Conn(host, port) for _ in range(3))
    keys = [f'held:{i}' for i in range(200)]
    stuck.raw(b''.join(encode('SET', k, 'x' * 1000) + encode('GET', k) for k in keys for _ in range(5)))
    if not ears.wait(lambda got: len(got) >= 2000, 10):
        faults.append(f'only {len(ears.got)} of 2000 events of a client that does not read')
    for k in keys:
        call(other, 'DEL', k)
    if not ears.wait(lambda got: len(got) >= 2400, 10):
        faults.append(f'only {len(ears.got)} of 2400 events after its keys were deleted')
    for i in range(20):
        ears.got.clear()
        key, far, free = f'held:key:{i}', f'held:slow:{i}', f'held:free:{i}'
        busy.raw(slow(far, 48) + encode('SETRANGE', key, 0, 'x'))
        there = seen(other, key, 1)
        call(other, 'DEL', key)
        call(other, 'SET', free, 1)
        busy.read(), busy.read()
        early += there is not None and time.monotonic() - there > .005
        if not ears.wait(lambda _: len(ears.of(key)) == 4 and ears.of(free) and ears.of(far), 10):
            faults.append(f'events missing beside a slow command: {ears.got}')
            break
        events = [e for r, e in ears.of(key) if r]
        if events != [b'setrange', b'del']:
            faults.append(f'behind a slow command: {events}')
        call(other, 'DEL', far, free)
        ears.wait(lambda _: len(ears.of(far)) == 4, 5)
    if not early and not strict:
        faults.append('no change took effect before the slow command ahead of it had ended')
    print(f"{'FAIL' if faults else 'ok  '} held up: a client that does not read; {early} of 20 changes took effect before "
          f"the slow command ahead of them", *faults[:5], sep='\n     ' if faults else '', flush=True)
    for c in (stuck, other, busy):
        c.close()
    ears.close()
    return faults


def passed(host, port, strict):
    """An event that has to wait for somebody's slow command does not hold up the later ones of its connection on other
    keys, in relaxed order. In strict order it does, and a message of the connection comes behind both."""
    a, b, other = (Conn(host, port) for _ in range(3))
    ears, faults, went = Listener(host, port, BOTH, 'passed:*'), [], 0
    for i in range(25):
        far, waits, free = (f'passed:{x}:{i}' for x in ('far', 'waits', 'free'))
        b.raw(slow(far, 48) + encode('SETRANGE', waits, 0, 'b'))
        seen(other, waits, 1)
        call(a, 'APPEND', waits, 'a')                # b has not got to its own event yet, so this one waits
        a.raw(encode('SETRANGE', free, 0, 'a') + encode('PUBLISH', 'passed:message', i))
        for c in (a, a, b, b):
            c.read()
        if not ears.wait(lambda _: len(ears.of(free)) == 2 and len(ears.of(waits)) == 4 and ears.of(str(i)), 10):
            faults.append(f'round {i}: events missing')
            break
        at = {(key, event): n for n, (_, key, event) in reversed(list(enumerate(ears.got)))}
        first, then, last = at[waits.encode(), b'append'], at[free.encode(), b'setrange'], at[str(i).encode(), b'message']
        went += then < first
        if strict and (last < first or last < then):
            faults.append(f'round {i}: the message is number {last}, the events before it {first} and {then}')
    if strict and went:
        faults.append(f'in {went} rounds the event of a later command came first')
    if not strict and not went:
        faults.append('no event went past one that waited for somebody else')
    print(f"{'FAIL' if faults else 'ok  '} passed: {went} of 25 times the next event did not wait with one that waits for somebody "
          f"else{'; the message came last' if strict else ''}", *faults[:4], sep='\n     ' if faults else '', flush=True)
    for c in (a, b, other):
        c.close()
    ears.close()
    return faults


def late(host, port):
    """A slow command holds up the events of its connection, and those of others behind them. What gathers is bounded, for
    the writers wait, and then all goes on. And a command may not hold others up for longer than
    a script may: with a busy-reply-threshold of 5 ms the event of the slow connection is given up. It comes later."""
    a, b, other = (Conn(host, port) for _ in range(3))
    ears, faults = Listener(host, port, BOTH), []
    limits = call(other, 'CONFIG', 'GET', 'client-output-buffer-limit')[1]
    call(other, 'CONFIG', 'SET', 'client-output-buffer-limit', 'pubsub 1mb 0 0')
    b.raw(slow('late:far', 256) + encode('SETRANGE', 'late:key', 0, 'b'))
    seen(other, 'late:key', 5)
    n, most = 4000, 0
    writers = [Conn(host, port) for _ in range(8)]
    for i, c in enumerate(writers):
        c.raw(b''.join(encode('APPEND', 'late:key', 'x') for _ in range(n)))
    end = time.monotonic() + 30
    while not ears.of('late:far') and time.monotonic() < end:
        most = max(most, int(re.search(rb'pubsub_inflight:(\d+)', call(other, 'INFO', 'stats'))[1]))
    for c in writers:
        for _ in range(n):
            c.read()
    b.read(), b.read()
    # 1 MB for each worker, and an event takes more than 500 bytes. pubsub_inflight counts it twice, and what a pass brings on top.
    bound = 2 * len(topology(other).roles) * (1 << 20) // 500 + 2 * 8 * 64
    if not ears.wait(lambda _: len(ears.of('late:key')) == 2 * (8 * n + 1), 30):
        faults.append(f'{len(ears.of("late:key"))} messages of {2 * (8 * n + 1)}')
    events = [e for r, e in ears.of('late:key') if r]
    if events[:1] != [b'setrange'] or most > bound:
        faults.append(f'first event {events[:1]}, {most} under way at most (bound {bound})')
    call(other, 'CONFIG', 'SET', 'client-output-buffer-limit', limits)
    call(other, 'CONFIG', 'SET', 'busy-reply-threshold', 5)
    went = long = 0
    for i in range(10):
        key = f'late:given:{i}'
        b.raw(slow(f'late:far:{i}', 256) + encode('SETRANGE', key, 0, 'b'))
        seen(other, key, 5)
        call(a, 'APPEND', key, 'a')
        start = time.monotonic()
        b.read(), b.read()
        long += time.monotonic() - start > .03  # six times the threshold; one look at it may just have missed
        if not ears.wait(lambda _: len(ears.of(key)) == 4, 10):
            faults.append(f'round {i}: events {ears.of(key)}')
        went += [e for r, e in ears.of(key) if r] == [b'append', b'setrange']
        call(other, 'DEL', f'late:far:{i}')
    call(other, 'CONFIG', 'SET', 'busy-reply-threshold', 5000)
    if not long or 2 * went < long:
        faults.append(f'only {went} of {long} events were given up')
    print(f"{'FAIL' if faults else 'ok  '} late: {8 * n} events behind a slow command, at most {most} under way (bound {bound}), all in order; "
          f"with a threshold of 5 ms {went} of 10 went without the late one, which took longer {long} times", *faults[:4], flush=True)
    call(other, 'DEL', 'late:far', 'late:key')
    for c in (a, b, other, *writers):
        c.close()
    ears.close()
    return faults


def writers(host, port):
    """A full window of publications stops the next write. The serverless window test forces
    this with no other writers. Here many writers share one key and a subscriber hears both routes."""
    other, ears, n, most, faults = Conn(host, port), Listener(host, port, BOTH), 2000, 0, []
    conns = [Conn(host, port) for _ in range(16)]
    for c in conns:
        c.raw(b''.join(encode('APPEND', 'line:key', 'x') for _ in range(n)))
    end = time.monotonic() + 60
    while len(ears.of('line:key')) < 2 * n * len(conns) and time.monotonic() < end:
        most = max(most, int(re.search(rb'pubsub_inflight:(\d+)', call(other, 'INFO', 'stats'))[1]))
    # At most one window of retired commands plus the writes already admitted. Each has two routes.
    # pubsub_inflight counts a publication and its request until the coordinator gets the answer.
    bound = len(conns) * 2 * 64 * 2 * 2
    if len(ears.of('line:key')) != 2 * n * len(conns) or most > bound:
        faults.append(f'{len(ears.of("line:key"))} events of {2 * n * len(conns)}, {most} under way at most')
    print(f"{'FAIL' if faults else 'ok  '} writers: {n * len(conns)} changes of one key by {len(conns)} connections, at most {most} "
          f"events under way (bound {bound})", *faults, flush=True)
    for c in (other, *conns):
        c.close()
    ears.close()
    return faults


def moving(host, port, workers, shards, during):
    """The shards change their owners all the time meanwhile."""
    stop, moves = threading.Event(), [0]

    def move():
        c, rng = Conn(host, port), random.Random(5)
        while not stop.is_set():
            moves[0] += c.cmd('DEBUG', 'HANDOFF', rng.randrange(shards), rng.randrange(workers)) == b'OK'
            time.sleep(.001)
        c.close()
    mover = threading.Thread(target=move)
    mover.start()
    try:
        faults = during()
    finally:
        stop.set()
        mover.join()
    print(f"{'ok  ' if moves[0] > 20 else 'FAIL'} meanwhile {moves[0]} shards changed their owner", flush=True)
    return faults + ([] if moves[0] > 20 else ['too few moves'])


def main():
    if '--binary' not in sys.argv:
        exact = '--exact' in sys.argv
        host, port, *rest = [a for a in sys.argv[1:] if a != '--exact']
        return bool(pairs(host, int(port), int(rest[0]) if rest else 300, exact))
    from authfix import Run, Server
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default='default,epoll,strict,db1,readlocal')
    p.add_argument('--only', default='')
    p.add_argument('--times', type=int, default=1, help='repeat with other random numbers')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    legs = {'default': [], 'strict': ['--strict-order', '1'], 'epoll': ['--net-io', 'epoll'], 'db1': [],
            'readlocal': ['--read-local', '1'], 'reorder': ['--reorder', '1'], 'atomic0': ['--atomic', '0']}
    run = Run(args, args.binary)
    for leg in args.legs.split(','):
        args.databases = 1 if leg == 'db1' else 16
        try:
            with Server(run, leg, '1s', extra=[*legs[leg], '--enable-debug-command', 'yes']) as server:
                at, strict = ('127.0.0.1', server.port), leg == 'strict'
                c = Conn(*at)
                call(c, 'CONFIG', 'SET', 'notify-keyspace-events', 'KEA')
                workers = len(topology(c).roles)
                c.close()
                for turn in range(args.times):
                    sections = {
                        'paired': lambda: paired(*at, args.databases),
                        'pattern': lambda: pairs(*at, 60, True),
                        'keyspace': lambda: pairs(*at, 60, True, ('__keyspace@0__:*',), (0,)),
                        'keyevent': lambda: pairs(*at, 60, True, ('__keyevent@0__:set', '__keyevent@0__:del',
                                                                 '__keyevent@0__:setrange'), (1,)),
                        'counters': lambda: counters(*at, 60, strict, turn),
                        'mirror': lambda: mirror(*at, 250, turn) + mirror(*at, 250, 2000 + turn, kind=' on few keys')
                        + mirror(*at, 250, 4000 + turn, kind=' that move values as they lapse'),
                        'alone': lambda: alone(*at, 400, turn),
                        'eviction': lambda: eviction(*at, 60, turn),
                        'beside': lambda: beside(*at, 250, turn),
                        'covered': lambda: covered(*at, 150),
                        'served': lambda: served(*at, 150, turn),
                        'moving': lambda: moving(*at, workers, 16, lambda: counters(*at, 60, strict, 1000 + turn) +
                                                 mirror(*at, 150, 1000 + turn) + alone(*at, 400, 1000 + turn)),
                        'crossed': lambda: crossed(*at, 1500),
                        'held': lambda: held(*at, strict),
                        'passed': lambda: passed(*at, strict),
                        'late': lambda: [] if strict else late(*at),
                        'writers': lambda: writers(*at),
                    }
                    for name, section in sections.items():
                        if not args.only or name in args.only.split(','):
                            c = Conn(*at)
                            call(c, 'FLUSHALL')
                            c.close()
                            run.check(f'{leg}: {name}', section()[:3], [])
        except Exception:
            traceback.print_exc()
            run.check(leg + ': completed', False, True)
    failures = run.finish()
    print(f'keyspace_event_order: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
