#!/usr/bin/env python3
"""A unit that starts over because a key that it had found alive has ended before its decision: docs/CORRECTNESS.md, "A lifetime ends once".

  startover.py PORT

What it does happens once. It comes to an end, also when it sets short lifetimes itself, or when others renew them all the time. And
the lifetimes that it sets begin when it runs, however long it had to wait."""
import pathlib
import sys
import threading
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
from _lib import Conn  # noqa: E402

LIMIT = 10  # s, for units that compute for some milliseconds
HELD, LIFE = 400, 1000  # ms: the wait of a unit, and the lifetime that it then sets
LIBRARY = "#!lua name=once\nredis.register_function('f', function() return 1 end)"


def main():
    port = int(sys.argv[1])
    control, wrong = Conn('127.0.0.1', port), []
    names = [f'k:{i}' for i in range(400)]
    places = control.must('DEBUG', 'SHARDS', *names)  # shard and worker of each
    shard, worker = min(places)
    here = [n for n, p in zip(names, places) if p[0] == shard]
    beside = next((n for n, p in zip(names, places) if p[0] != shard and p[1] == worker), here[3])  # another shard of this worker, if it has one
    far = next(n for n, p in zip(names, places) if p[1] != worker)
    lock, count, long = here[:3]
    control.must('EVAL', "for i=1,200 do local t={} for j=1,5000 do t[j]=i*j end redis.call('RPUSH',KEYS[1],unpack(t)) end return 1", 1, long)
    work = [('LPOS', long, 'nobody')] * 4
    compute = 'local n=0 for i=1,2000000 do n=n+i end '

    def run(what, unit):  # the last reply
        c = Conn('127.0.0.1', port, timeout=LIMIT)
        for words in unit:
            c.send(*words)
        try:
            return [c.read() for _ in unit][-1]
        except TimeoutError:
            return f'no answer in {LIMIT} s'
        finally:
            c.close()

    def transaction(*commands):
        return [('MULTI',), *commands, ('EXEC',)]

    def check(what, good, got):
        if not good:
            wrong.append(what)
            print(f'FAIL {what}: {got}')

    def fresh(*more):
        control.must('DEL', lock, count, far, beside)
        for words in more:
            control.must(*words)

    # Short lifetimes that it sets itself, and uses.
    own = [
        ('EXEC, one shard', transaction(('SET', lock, 'v', 'PX', 1), ('GET', lock), ('INCR', count), *work), 1, b'v'),
        ('EXEC, two shards of a worker', transaction(('SET', lock, 'v', 'PX', 1), ('INCR', count), ('SET', beside, 1), ('GET', lock), *work), 3, b'v'),
        ('EXEC, two workers', transaction(('SET', lock, 'v', 'PX', 1), ('APPEND', lock, 'w'), ('INCR', count), ('SET', far, 1), *work), 1, 2),
        ('EXEC with PEXPIRE', transaction(('SET', lock, 'v'), ('PEXPIRE', lock, 1), ('EXISTS', lock), ('INCR', count), ('SET', far, 1), *work), 2, 1),
        ('EXEC with RENAME', transaction(('SET', lock, 'v', 'PX', 1), ('RENAME', lock, far), ('GET', far), ('INCR', count), *work), 2, b'v'),
        ('script', [('EVAL', f"redis.call('SET',KEYS[1],'v','PX',1) {compute} redis.call('INCR',KEYS[2]) redis.call('SET',KEYS[3],1) return {{redis.call('GET',KEYS[1])}}",
                     3, lock, count, far)], 0, b'v'),
    ]
    for what, unit, at, want in own:
        fresh()
        got = run(what, unit)
        times = control.must('GET', count)
        check(f'{what}, its own lifetime of 1 ms', isinstance(got, list) and got[at] == want and times == b'1', f'{got}, counted {times}')

    # A key of others ends while it computes: at the start, in the middle, behind the end.
    control.must('CONFIG', 'SET', 'notify-keyspace-events', 'KEA')
    listening = Conn('127.0.0.1', port)
    listening.cmd('SUBSCRIBE', 'told')
    listening.cmd('PSUBSCRIBE', '__keyevent@0__:incr*')
    said = [('PUBLISH', 'told', 'x')]
    once = [  # and the messages and the INCR events that it owes
        ('EXEC, one shard', transaction(('GET', lock), ('INCR', count), *said, *work), 1, 1),
        ('EXEC, two shards of a worker', transaction(('GET', lock), ('INCR', count), ('INCR', beside), *said, *work), 1, 2),
        ('EXEC, two workers', transaction(('GET', lock), ('INCR', count), ('INCR', far), *said, *work), 1, 2),
        ('EXEC with FUNCTION LOAD', transaction(('GET', lock), ('INCR', count), ('INCR', far), ('FUNCTION', 'LOAD', LIBRARY), *work), 0, 2),
        ('EXEC with a script', transaction(('EVAL', "redis.call('INCR',KEYS[2]) return redis.call('GET',KEYS[1])", 2, lock, count), ('INCR', far), *work), 0, 2),
        ('script', [('EVAL', f"local l=redis.call('GET',KEYS[1]) redis.call('INCR',KEYS[2]) redis.call('INCR',KEYS[3]) {compute} return {{l}}", 3, lock, count, far)], 0, 2),
    ]
    runs = 0
    for what, unit, messages, events in once:
        for life in range(2, 26, 3):
            control.must('FUNCTION', 'FLUSH')
            fresh(('SET', lock, 'mine', 'PX', life))
            got = run(what, unit)
            times = [int(control.must('GET', name) or 0) for name in (count, far, beside)]
            control.must('INCRBY', 'last', 1)
            heard = []
            while (event := listening.read())[-1] != b'last':
                heard.append(event[0])
            good = isinstance(got, list) and not any(isinstance(reply, Exception) for reply in got) and times[0] == 1 and sum(times) == events
            check(f'{what}, a key ends after {life} ms', good and heard.count(b'message') == messages and heard.count(b'pmessage') == events,
                  f'{got}, counted {times}, messages {heard.count(b"message")}, events {heard.count(b"pmessage")}')
            runs += 1
    control.must('CONFIG', 'SET', 'notify-keyspace-events', '')
    listening.close()

    # It waits for a transaction that has claimed `count` and lacks its other places.
    waits = [
        ('EXEC, one shard', transaction(('SET', lock, 'mine', 'PX', LIFE), ('INCR', count))),
        ('EXEC, two workers', transaction(('SET', lock, 'mine', 'PX', LIFE), ('INCR', count), ('INCR', far))),
        ('EXEC with EXPIRE', transaction(('SET', lock, 'mine'), ('PEXPIRE', lock, LIFE), ('INCR', count), ('INCR', far))),
        ('script', [('EVAL', "redis.call('SET',KEYS[1],'mine','PX',ARGV[1]) redis.call('INCR',KEYS[2]) return redis.call('INCR',KEYS[3])", 3, lock, count, far, LIFE)]),
    ]
    holder = Conn('127.0.0.1', port)
    missed = []
    for what, unit in waits:
        fresh()
        control.must('DEBUG', 'TXN-PLACE-DEFER', HELD * 1000)
        for words in transaction(('SET', count, 7), ('SET', far, 1)):
            holder.send(*words)
        time.sleep(.03)
        begin = time.monotonic()
        got = run(what, unit)
        took = (time.monotonic() - begin) * 1000
        left = control.must('PTTL', lock)
        [holder.read() for _ in range(4)]
        if took < HELD / 2:
            missed.append(what)
        check(f'{what}, a lifetime of {LIFE} ms after a wait of {took:.0f} ms', left > LIFE - HELD / 2, f'{left} ms left ({got})')

    # Others renew the key all the time, and it never lives as long as the unit computes.
    stop = threading.Event()

    def renew():
        with_ = Conn('127.0.0.1', port)
        while not stop.is_set():
            with_.must('SET', lock, 'v', 'PX', 3)

    others = [threading.Thread(target=renew) for _ in range(2)]
    fresh()
    for thread in others:
        thread.start()
    for what, unit in (('EXEC', once[2][1]), ('script', once[5][1])):
        control.must('DEL', count)
        got = run(what, unit)
        times = control.must('GET', count)
        check(f'{what} beside renewals', isinstance(got, list) and times == b'1', f'{got}, counted {times}')
    stop.set()
    for thread in others:
        thread.join()
    bad = bool(wrong or missed)
    print(f'{"FAIL" if bad else "ok"}: {len(own)} units with lifetimes of their own, {runs} runs while a key ends, {len(waits)} waits, '
          f'2 beside renewals; {len(wrong)} wrong, {len(missed)} did not wait: {", ".join(missed)}')
    sys.exit(bad)


if __name__ == '__main__':
    main()
