#!/usr/bin/env python3
"""Switching notify-keyspace-events while transactions and scripts run costs nobody a reply.

  switch_events.py HOST PORT [SECONDS]

The commands of a transaction are read long before EXEC, and a script calls commands that were never read. If
one of them reports and the command that is answered does not, its events have nobody who sends them, and all
replies behind it wait for busy-reply-threshold (5 s). Every kind of unit runs beside a connection that switches
the events on and off and one that listens to them.
"""
import random
import sys
import threading
import time

from _lib import Conn, encode

HOST, PORT = sys.argv[1], int(sys.argv[2])
SECONDS = float(sys.argv[3]) if len(sys.argv) > 3 else 2
LIMIT = 3  # seconds for one reply; the fault makes it five
SCRIPT = "redis.call('SET', KEYS[1], 1); redis.call('DEL', KEYS[2]); return redis.call('INCR', KEYS[3])"


def key(r):
    return f'k{r.randrange(24)}'


KINDS = {
    'SET': lambda r: ('SET', key(r), 'v'), 'MSET': lambda r: ('MSET', key(r), 'v', key(r), 'w'),
    'DEL': lambda r: r.choice([('DEL', key(r), key(r)), ('SET', key(r), 'v')]),
    'EVAL': lambda r: ('EVAL', SCRIPT, '3', key(r), key(r), 'n' + key(r)),
    'LMOVE': lambda r: r.choice([('LPUSH', 'l' + key(r), 'a'), ('LMOVE', 'l' + key(r), 'l' + key(r), 'LEFT', 'RIGHT')]),
    'RENAME': lambda r: r.choice([('SET', key(r), 'v'), ('RENAME', key(r), key(r))]),
    'BLPOP': lambda r: r.choice([('LPUSH', 'l' + key(r), 'a'), ('BLPOP', 'l' + key(r), 'l' + key(r), '0.002')]),
    'expiry': lambda r: r.choice([('SET', key(r), 'v', 'PX', '2'), ('GET', key(r))]),
}


def run(kind, unit):
    stop, replies, longest, switches = threading.Event(), [0], [0.0], 0

    def write(number):
        r, conn = random.Random(number), Conn(HOST, PORT, timeout=60)
        while not stop.is_set():
            batch = []
            while len(batch) < 24:
                one = [KINDS[kind](r) for _ in range(r.randrange(1, 4))]
                batch += [('MULTI',), *one, ('EXEC',)] if unit else one
            conn.raw(b''.join(encode(*c) for c in batch))
            for _ in batch:
                asked = time.monotonic()
                conn.read()
                longest[0] = max(longest[0], time.monotonic() - asked)
            replies[0] += len(batch)

    def listen(conn):
        while conn.read() != [b'message', b'over', kind.encode()]:
            pass

    ear = Conn(HOST, PORT, timeout=60)
    ear.must('SUBSCRIBE', 'over')
    ear.raw(encode('PSUBSCRIBE', '__key*'))
    threads = [threading.Thread(target=write, args=(n,)) for n in range(4)]
    listener = threading.Thread(target=listen, args=(ear,))
    for t in [*threads, listener]:
        t.start()
    control, end = Conn(HOST, PORT, timeout=60), time.monotonic() + SECONDS
    while time.monotonic() < end:
        switches += 1
        control.must('CONFIG', 'SET', 'notify-keyspace-events', 'KEA' if switches % 2 else '')
        time.sleep(random.random() * .001)
    stop.set()
    for t in threads:
        t.join()
    control.must('CONFIG', 'SET', 'notify-keyspace-events', '')
    control.must('PUBLISH', 'over', kind)
    listener.join()
    bad = longest[0] > LIMIT
    print(f'{"FAIL" if bad else "ok"} {kind}{" in transactions" * unit}: {replies[0]:,} replies, {switches} switches, longest wait {longest[0]:.2f} s')
    return bad


if __name__ == '__main__':
    sys.exit(any([run(kind, True) for kind in KINDS] + [run(kind, False) for kind in ('SET', 'EVAL')]))
