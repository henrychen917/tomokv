#!/usr/bin/env python3
"""SORT in its forms with BY and GET beside commands that change two of its keys at once: docs/CORRECTNESS.md, "Reads that take more than one step".

  sorts.py PORT SECONDS

A weight that is read twice, by BY and by GET, has the same value both times, so the reply is in order. Some SORTs end early: LIMIT behind the
last row, a weight that is no number, a source that is missing or no collection, a client that goes away. In the end nobody may still
hold a key: a write makes no version when nobody reads."""
import pathlib
import random
import sys
import threading
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
from _lib import Conn, info_int  # noqa: E402

N = 60
NAMES = [str(i) for i in range(N)]


def main():
    port, seconds = int(sys.argv[1]), float(sys.argv[2])
    control = Conn('127.0.0.1', port)
    control.must('FLUSHALL')
    for i in NAMES:
        control.must('SET', 'w' + i, i)
        control.must('SET', 'd' + i, 'x')
        control.must('HSET', 'h' + i, 'f', i)
    control.must('RPUSH', 'l', *NAMES)
    control.must('SADD', 's', *NAMES)
    control.must('ZADD', 'z', *[x for i in NAMES for x in (i, i)])
    stop, wrong, done = threading.Event(), [], []

    def numbers(reply, step=1):
        return [int(x) for x in reply[::step]]

    forms = [  # arguments behind the source, what the reply has to be
        (['BY', 'w*', 'GET', 'w*'], lambda r: numbers(r) == sorted(numbers(r)) and len(r) == N),
        (['BY', 'w*', 'LIMIT', 3, 4, 'GET', 'w*', 'GET', '#'], lambda r: numbers(r, 2) == sorted(numbers(r, 2)) and len(r) == 8),
        (['BY', 'h*->f', 'DESC', 'GET', 'h*->f', 'GET', 'd*'], lambda r: numbers(r, 2) == sorted(numbers(r, 2), reverse=True)),
        (['BY', 'w*', 'LIMIT', 1000, 5, 'GET', 'w*'], lambda r: r == []),
        (['BY', 'd*', 'GET', 'w*'], lambda r: 'double' in str(r)),
        (['BY', 'nosort', 'LIMIT', 0, 7, 'GET', 'w*', 'GET', 'h*->f'], lambda r: len(r) == 14),
        (['BY', 'w*', 'GET', 'w*', 'STORE', 'to'], lambda r: r == N),
    ]

    def sorter(seed):
        rng, client, count = random.Random(seed), Conn('127.0.0.1', port), 0
        while not stop.is_set():
            source, (rest, right) = rng.choice('lsz'), rng.choice(forms)
            if rng.random() < .1:
                source, right = ('nothing', lambda r: r in ([], 0)) if rng.random() < .5 else ('w1', lambda r: 'WRONGTYPE' in str(r))
            reply = client.cmd('SORT', source, *rest)
            count += 1
            if not right(reply):
                wrong.append(f'SORT {source} {" ".join(map(str, rest))} -> {str(reply)[:160]}')
        done.append(count)

    def writer(seed):
        rng, client = random.Random(seed), Conn('127.0.0.1', port)
        while not stop.is_set():
            a, b = rng.sample(NAMES, 2)
            x, y = rng.randrange(N), rng.randrange(N)
            if rng.random() < .5:
                client.must('MSET', 'w' + a, x, 'w' + b, y)
            else:
                client.must('EVAL', "redis.call('SET', KEYS[1], ARGV[1]) redis.call('SET', KEYS[2], ARGV[2])", 2, 'w' + a, 'w' + b, x, y)

    def leaver(seed):
        rng = random.Random(seed)
        while not stop.is_set():
            client = Conn('127.0.0.1', port)
            for _ in range(rng.randrange(1, 6)):
                client.send('SORT', rng.choice('lsz'), 'BY', 'w*', 'LIMIT', 0, rng.randrange(N), 'GET', 'w*')
            time.sleep(rng.random() / 2000)
            client.close()

    threads = [threading.Thread(target=run, args=(seed,)) for seed, run in enumerate([sorter] * 4 + [writer] * 3 + [leaver])]
    for thread in threads:
        thread.start()
    time.sleep(seconds)
    stop.set()
    for thread in threads:
        thread.join()

    end = time.monotonic() + 5
    while info_int(control, 'all', 'atomic_pending_entries') and time.monotonic() < end:
        time.sleep(.01)
    left, before = info_int(control, 'all', 'atomic_pending_entries'), info_int(control, 'all', 'atomic_entries')
    for i in NAMES:
        control.must('SET', 'w' + i, 1)
        control.must('SET', 'd' + i, 1)
        control.must('HSET', 'h' + i, 'f', 1)
    control.must('RPUSH', 'l', 'q')
    control.must('SADD', 's', 'q')
    control.must('ZADD', 'z', 1, 'q')
    made = info_int(control, 'all', 'atomic_entries') - before
    bad = bool(wrong or left or made)
    print(f'{"FAIL" if bad else "ok"}: {sum(done)} SORTs, {len(wrong)} wrong, {left} versions left over, {made} made by writes at rest', *wrong[:3], sep='\n# ' if wrong else ' ')
    sys.exit(bad)


if __name__ == '__main__':
    main()
