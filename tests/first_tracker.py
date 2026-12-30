#!/usr/bin/env python3
"""The first client that switches CLIENT TRACKING on keeps no value that a write under way replaces.

  first_tracker.py HOST PORT [SECONDS]        (a server with --save '' and no keyspace events)

Until then no owner reports what it changes. Slow scripts keep the owners busy, so writes over two keys lie half
done in their queues when the client comes. It gets its OK, reads the first key of every pair and keeps the
value. If the value is replaced now, the client has to be told.

He waits for the writes that are under way, and not longer: not until the next beat of a worker that sleeps, when the last of
them turns out to be a BLPOP that goes to wait.

At the end no client is counted any more, also when it was cut off while a read of it was still waiting for its turn, when it
switches tracking off after an XREAD BLOCK that looked in vain again and again, or when a script made its worker answer BUSY to
a read that had been waiting for its turn. The claim of such a read on its key must not outlive the client (the sanitizer sees that).
"""
import random
import sys
import threading
import time

from _lib import Conn, encode, info

HOST, PORT = sys.argv[1], int(sys.argv[2])
SECONDS = float(sys.argv[3]) if len(sys.argv) > 3 else 6
PAIRS, WRITERS = 60, 6
SCRIPT = "redis.call('SET', KEYS[1], 'new'); return redis.call('SET', KEYS[2], 'new')"
SLOW = 'local x = 0; for i = 1, 100000 do x = x + i end; return x'
KINDS = {
    'MSET': lambda k, j: [('MSET', k, 'new', j, 'new')],
    'DEL': lambda k, j: [('DEL', k, j)],
    'EXEC': lambda k, j: [('MULTI',), ('SET', k, 'new'), ('SET', j, 'new'), ('EXEC',)],
    'EVAL': lambda k, j: [('EVAL', SCRIPT, '2', k, j)],
}


def pushed_keys(reply, told, everything):
    told.update(everything if reply[1] is None else [k if isinstance(k, str) else k.decode() for k in reply[1]])


def busy(stop):
    c = Conn(HOST, PORT, timeout=60)
    while not stop.is_set():
        c.raw(encode('EVAL', SLOW, '1', 'busy') * 8)
        for _ in range(8):
            c.read()


def round_of(kind, number, rng, setup, writers):
    keys = [(f'k{kind}{number}.{i}', f'j{kind}{number}.{i}') for i in range(PAIRS)]
    setup.raw(b''.join(encode('MSET', k, 'old', j, 'old') for k, j in keys))
    for _ in keys:
        setup.read()
    work = [[] for _ in writers]
    for i, pair in enumerate(keys):
        work[i % len(writers)] += KINDS[kind](*pair)
    cache = Conn(HOST, PORT, timeout=60)
    cache.must('HELLO', '3')
    told, everything = set(), [k for k, _ in keys]

    def take():
        while True:
            reply = cache.read()
            if not (isinstance(reply, list) and reply and reply[0] in ('invalidate', b'invalidate')):
                return reply
            pushed_keys(reply, told, everything)

    wait = rng.random() * .0015
    for w, commands in zip(writers, work):
        w.raw(b''.join(encode(*c) for c in commands))
    until = time.perf_counter() + wait
    while time.perf_counter() < until:
        pass
    cache.raw(encode('CLIENT', 'TRACKING', 'ON'))
    assert take() in ('OK', b'OK')
    cache.raw(b''.join(encode('GET', k) for k in everything))
    kept = [take() for _ in everything]
    for w, commands in zip(writers, work):
        for _ in commands:
            w.read()
    for _ in range(3):  # the messages come on their own
        time.sleep(.005)
        cache.raw(encode('PING'))
        take()
    now = setup.must('MGET', *everything)
    cache.close()
    setup.must('DEL', *[k for pair in keys for k in pair])
    return [k for k, had, has in zip(everything, kept, now) if had != has and k not in told], sum(
        had != has for had, has in zip(kept, now))


