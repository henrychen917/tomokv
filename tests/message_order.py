#!/usr/bin/env python3
"""Messages keep their order while other connections are being closed, and while their own client waits.

  message_order.py HOST PORT [SECONDS]        (a server with --save '')

The messages of one connection on one channel arrive in the order in which it has sent them, and so do the keyspace
events of one key. A worker takes its mail in batches. CLIENT KILL and ACL DELUSER close connections in the middle of
one, and closing a subscriber sends more mail. Here publishers with long pipelines go on while others are closed.

A client of RESP3 can wait in BLPOP or WAIT and have subscriptions, or CLIENT TRACKING, on the same connection. It gets
its messages while it waits, all of them and in order. First each command that waits is tried alone, then with short
waits beside the flood.

A message is never a part of a reply. Pipelines with subscriptions, also inside a transaction, get the same replies beside a
flood as in silence. Every message that a PUBLISH has counted for the client arrives, also when it wants no replies, and none
comes behind the confirmation of its UNSUBSCRIBE.

A client with CLIENT TRACKING keeps what an XREAD BLOCK has brought. What changes while it waits is told at once, in front of
the reply. So whatever the result lacks has to be told behind it, and so has the next change of each of the streams.
"""
import collections
import itertools
import multiprocessing
import random
import sys
import threading
import time

from _lib import Conn, encode, info

HOST, PORT = sys.argv[1], int(sys.argv[2])
SECONDS = float(sys.argv[3]) if len(sys.argv) > 3 else 6
CHANNELS, PUBLISHERS, WRITERS, VICTIMS, DEPTH = 8, 3, 2, 48, 32
CYCLE = ['set', 'append', 'incrby', 'del']  # what happens to a key again and again
STEP = {'set': ('SET', '1'), 'append': ('APPEND', '1'), 'incrby': ('INCRBY', '1'), 'del': ('DEL',)}
WAITERS = 2


def waits(name, seconds):
    """Every kind of command in which a client waits, with nothing to wait for."""
    ms = str(int(seconds * 1000))
    return [('BLPOP', f'{name}l', str(seconds)), ('BLMOVE', f'{name}l', f'{name}t', 'LEFT', 'LEFT', str(seconds)),
            ('BZPOPMIN', f'{name}z', str(seconds)), ('XREAD', 'BLOCK', ms, 'STREAMS', f'{name}x', '$'), ('WAIT', '9', ms)]


def text(reply):
    if isinstance(reply, list):
        return [text(x) for x in reply]
    return reply.decode() if isinstance(reply, bytes) else reply


def alone(admin):
    """Two bursts of messages and invalidations reach a client that waits. Returns what is wrong."""
    wrong = []
    for command in waits('alone', 1.0):
        c = Conn(HOST, PORT, timeout=60)
        c.raw(encode('HELLO', 3) + encode('CLIENT', 'TRACKING', 'ON') + encode('SUBSCRIBE', 'alone'))
        c.raw(b''.join(encode('GET', f'alone{i}') for i in range(8)))
        for _ in range(3 + 8):
            c.read()
        # Its last reply is still under way when it begins to wait.
        c.raw(encode('ECHO', 'x' * 20_000) + encode(*command))
        c.read()
        time.sleep(0.05)
        for burst in (range(4), range(4, 8)):
            began = time.time()
            for i in burst:
                admin.raw(encode('PUBLISH', 'alone', i) + encode('SET', f'alone{i}', 'x'))
            got = [text(c.read()) or ['nothing'] for _ in range(2 * len(burst))]
            if [x[2] for x in got if x[0] == 'message'] != [str(i) for i in burst] or \
                    [x[1][0] for x in got if x[0] == 'invalidate'] != [f'alone{i}' for i in burst]:
                wrong.append(f'{command[0]}: {got}')
            if time.time() - began > 0.5:
                wrong.append(f'{command[0]}: its messages came after {time.time() - began:.2f} s, when the wait was over')
            for _ in range(2 * len(burst)):
                admin.read()
        c.read()  # the end of the wait
        c.close()
    return wrong


