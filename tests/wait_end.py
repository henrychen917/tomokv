#!/usr/bin/env python3
"""The end of a wait: nil says that nothing was there for the client when his time was over.

  wait_end.py HOST PORT

FRONT waits at a key, and BEHIND waits there after him, for 50 ms. A transaction holds what FRONT needs (DEBUG TXN-PLACE-DEFER) when
two elements come. So at the end of BEHIND's time both lie there, as a third client reads, and one of them is his: he gets it when
FRONT has gone, and not the answer nil. (If he has been woken in time and his first key is of another type by then, that is his answer,
as in Redis.) A stream that is named twice counts from both positions. Then every command that waits, with nothing there: nil, and on time, also while
the clients are paused, and with a key that has become one of another type, also when somebody else waits at that key. Several streams that are read from
their ends are read from the ends of one moment. The lookups of a wait that ends so are those of one that is unblocked."""
import sys
import threading
import time

from _lib import Conn, RespError

HOST, PORT = sys.argv[1], int(sys.argv[2])
TIME, HELD = 50, 200  # ms
faults, judged = [], 0


def fault(what):
    faults.append(what)
    print('FAIL', what, flush=True)


def main():
    global judged
    a, front, behind, control = (Conn(HOST, PORT, timeout=10) for _ in range(4))
    names = [f'k:{i}' for i in range(4000)]
    where = [place[0] for place in control.must('DEBUG', 'SHARDS', *names)]
    shards = sorted(set(where))
    on = lambda n: [name for name, w in zip(names, where) if w == shards[n]]
    held, src, other, high = on(0)[0], on(len(shards) // 2)[0], on(len(shards) // 3)[0], on(-1)[0]
    near = on(len(shards) // 2)[1]  # in the shard of src

    def one_behind(what, first, make, second, look, want):
        """`first` waits, then `second`; `make` brings two elements while `first` cannot go on, as its last command."""
        global judged
        control.must('DEL', held, src, other, high, near)
        front.send(*first)
        time.sleep(.01)
        control.must('DEBUG', 'TXN-PLACE-DEFER', HELD * 1000)
        for sent in (['MULTI'], ['DEL', held], ['SET', high, 1], ['EXEC']):
            a.send(*sent)
        time.sleep(.01)
        started = time.monotonic()
        behind.send(*second)
        time.sleep(.01)
        for cmd in make if isinstance(make[0], list) else [make]:
            control.must(*cmd)
        time.sleep(max(0, started + (TIME + 20) / 1000 - time.monotonic()))
        there = control.must(*look)
        got = behind.read()
        front.read()
        for _ in range(4):
            a.read()
        if there != 2:
            return False  # the transaction was over too early
        judged += 1
        if 'another type' in what and isinstance(got, RespError) and got.message.startswith(b'WRONGTYPE'):
            # He has been woken before his time was over, and then the first key speaks, as in Redis. The element stays.
            if control.must(*look) != 1:
                fault(f'{what}: {got!r}, and the element is gone')
        elif got != want:
            fault(f'{what}: {got!r}, not {want!r}, though both elements were there at the end of his time')
        return True

    move = ['BLMOVE', src, held, 'LEFT', 'LEFT', 0]
    push, length, wait = ['RPUSH', src, 'x', 'y'], ['LLEN', src], TIME / 1000
    b = lambda *words: [w.encode() for w in words]
    cases = [
        ('BLMOVE behind a move', move, push, ['BLMOVE', src, near, 'LEFT', 'LEFT', wait], length, b'y'),
        ('BRPOPLPUSH behind a move', move, push, ['BRPOPLPUSH', src, other, wait], length, b'y'),
        ('BLPOP behind a move', move, push, ['BLPOP', src, wait], length, b(src, 'y')),
        ('BRPOP of two keys here, behind a move', move, push, ['BRPOP', near, src, wait], length, b(src, 'y')),
        ('BLPOP of two shards behind a move', move, push, ['BLPOP', other, src, wait], length, b(src, 'y')),
        ('BLMPOP of two shards behind a move', move, push, ['BLMPOP', wait, 2, other, src, 'LEFT', 'COUNT', 5], length, [src.encode(), b('y')]),
        ('BZPOPMIN behind one of two shards', ['BZPOPMIN', held, src, 0], ['ZADD', src, 1, 'x', 2, 'y'], ['BZPOPMIN', src, wait], ['ZCARD', src], b(src, 'y', '2')),
        ('BZMPOP of two shards behind another', ['BZPOPMIN', held, src, 0], ['ZADD', src, 1, 'x', 2, 'y'], ['BZMPOP', wait, 2, other, src, 'MIN'], ['ZCARD', src],
         [src.encode(), [b('y', '2')]]),
        ('BLPOP of two shards behind a move, the first key of another type', move, [['SET', other, 'v'], push], ['BLPOP', other, src, wait], length, b(src, 'y')),
        ('BZPOPMIN behind another, the first key of another type', ['BZPOPMIN', held, src, 0], [['SET', other, 'v'], ['ZADD', src, 1, 'x', 2, 'y']],
         ['BZPOPMIN', other, src, wait], ['ZCARD', src], b(src, 'y', '2')),
    ]
    for case in cases:
        if not any(one_behind(*case) for _ in range(5)):
            fault(f'{case[0]}: never judged')

    empty = [
        ['BLPOP', src, wait], ['BRPOP', src, near, wait], ['BLPOP', src, other, high, wait], ['BLMPOP', wait, 2, src, other, 'RIGHT'], ['BLMOVE', src, other, 'LEFT', 'RIGHT', wait],
        ['BRPOPLPUSH', src, near, wait], ['BZPOPMAX', src, wait], ['BZPOPMIN', src, other, wait], ['BZMPOP', wait, 2, src, near, 'MAX'], ['XREAD', 'BLOCK', TIME, 'STREAMS', src, '$'],
        ['XREAD', 'BLOCK', TIME, 'STREAMS', src, other, near, '$', '$', '$'], ['XREADGROUP', 'GROUP', 'g', 'c', 'BLOCK', TIME, 'STREAMS', 'grouped', '>'],
    ]

    def nil(words, what, during=()):
        """Nothing comes, so the answer is nil, not before the end of the time, and soon after it."""
        global judged
        late = []
        for _ in range(5):  # a busy machine can be late, but not always
            control.must('DEL', src, other, high, near)
            started = time.monotonic()
            behind.send(*words)
            time.sleep(.005)
            for cmd in during:
                control.must(*cmd)
            try:
                got = behind.read()
            except TimeoutError:
                sys.exit(f'FAIL {" ".join(map(str, words))} {what}: no answer')
            took = (time.monotonic() - started) * 1000
            if during and during[0][0] == 'CLIENT':
                control.must('CLIENT', 'UNPAUSE')
            if got is not None:
                return fault(f'{" ".join(map(str, words))} {what}: {got!r}, not nil')
            if took < TIME - 2:
                return fault(f'{" ".join(map(str, words))} {what}: nil after {took:.0f} ms of {TIME}')
            late.append(took - TIME)
            if late[-1] < 15:
                judged += 1
                return None
        return fault(f'{" ".join(map(str, words))} {what}: nil {min(late):.0f} ms late')

    # Both positions count if a client names a stream twice.
    for streams in ([src, src], [src, src, other], [other, src, near, src]):
        for early in range(2):
            control.must('DEL', src, other, near)
            ids = ['$' if name != src else None for name in streams]
            for n, i in enumerate([i for i, name in enumerate(streams) if name == src]):
                ids[i] = '0-0' if n == early else '100-0'
            behind.send('XREAD', 'BLOCK', 1000, 'STREAMS', *streams, *ids)
            time.sleep(.01)
            started = time.monotonic()
            control.must('XADD', src, '1-0', 'f', 'v')
            judged += 1
            try:
                got = behind.read()
            except TimeoutError:
                sys.exit(f'FAIL XREAD of {len(streams)} streams with one of them twice: no answer')
            took = (time.monotonic() - started) * 1000
            if got != [[src.encode(), [[b'1-0', [b'f', b'v']]]]] or took > 500:
                fault(f'XREAD of {len(streams)} streams with one of them twice, the {("first", "second")[early]} from the start: {got!r} after {took:.0f} ms')

    control.must('DEL', 'grouped')
    control.must('XGROUP', 'CREATE', 'grouped', 'g', '$', 'MKSTREAM')
    for words in empty:
        nil(words, 'with nothing there')
        nil(words, 'in a pause of all clients', [('CLIENT', 'PAUSE', 3 * TIME, 'ALL')])
        nil(words, 'in a pause of writes', [('CLIENT', 'PAUSE', 3 * TIME, 'WRITE')])
        if src in words:
            nil(words, 'with a key of another type', [('SET', src, 'v')])
            if words[0] not in ('XREAD', 'XREADGROUP'):
                control.must('DEL', src)
                front.send(*(['BLPOP', src, 0] if 'Z' not in words[0] else ['BZPOPMIN', src, 0]))
                time.sleep(.01)
                nil(words, 'with a key of another type where somebody else waits', [('SET', src, 'v')])
                control.must('DEL', src)
                control.must(*(['RPUSH', src, 'x'] if 'Z' not in words[0] else ['ZADD', src, 1, 'x']))
                front.read()

    # Who may no longer run the command when his time ends has waited for nothing, and nobody has done anything that is denied.
    control.must('ACL', 'SETUSER', 'gone', 'on', 'nopass', '~*', '+@all')
    behind.must('AUTH', 'gone', 'x')
    control.must('ACL', 'LOG', 'RESET')
    for words in empty:
        control.must('ACL', 'SETUSER', 'gone', '+@all')
        nil(words, 'without the permission', [('ACL', 'SETUSER', 'gone', '-@all')])
    if control.must('ACL', 'LOG'):
        fault('the end of a wait stands in ACL LOG')
    control.must('ACL', 'SETUSER', 'gone', '+@all')

    # Several streams that are read from their ends (`$`): these are the ends of one moment. A transaction adds the same entry
    # to two streams again and again, so whoever is told of it in one of them is told of it in the other.
    control.must('DEL', src, other)
    stop, told, torn = threading.Event(), [0] * 3, []

    def add():
        c, n = Conn(HOST, PORT, timeout=20), 0
        while not stop.is_set():
            n += 1
            for words in (('MULTI',), ('XADD', src, 'MAXLEN', 8, f'{n}-0', 'f', 'v'), ('XADD', other, 'MAXLEN', 8, f'{n}-0', 'f', 'v'), ('EXEC',)): c.send(*words)
            for _ in range(4): c.read()
        c.close()

    def follow(me):
        c = Conn(HOST, PORT, timeout=20)
        while not stop.is_set():
            answer = c.cmd('XREAD', 'BLOCK', 200, 'STREAMS', src, other, '$', '$')
            if answer is None: continue
            told[me] += 1
            entries = [[entry[0] for entry in stream[1]] for stream in answer]
            if len(entries) != 2 or entries[0] != entries[1]: torn.append(entries)
        c.close()

    threads = [threading.Thread(target=add), *(threading.Thread(target=follow, args=(me,)) for me in range(3))]
    for thread in threads: thread.start()
    time.sleep(1)
    stop.set()
    for thread in threads: thread.join()
    judged += 1
    if torn or not all(told):
        fault(f'XREAD of two streams from their ends: {len(torn)} of {sum(told)} answers belong to two moments: {torn[:2]}')

    def lookups():
        info = control.must('INFO', 'stats').decode()
        return [int(info.split(name)[1].split()[0]) for name in ('keyspace_hits:', 'keyspace_misses:')]

    strict = control.must('CONFIG', 'GET', 'strict-order')[1] in (b'1', b'yes')
    # (In strict order the last look at several streams is a transaction, and counts as one.)
    for streams in ([src], [src, other, near])[:1 if strict else 2]:
        words, number = ['STREAMS', *streams, *'$' * len(streams)], behind.must('CLIENT', 'ID')

        def count(unblock):
            for key in (src, other, high, near): control.must('DEL', key)
            control.must('XADD', src, '1-1', 'f', 'v')
            before = lookups()
            behind.send('XREAD', 'BLOCK', 0 if unblock else TIME, *words)
            time.sleep(.02)
            if unblock:
                control.must('CLIENT', 'UNBLOCK', number)
            behind.read()
            return [after - was for after, was in zip(lookups(), before)]

        # In strict order a stream with a version is looked at once more when all can see it: then it is counted again.
        seen = []
        while len(seen) < 3 and (not seen or seen[-1][0] != seen[-1][1]): seen.append((count(False), count(True)))
        if seen[-1][0] != seen[-1][1]:
            fault(f'XREAD of {len(streams)}: hits and misses when its time ends, and when it is unblocked: {seen}')
    print(f'{judged} waits judged, {len(faults)} faults')
    return bool(faults)


sys.exit(main())