def cut_off(admin, number):
    """Clients that track keys leave in the middle of their commands. How many does INFO still count?"""
    keys = [f'cut{i}' for i in range(12)]
    commands = [('MGET', *keys)] * 4, [('GET', k) for k in keys], [('MULTI',), ('MGET', *keys), ('EXEC',)] * 3
    for i in range(number):
        c = Conn(HOST, PORT)
        c.raw(encode('HELLO', 3) + encode('CLIENT', 'TRACKING', 'ON') + b''.join(encode(*x) for x in commands[i % 3]))
        time.sleep(.0004 * (i % 4))
        c.close(reset=i % 2 == 0)
    end = time.monotonic() + 10
    while left := int(info(admin, 'clients')['tracking_clients']):
        if time.monotonic() > end: break
        time.sleep(.02)
    return left


def on(worker):
    """A connection of this worker."""
    others = []
    while True:
        c = Conn(HOST, PORT, timeout=60)
        if c.must('DEBUG', 'IO-THREAD') == worker:
            for other in others: other.close()
            return c
        others.append(c)


def refused(admin, tries):
    """An XREAD BLOCK has to wait for a command of another worker, which is away in a script. Then a script takes its own worker as well,
    so it is answered BUSY. Half of the clients go on reading and leave, and their key is written. How many of the others still count?"""
    names = [f'refused{i}' for i in range(64)]
    owner = {n: p[1] for n, p in zip(names, admin.must('DEBUG', 'SHARDS', *names))}
    if len(workers := sorted(set(owner.values()))) < 2: return 0, 0
    here, there = (next(n for n in names if owner[n] == w) for w in workers[:2])
    spin, usual = 'local x = 0; for i = 1, tonumber(ARGV[1]) do x = x + i end; return x', admin.must('CONFIG', 'GET', 'busy-reply-threshold')[1]
    admin.must('CONFIG', 'SET', 'busy-reply-threshold', 10)
    start = time.perf_counter()
    admin.must('EVAL', spin, 1, here, 1000000)
    a_ms = int(1000 / (time.perf_counter() - start))
    first, second, stays = (on(workers[0]) for _ in range(3))
    stays.must('HELLO', 3)
    stays.must('CLIENT', 'TRACKING', 'ON')
    busy = left = 0
    for i in range(tries):
        c, key = on(workers[0]), f'claimed{i}'
        c.must('HELLO', 3)
        c.must('CLIENT', 'TRACKING', 'ON')
        first.send('EVAL', spin, 1, there, a_ms * 25)
        time.sleep(.001)
        c.raw(encode('PERSIST', there) + encode('XREAD', 'BLOCK', 60, 'STREAMS', key, '$'))
        time.sleep(.002)
        second.send('EVAL', spin, 1, here, a_ms * 50)
        busy += 'BUSY' in str([c.read(), c.read()][1])
        first.read()
        second.read()
        if i % 2:
            c.raw(encode('GET', 'other') * 64)
            for _ in range(64): c.read()
        else:
            c.must('CLIENT', 'TRACKING', 'OFF')
            left += int(info(admin, 'clients')['tracking_clients']) - 1
        c.close()
        time.sleep(.002)
        for _ in range(3): admin.must('XADD', key, '*', 'f', 'v')
    for c in (first, second, stays): c.close()
    admin.must('CONFIG', 'SET', 'busy-reply-threshold', usual)
    return busy, left