def beside_replies(seconds):
    """Pipelines of a client with subscriptions, first in silence, then beside two floods. Returns what is wrong."""
    multi = lambda *unit: [('MULTI',), *unit, ('PING',), ('EXEC',)]
    gets, news, cache = [('GET', 'plain')] * 20, ('SUBSCRIBE', 'news'), '__redis__:invalidate'
    cases = {
        'EXEC with PUBSUB': (3, [news, *multi(('PUBSUB', 'NUMSUB', *'abcde')), ('UNSUBSCRIBE', 'news')]),
        'EXEC with SUBSCRIBE': (3, [news, *multi(('SUBSCRIBE', 'side')), ('UNSUBSCRIBE', 'side', 'news')]),
        'EXEC with UNSUBSCRIBE': (3, [('SUBSCRIBE', 'side'), news, *multi(('UNSUBSCRIBE', 'side')), ('UNSUBSCRIBE', 'news')]),
        'EXEC whose reply nobody wants': (3, [news, ('CLIENT', 'REPLY', 'OFF'), *multi(('PUBSUB', 'NUMSUB', *'abcde')), ('CLIENT', 'REPLY', 'ON'), ('UNSUBSCRIBE', 'news')]),
        'UNSUBSCRIBE behind GETs': (3, [news, *gets, ('UNSUBSCRIBE', 'news'), *gets]),
        'UNSUBSCRIBE in RESP2': (2, [news, ('PING',), ('UNSUBSCRIBE', 'news'), *gets]),
        'RESET': (2, [news, ('PING',), ('RESET',), *gets]),
        'UNSUBSCRIBE of invalidations': (2, [('SUBSCRIBE', cache), ('PING',), ('UNSUBSCRIBE', cache), *gets])}
    wrong, flood, stop = [], threading.Event(), threading.Event()
    counted, target = [], Conn(HOST, PORT, timeout=60)
    target.must('SET', 'plain', 'x')
    tracker = Conn(HOST, PORT, timeout=60)
    tracker.must('CLIENT', 'TRACKING', 'ON', 'REDIRECT', target.must('CLIENT', 'ID'), 'BCAST', 'PREFIX', 'cached')

    def publish(command, numbers):
        c, n = Conn(HOST, PORT, timeout=60), 0
        while not stop.is_set():
            if not flood.wait(0.01):
                continue
            c.raw(b''.join(encode(*command, n + i) for i in range(16)))
            numbers += [n + i for i in range(16) if c.read() == 1 and command[0] == 'PUBLISH']
            n += 16
        c.close()

    def frames(c, commands, number):
        """Everything up to the reply to a last ECHO."""
        c.raw(b''.join(encode(*command) for command in commands) + encode('ECHO', number))
        got = []
        while not got or got[-1] != str(number):
            got.append(text(c.read()))
        return got[:-1]
    floods = [threading.Thread(target=publish, args=(('PUBLISH', 'news'), counted)), threading.Thread(target=publish, args=(('SET', 'cached'), []))]
    for t in floods:
        t.start()
    for name, (resp, commands) in cases.items():
        c = target if 'invalidations' in name else Conn(HOST, PORT, timeout=60)
        if resp == 3:
            c.must('HELLO', 3)
        silent, heard, rounds, end = frames(c, commands, 0), [], 0, time.time() + seconds / len(cases)
        counted.clear()
        flood.set()
        while time.time() < end:
            rounds += 1
            replies, left = [], False
            for frame in frames(c, commands, rounds):
                if isinstance(frame, list) and frame[:1] == ['message']:
                    heard.append(frame[2])
                    if left:
                        wrong.append(f'{name}: a message behind the UNSUBSCRIBE')
                else:
                    replies.append(frame)
                    left = frame == ['unsubscribe', 'news', 0] or frame == ['unsubscribe', cache, 0] or frame == 'RESET'
            if replies != silent:
                wrong.append(f'{name}: {[a for a, b in zip(replies, silent) if a != b][:1]} instead of {[b for a, b in zip(replies, silent) if a != b][:1]}')
                break
        flood.clear()
        time.sleep(0.05)
        if c is not target:
            if not wrong and heard != [str(i) for i in counted]:
                wrong.append(f'{name}: {len(heard)} messages have come, {len(counted)} were counted')
            c.close()
    stop.set()
    for t in floods:
        t.join()
    tracker.close()
    target.close()
    return wrong


