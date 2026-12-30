#!/usr/bin/env python3
"""One word decides a transaction with all its commands.

  watch_decided.py HOST PORT

MOVER runs one command over two keys of different workers in a transaction. DEBUG ATOMIC-COMMIT-DELAY stretches the
moment of its decision, before and behind it. WATCHER has watched one of the keys and sends his own transaction into that
moment, READER one that reads both keys. Replies and keys must be those of one order of the two: MOVER and then WATCHER, who
gets nil if his key has changed, or WATCHER and then MOVER. The server shows both beforehand, one after the other."""
import sys
import time

from _lib import Conn, encode, shards_of

HOST, PORT = sys.argv[1], int(sys.argv[2])
DELAY = 6000  # us
MOMENTS = .3, .6, .75, .9  # of the delay: one before the decision, the others behind it

# name, what is there before, the command
COMMANDS = [
    ('RENAME', [('SET', 'a', 1)], ('RENAME', 'a', 'b')),
    ('RENAME over a value', [('SET', 'a', 1), ('SET', 'b', 2)], ('RENAME', 'a', 'b')),
    ('RENAMENX', [('SET', 'a', 1)], ('RENAMENX', 'a', 'b')),
    ('COPY', [('SET', 'a', 1)], ('COPY', 'a', 'b')),
    ('COPY REPLACE', [('SET', 'a', 1), ('SET', 'b', 2)], ('COPY', 'a', 'b', 'REPLACE')),
    ('MSET', [('SET', 'a', 1), ('SET', 'b', 2)], ('MSET', 'a', 5, 'b', 5)),
    ('MSETNX', [], ('MSETNX', 'a', 5, 'b', 5)),
    ('DEL', [('SET', 'a', 1), ('SET', 'b', 2)], ('DEL', 'a', 'b')),
    ('UNLINK', [('SET', 'a', 1), ('SET', 'b', 2)], ('UNLINK', 'a', 'b')),
    ('SMOVE', [('SADD', 'a', 'm', 'n'), ('SADD', 'b', 'o')], ('SMOVE', 'a', 'b', 'm')),
    ('LMOVE', [('RPUSH', 'a', 'm', 'n'), ('RPUSH', 'b', 'o')], ('LMOVE', 'a', 'b', 'LEFT', 'RIGHT')),
    ('RPOPLPUSH', [('RPUSH', 'a', 'm', 'n'), ('RPUSH', 'b', 'o')], ('RPOPLPUSH', 'a', 'b')),
    ('SINTERSTORE', [('SADD', 'a', 'm', 'n')], ('SINTERSTORE', 'b', 'a')),
    ('SUNIONSTORE', [('SADD', 'a', 'm', 'n'), ('SADD', 'b', 'o')], ('SUNIONSTORE', 'b', 'a', 'b')),
    ('SDIFFSTORE', [('SADD', 'a', 'm', 'n'), ('SADD', 'b', 'm')], ('SDIFFSTORE', 'b', 'a', 'b')),
    ('ZUNIONSTORE', [('ZADD', 'a', 1, 'm'), ('ZADD', 'b', 1, 'm')], ('ZUNIONSTORE', 'b', 2, 'a', 'b')),
    ('ZINTERSTORE', [('ZADD', 'a', 1, 'm')], ('ZINTERSTORE', 'b', 1, 'a')),
    ('ZRANGESTORE', [('ZADD', 'a', 1, 'm')], ('ZRANGESTORE', 'b', 'a', 0, -1)),
    ('GEOSEARCHSTORE', [('GEOADD', 'a', 1, 1, 'm')], ('GEOSEARCHSTORE', 'b', 'a', 'FROMMEMBER', 'm', 'BYRADIUS', 9, 'km')),
    ('BITOP', [('SET', 'a', 1)], ('BITOP', 'AND', 'b', 'a')),
    ('PFMERGE', [('PFADD', 'a', 'm')], ('PFMERGE', 'b', 'a')),
    ('SORT STORE', [('RPUSH', 'a', 2, 1)], ('SORT', 'a', 'STORE', 'b')),
    ('script', [('SET', 'a', 1), ('SET', 'b', 2)], ('EVAL', "redis.call('SET',KEYS[1],7) return redis.call('SET',KEYS[2],7)", 2, 'a', 'b')),
]


def main():
    mover, watcher, reader, control = (Conn(HOST, PORT, timeout=20) for _ in range(4))
    names = [f'k:{i}' for i in range(400)]
    owners = [owner for _, owner in shards_of(control, names)]
    one, other = names[0], next(name for name, owner in zip(names, owners) if owner != owners[0])
    wrong, second, count = {}, 0, 0

    # either worker may be the one that decides: both ways round
    for here in ({'a': one, 'b': other}, {'a': other, 'b': one}):
        at = lambda command: tuple(here.get(word, word) for word in command)
        both = lambda: tuple(control.must('DUMP', here[key]) for key in 'ab')
        reads = encode('MULTI') + b''.join(encode('DUMP', here[key]) for key in 'ab') + encode('EXEC')

        for name, before, command in COMMANDS:
            moves = encode('MULTI') + encode(*at(command)) + encode('EXEC')
            for watched in 'ab':
                mine = encode('MULTI') + encode('SET', here[watched], 'mine') + encode('EXEC')

                def begin():
                    control.must('DEL', one, other)
                    for made in before:
                        control.must(*at(made))
                    watcher.must('WATCH', here[watched])

                def answer(conn, count=3):
                    return str([conn.read() for _ in range(count)][-1])

                def run(conn, commands):
                    conn.raw(commands)
                    return answer(conn), both()

                begin()
                start = both()
                moved, half = run(mover, moves)
                last, end = run(watcher, mine)
                orders, shown = [(moved, last, end)], {start, half, end}
                begin()
                last, half = run(watcher, mine)
                moved, end = run(mover, moves)
                orders.append((moved, last, end))
                shown |= {half, end}

                for moment in MOMENTS:
                    begin()
                    control.must('DEBUG', 'ATOMIC-COMMIT-DELAY', DELAY)
                    try:
                        mover.raw(moves)
                        time.sleep(DELAY * moment / 1e6)
                        watcher.raw(mine)
                        reader.raw(reads)
                        moved, last = answer(mover), answer(watcher)
                        seen = [reader.read() for _ in range(4)][-1]
                    finally:
                        control.must('DEBUG', 'ATOMIC-COMMIT-DELAY', 0)
                    result = moved, last, both()
                    count += 1
                    second += result == orders[0] != orders[1]
                    if result not in orders:
                        wrong.setdefault(f'{name}, {watched} watched', set()).add(f'replies {moved} and {last}')
                    if tuple(seen) not in shown:
                        wrong.setdefault(f'{name}, both read', set()).add(str(seen))
    print(f'watch_decided: {count} moments, the watcher came second in {second}; no legal order: {wrong}')
    good = not wrong and second > count // 8
    print('PASS' if good else 'FAIL')
    return not good


if __name__ == '__main__':
    sys.exit(main())
