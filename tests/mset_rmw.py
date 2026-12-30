#!/usr/bin/env python3
"""An MSET beside commands that build on the value they find: is anybody's write lost? mset_rmw.py HOST PORT [ROUNDS]

MSET writes 'm' to four keys, and four other connections append to them at the same moment, with APPEND or with a script that
appends to two keys of one shard. Whatever the order, the value ends as 'm' and the appends that came after it, and each
append answers the length that this order gives. A decision of the MSET that is under way when the append reads the old
value must not be covered by it: DEBUG ATOMIC-COMMIT-DELAY holds that moment open (the group has its ticket and nobody
sees it). Before the fix, 1,300 of 2,000 MSETs were lost with the delay, and one now and then without."""
import sys

from _lib import Conn, encode, probe_keys

host, port = sys.argv[1], int(sys.argv[2])
rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 300
APPENDS = 12
BOTH = "return {redis.call('APPEND',KEYS[1],'a'),redis.call('APPEND',KEYS[2],'a')}"
control = Conn(host, port, timeout=30)
writers = [Conn(host, port, timeout=30) for _ in range(5)]


def call(*args):
    control.send(*args)
    return control.read()


def fits(value, lengths):
    """Some order explains it: p appends, the MSET, the others."""
    count = len(lengths)
    return value.startswith(b'm') and any(
        sorted([*range(1, p + 1), *range(2, count - p + 2)]) == sorted(lengths) and len(value) == count - p + 1
        for p in range(count + 1))


def pairs_in_one_shard(names):
    """Two pairs of keys; the keys of a pair lie in one shard, the pairs with different owners."""
    shards = {}
    for name, place in zip(names, call('DEBUG', 'SHARDS', *names)):
        shards.setdefault(tuple(place), []).append(name)
    full = [(place, keys) for place, keys in shards.items() if len(keys) > 1]
    first = full[0]
    other = next((x for x in full if x[0][1] != first[0][1]), full[-1])
    return [first[1][0], first[1][1], other[1][0], other[1][1]]


failed = 0
for delay in (300, 0):
    assert call('DEBUG', 'ATOMIC-COMMIT-DELAY', delay) == b'OK'
    for kind in ('APPEND', 'script'):
        lost = 0
        example = None
        for r in range(rounds):
            tag = f'rmw:{delay}:{kind}:{r}'
            keys = [f'{tag}:{i}' for i in range(4)] if kind == 'APPEND' else pairs_in_one_shard([f'{tag}:{i}' for i in range(400)])
            call('DEL', *keys)
            writers[0].raw(encode('MSET', *(x for key in keys for x in (key, 'm'))))
            for n, conn in enumerate(writers[1:]):
                conn.raw(b''.join(encode('APPEND', keys[(n + j) % 4], 'a') if kind == 'APPEND' else
                                  encode('EVAL', BOTH, 2, *keys[(n + j) % 2 * 2:][:2]) for j in range(APPENDS)))
            writers[0].read()
            lengths = {key: [] for key in keys}
            for n, conn in enumerate(writers[1:]):
                for j in range(APPENDS):
                    reply = conn.read()
                    if kind == 'APPEND':
                        lengths[keys[(n + j) % 4]].append(reply)
                    else:
                        for key, length in zip(keys[(n + j) % 2 * 2:], reply):
                            lengths[key].append(length)
            for key in keys:
                value = call('GET', key)
                if not fits(value, lengths[key]):
                    lost += 1
                    example = example or (value, sorted(lengths[key]))
        failed += lost != 0
        print(f"{'FAIL' if lost else 'ok  '} {kind}, commit delay {delay} us: {lost} of {rounds * 4} keys lost a write", example or '')
assert call('DEBUG', 'ATOMIC-COMMIT-DELAY', 0) == b'OK'
sys.exit(bool(failed))