def kept_results(tries):
    """A tracking client waits in XREAD BLOCK for two streams, and they change in many ways."""
    admin, *writers = (Conn(HOST, PORT, timeout=30) for _ in range(3))
    add, script = (lambda k: ('XADD', k, '*', 'f', 'v')), "for _, k in ipairs(KEYS) do redis.call('XADD', k, '*', 'f', 'v') end"
    kinds = {
        'one': lambda a, b: [[add(a)]],
        'two': lambda a, b: [[add(a), add(b)]],
        'again': lambda a, b: [[add(a), add(a), add(b), add(a)]],
        'two writers': lambda a, b: [[add(a)], [add(b)]],
        'transaction': lambda a, b: [[('MULTI',), add(a), add(b), ('EXEC',)]],
        'script': lambda a, b: [[('EVAL', script, 2, a, b)]],
        'rename': lambda a, b: [[add('new' + b), ('RENAME', 'new' + b, b), add(a)]],
        'flush': lambda a, b: [[('FLUSHALL',), add(a)]],
    }
    wrong = []

    def answer(c):
        while (reply := c.read())[0] == b'invalidate':
            pass
        return reply
    for count, (mode, before, kind, _) in enumerate(itertools.product(('', 'BCAST', 'REDIRECT'), (0, 1), kinds, range(tries))):
        keys, told, label = (f'kept{count}a', f'kept{count}b'), set(), f"{mode} {kind}{', read before' * before}"
        reader = hears = Conn(HOST, PORT, timeout=30)
        reader.must('HELLO', 3)
        if mode == 'REDIRECT':
            hears = Conn(HOST, PORT, timeout=30)
            hears.must('HELLO', 3)
        reader.must('CLIENT', 'TRACKING', 'ON', *(['BCAST'] if mode == 'BCAST' else ['REDIRECT', hears.must('CLIENT', 'ID')] if mode else []))
        for k in keys * before:
            admin.must(*add(k))
            reader.send('XREAD', 'STREAMS', k, 0)
            answer(reader)
        reader.send('XREAD', 'BLOCK', 0, 'STREAMS', *keys, '$', '$')
        while info(admin, 'clients')['blocked_clients'] != '1':
            pass
        time.sleep(.002 * before)  # an id is the time in ms, and what they wait for has to be newer than what they have
        for c, commands in zip(writers, kinds[kind](*keys)):
            c.raw(b''.join(encode(*command) for command in commands))
        for c, commands in zip(writers, kinds[kind](*keys)):
            for _ in commands:
                c.read()
        reply = answer(reader)
        result = {k.decode(): entries[-1][0] for k, entries in zip(reply[::2], reply[1::2])}

        def listen():
            hears.send('ECHO', 'enough')
            while (said := hears.read()) != b'enough':
                told.update(keys if said[1] is None else [k.decode() for k in said[1]])
        if mode != 'REDIRECT':  # on another connection a message has no place among the replies
            listen()
            for k in keys:
                last = admin.must('XREVRANGE', k, '+', '-', 'COUNT', 1)
                if k not in told and last and (k in result or kind not in ('one', 'flush')) and result.get(k) != last[0][0]:
                    wrong.append(f'{label}: the result lacks the newest entry of {k}, and nothing was told behind it')
        for k in keys:
            admin.must(*add(k))
        end = time.monotonic() + (1 if len(wrong) < 5 else .02)
        while not told >= set(keys) and time.monotonic() < end:
            listen()
        wrong += [f'{label}: the next change of {k} was not told' for k in keys if k not in told]
        reader.close()
        hears.close()
    return wrong


def waiter(name, end, wrong):
    """Waits again and again beside the flood; every second wait ends because something has come."""
    rng, last, n = random.Random(name), {}, 0
    c, other = Conn(HOST, PORT, timeout=60), Conn(HOST, PORT, timeout=60)
    c.raw(encode('HELLO', 3) + encode('SUBSCRIBE', 'over', 'ch0'))
    c.read()
    over, open_ = False, 2
    while not over:
        if not open_ and time.time() < end:
            command = rng.choice(waits(name, 0.02))
            c.raw(encode('ECHO', str(n)) + encode(*command))
            open_, n = 2, n + 1
            if rng.random() < .5:
                other.must('EVAL', "redis.call('RPUSH', KEYS[1], 1) redis.call('ZADD', KEYS[2], 1, 1) "
                                   "redis.call('XADD', KEYS[3], '*', 'a', 1)", 3, f'{name}l', f'{name}z', f'{name}x')
        got = c.read()
        if not isinstance(got, list) or got[0] not in (b'message', b'subscribe'):
            open_ -= 1
            continue
        kind, channel, what = text(got)
        if kind == 'subscribe':
            open_ -= 1
        elif channel == 'over':
            over = True
        else:
            who, number = what.split(':')
            if int(number) != last.get(who, 0) + 1:
                wrong.put(f'a client that waits, {who}: {number} after {last.get(who, 0)}')
            last[who] = int(number)
    if n < 10 or not last:
        wrong.put(f'a client that waits: {n} waits, messages of {len(last)} publishers')