def late(admin, tries):
    """ms from the end of all scripts to the OK. The worker of a BLPOP sleeps. Its owner has two slow scripts in line before it. Between
    the two it hears of the tracking client, so the BLPOP is under way when everybody notes what is."""
    names = [f'late{i}' for i in range(64)]
    owner = {n: p[1] for n, p in zip(names, admin.must('DEBUG', 'SHARDS', *names))}
    workers = sorted(set(owner.values()))
    if len(workers) < 3: return []
    times, script = [], 'local x = 0; for i = 1, 1500000 do x = x + i end; return x'
    for name in names[:tries]:
        waits, comes = [w for w in workers if w != owner[name]][:2]
        first, second, pop, cache = on(owner[name]), on(owner[name]), on(waits), on(comes)
        time.sleep(.15)  # they sleep
        for c, *command in ((first, 'EVAL', script, 1, name), (second, 'EVAL', script, 1, name), (pop, 'BLPOP', name, 0), (cache, 'CLIENT', 'TRACKING', 'ON')):
            c.send(*command)
            time.sleep(.001)
        first.read()
        second.read()
        start = time.perf_counter()
        cache.read()
        times.append((time.perf_counter() - start) * 1000)
        for c in (first, second, pop, cache): c.close()
        while int(info(admin, 'clients')['tracking_clients']): time.sleep(.002)
    return sorted(times)


def in_vain(admin, seconds):
    """A tracking client waits at two streams that are gone again when it looks. Is it counted after CLIENT TRACKING OFF?"""
    reader, stop = Conn(HOST, PORT, timeout=60), threading.Event()

    def come_and_go(i):
        c = Conn(HOST, PORT, timeout=60)
        while not stop.is_set():
            c.raw((encode('XADD', f'vain{i}', '*', 'f', 'v') + encode('DEL', f'vain{i}')) * 20)
            for _ in range(40): c.read()
        c.close()
    writers = [threading.Thread(target=come_and_go, args=(i % 2,)) for i in range(4)]
    reader.must('HELLO', 3)
    reader.must('CLIENT', 'TRACKING', 'ON')
    for t in writers: t.start()
    looks, end = 0, time.monotonic() + seconds
    while time.monotonic() < end:
        reader.raw(encode('XREAD', 'BLOCK', 5, 'STREAMS', 'vain0', 'vain1', '$', '$') * 20)
        for _ in range(20):
            while isinstance(reply := reader.read(), list) and reply and reply[0] == b'invalidate': pass
            looks += 1
    stop.set()
    for t in writers: t.join()
    reader.raw(encode('CLIENT', 'TRACKING', 'OFF') + encode('ECHO', 'end'))
    while reader.read() != b'end': pass
    left = int(info(admin, 'clients')['tracking_clients'])
    reader.close()
    return looks, left


def main():
    rng, stop, stale = random.Random(1), threading.Event(), []
    setup, writers = Conn(HOST, PORT, timeout=60), [Conn(HOST, PORT, timeout=60) for _ in range(WRITERS)]
    loads = [threading.Thread(target=busy, args=(stop,)) for _ in range(4)]
    for t in loads:
        t.start()
    try:
        for kind in KINDS:
            end, rounds, old, lost = time.monotonic() + SECONDS, 0, 0, 0
            while time.monotonic() < end:
                missing, replaced = round_of(kind, rounds, rng, setup, writers)
                rounds, old, lost = rounds + 1, old + replaced, lost + len(missing)
            print(f'{kind}: {rounds} first clients kept {rounds * PAIRS} values, {old} of them were replaced, {lost} without a message')
            stale += [kind] * bool(lost)
    finally:
        stop.set()
        for t in loads:
            t.join()
    if stale:
        print('FAIL: old values for good after', ', '.join(stale))
    left = cut_off(setup, 400)
    print(f"{'FAIL: ' if left else ''}400 clients were cut off, {left} of them still count as tracking")
    looks, off = in_vain(setup, SECONDS)
    print(f"{'FAIL: ' if off else ''}{looks} looks at streams that come and go, then CLIENT TRACKING OFF: {off} still count as tracking")
    answered, counted = refused(setup, 12)
    print(f"{'FAIL: ' if counted else ''}{answered} of 12 reads that waited for their turn were answered BUSY, {counted} still count as tracking")
    times = late(setup, 12)
    slow = bool(times) and times[len(times) // 2] > 5
    print(f"{'FAIL: ' if slow else ''}OK after the last write, ms: {' '.join(f'{t:.1f}' for t in times)}")
    return bool(stale or left or off or counted or slow)


if __name__ == '__main__':
    sys.exit(main())