def pipelines(end, command):
    """Always DEPTH commands under way in each half of the pipeline, so the mail of the workers never runs out."""
    c = Conn(HOST, PORT, timeout=60)
    c.raw(b''.join(command() for _ in range(DEPTH)))
    while time.time() < end:
        c.raw(b''.join(command() for _ in range(DEPTH)))
        for _ in range(DEPTH):
            c.read()
    for _ in range(DEPTH):
        c.read()


def publisher(name, end):
    rng, number = random.Random(name), collections.Counter()

    def command():
        channel = rng.randrange(CHANNELS)
        number[channel] += 1
        return encode('PUBLISH', f'ch{channel}', f'{name}:{number[channel]}')

    pipelines(end, command)


def writer(name, end):
    rng, step = random.Random(name), collections.Counter()

    def command():
        key = f'o{name}.{rng.randrange(4)}'
        verb, *rest = STEP[CYCLE[step[key] % len(CYCLE)]]
        step[key] += 1
        return encode(verb, key, *rest)

    pipelines(end, command)


def closer(end, rounds):
    """Subscribers of a user of their own come, and are closed all at once."""
    admin = Conn(HOST, PORT, timeout=60)
    while time.time() < end:
        admin.must('ACL', 'SETUSER', 'victim', 'on', '>v', '+@all', '~*', '&*')
        victims = [Conn(HOST, PORT, timeout=60) for _ in range(VICTIMS)]
        for i, c in enumerate(victims):
            c.raw(encode('AUTH', 'victim', 'v') + encode('SUBSCRIBE', f'v{i}'))
        for c in victims:
            c.read()
            c.read()
        if rounds.value % 2:
            admin.must('ACL', 'DELUSER', 'victim')
        else:
            admin.must('CLIENT', 'KILL', 'USER', 'victim')
        for c in victims:
            c.close()
        rounds.value += 1


def main():
    admin = Conn(HOST, PORT, timeout=60)
    admin.must('CONFIG', 'SET', 'notify-keyspace-events', 'K$g')
    admin.must('CONFIG', 'SET', 'client-output-buffer-limit', 'pubsub 0 0 0')  # the listener may fall behind
    listener = Conn(HOST, PORT, timeout=60)
    listener.raw(encode('SUBSCRIBE', 'over', *(f'ch{i}' for i in range(CHANNELS))) + encode('PSUBSCRIBE', '__keyspace@0__:o*'))
    for _ in range(CHANNELS + 2):
        listener.read()
    wrong, late = alone(admin) + beside_replies(min(SECONDS, 4)) + kept_results(5), multiprocessing.SimpleQueue()
    end, rounds = time.time() + SECONDS, multiprocessing.Value('i', 0)
    waiting = [multiprocessing.Process(target=waiter, args=(f'wait{i}', end, late)) for i in range(WAITERS)]
    for p in waiting:
        p.start()
    while admin.must('PUBSUB', 'NUMSUB', 'ch0')[1] < 1 + WAITERS:
        time.sleep(0.01)
    work = [multiprocessing.Process(target=publisher, args=(f'p{i}', end)) for i in range(PUBLISHERS)]
    work += [multiprocessing.Process(target=writer, args=(f'w{i}', end)) for i in range(WRITERS)]
    work += [multiprocessing.Process(target=closer, args=(end, rounds))]
    for p in work:
        p.start()

    def finish():
        for p in work:
            p.join()
        admin.must('PUBLISH', 'over', 'over')

    threading.Thread(target=finish).start()
    last, heard = {}, 0
    while True:
        kind, *rest = text(listener.read())
        if kind == 'message':
            channel, what = rest
            if channel == 'over':
                break
            who, number = what.split(':')
            where, now, due = (channel, who), int(number), last.get((channel, who), 0) + 1
        else:
            where = rest[1]
            now, due = rest[2], CYCLE[(CYCLE.index(last[where]) + 1) % len(CYCLE)] if where in last else CYCLE[0]
        heard += 1
        if now != due:
            wrong.append(f'{where}: {now} instead of {due}')
        last[where] = now
    for p in waiting:
        p.join()
    while not late.empty():
        wrong.append(late.get())
    admin.must('CONFIG', 'SET', 'notify-keyspace-events', '')
    admin.must('CONFIG', 'SET', 'client-output-buffer-limit', 'pubsub 32mb 8mb 60')
    for line in wrong[:5]:
        print('  ' + line[:300])
    print(f'{"FAIL" if wrong else "PASS"} message_order: {heard} messages, {rounds.value} times {VICTIMS} subscribers closed, '
          f'{len(wrong)} out of order')
    return 1 if wrong or not rounds.value or heard < 1000 or any(p.exitcode for p in work + waiting) else 0


if __name__ == '__main__':
    sys.exit(main())
