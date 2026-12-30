#!/usr/bin/env python3
"""A lifetime that passes while a unit waits for its claims: docs/CORRECTNESS.md, "A lifetime ends once".

  held.py PORT

A transaction, or a command over keys of two shards, is sent while its key k0 is alive, and has to wait: the transaction because DEBUG
TXN-PLACE-DEFER holds back its claims on all shards but the first, the others for such a transaction, which has claimed their second key.
A script waits a second time, between what it reads and what it writes (DEBUG SCRIPT-APPLY-DEFER). Meanwhile k0 ends, and another client is told
so. Then the unit runs. It takes effect after that answer, in both orders, so it may not find k0 any more. The same with a field of a hash,
with a pop that goes on to the next of its keys, and with a key that the transaction only watches."""
import pathlib
import select
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
from _lib import Conn  # noqa: E402

LIFE, HELD = 40, 160  # ms

TRANSACTIONS = [  # the command on k0 (and k1), what it answers without k0
    (('GET', 'k0'), None), (('MGET', 'k0', 'k1'), [None, b'7']), (('EXISTS', 'k0', 'k1'), 1), (('PTTL', 'k0'), -2), (('INCRBY', 'k0', 1), 1), (('APPEND', 'k0', 'x'), 1),
    (('DEL', 'k0', 'k1'), 1), (('GETSET', 'k0', 9), None), (('SETNX', 'k0', 9), 1), (('RENAME', 'k0', 'k1'), 'no such key'), (('COPY', 'k0', 'k1', 'REPLACE'), 0),
]
FIELDS = [  # the same for a hash of which one field ends and one stays
    (('HGET', 'k0', 'f'), None), (('HMGET', 'k0', 'f', 's'), [None, b'1']), (('HEXISTS', 'k0', 'f'), 0), (('HSTRLEN', 'k0', 'f'), 0), (('HLEN', 'k0'), 1),
    (('HKEYS', 'k0'), [b's']), (('HGETALL', 'k0'), [b's', b'1']), (('HRANDFIELD', 'k0', 2), [b's']), (('HSCAN', 'k0', 0), [b'0', [b's', b'1']]),
    (('HPTTL', 'k0', 'FIELDS', 1, 'f'), [-2]), (('HPERSIST', 'k0', 'FIELDS', 1, 'f'), [-2]), (('HPEXPIRE', 'k0', 5000, 'FIELDS', 1, 'f'), [-2]),
    (('HSETNX', 'k0', 'f', 9), 1), (('HSET', 'k0', 'f', 9), 1), (('HINCRBY', 'k0', 'f', 1), 1), (('HDEL', 'k0', 'f', 's'), 1),
    (('EVAL', "return redis.call('HGET',KEYS[1],'f')", 1, 'k0'), None),
]
COMMANDS = [  # what makes k0, the command, what it answers without k0
    (('SET', 'k0', 5), ('BITOP', 'OR', 'k1', 'k0'), 0), (('SET', 'k0', 5), ('COPY', 'k0', 'k1', 'REPLACE'), 0), (('SET', 'k0', 5), ('RENAME', 'k0', 'k1'), 'no such key'),
    (('SET', 'k0', 5), ('RENAMENX', 'k0', 'k1'), 'no such key'), (('SET', 'k0', 5), ('DEL', 'k0', 'k1'), 1), (('SET', 'k0', 5), ('UNLINK', 'k1', 'k0'), 1),
    (('SADD', 'k0', 1, 2), ('SUNIONSTORE', 'k1', 'k0'), 0), (('SADD', 'k0', 1, 2), ('SINTERSTORE', 'k1', 'k0'), 0), (('ZADD', 'k0', 1, 'a'), ('ZUNIONSTORE', 'k1', 1, 'k0'), 0),
    (('ZADD', 'k0', 1, 'a'), ('ZRANGESTORE', 'k1', 'k0', 0, -1), 0), (('ZADD', 'k0', 1, 'a'), ('GEOSEARCHSTORE', 'k1', 'k0', 'FROMLONLAT', -180, -85, 'BYRADIUS', 9, 'km'), 0),
    (('RPUSH', 'k0', 1), ('LMOVE', 'k0', 'k1', 'LEFT', 'LEFT'), None), (('RPUSH', 'k0', 2, 1), ('SORT', 'k0', 'STORE', 'k1'), 0),
    (('SET', 'k0', 5), ('EVAL', "return redis.call('EXISTS',KEYS[1])+redis.call('INCR',KEYS[2])", 2, 'k0', 'k1'), 8),
]
MANY = [f'none:{i}' for i in range(64)]  # with these a command claims all its keys before it looks
POPS = [  # look at k1 first, which the transaction deletes. l3 and l4 are lists that stay, on other shards.
    (('RPUSH', 'k0', 1), ('LMPOP', 2, 'k1', 'k0', 'LEFT'), None), (('ZADD', 'k0', 1, 'a'), ('ZMPOP', 2, 'k1', 'k0', 'MIN'), None),
    (('RPUSH', 'k0', 1), ('LMPOP', 66, 'k1', 'k0', *MANY, 'LEFT'), None), (('ZADD', 'k0', 1, 'a'), ('ZMPOP', 66, 'k1', 'k0', *MANY, 'MIN'), None),
    (('RPUSH', 'k0', 1), ('LMPOP', 68, 'k1', 'k0', *MANY, 'l4', 'l3', 'LEFT'), 'l4'), (('RPUSH', 'k0', 1), ('LMPOP', 68, 'k1', 'k0', 'l0', *MANY, 'l3', 'LEFT'), 'l0'),
]
WATCHED = [('GET', 'k1'), ('KEYS', '*'), ('DBSIZE',), ('PING',)]  # in a transaction that watches k1, which ends while it waits. If it
# only reads, it may have done so at one moment before that.
SCRIPTS = [  # over k0 and two others, and what it answers without k0
    ("local n=redis.call('EXISTS',KEYS[1]) redis.call('SET',KEYS[2],n) redis.call('SET',KEYS[3],n) return n", 0),
    ("local n=redis.call('GET',KEYS[1]) redis.call('DEL',KEYS[2]) redis.call('SET',KEYS[3],1) return n", None),
    ("redis.call('SET',KEYS[2],1) redis.call('SET',KEYS[3],1) return redis.call('INCR',KEYS[1])", 1),
    ("redis.call('SET',KEYS[2],1) redis.call('SET',KEYS[3],1) return redis.call('PTTL',KEYS[1])", -2),
]
HASH_SCRIPTS = [
    ("local n=redis.call('HEXISTS',KEYS[1],'f') redis.call('SET',KEYS[2],n) redis.call('SET',KEYS[3],n) return n", 0),
    ("redis.call('SET',KEYS[2],1) redis.call('SET',KEYS[3],1) return redis.call('HSETNX',KEYS[1],'f',9)", 1),
]
ORDERS = [('k0', 'k1', 'k2'), ('k0', 'k2', 'k1'), ('k0', 'k3', 'k2'), ('k0', 'k4', 'k1')]


def main():
    port = int(sys.argv[1])
    a, b, c, control = (Conn('127.0.0.1', port) for _ in range(4))
    names = [f'k:{i}' for i in range(400)]
    where = [place[0] for place in control.must('DEBUG', 'SHARDS', *names)]
    owner = {place[0]: place[1] for place in control.must('DEBUG', 'SHARDS', *names)}
    low, middle, high = sorted(set(where))[0], sorted(set(where))[len(set(where)) // 2], sorted(set(where))[-1]
    # Parts of one unit that follow each other on the worker of k0. What the first has found alive counts also when the second finds nothing.
    before, behind = min(s for s in owner if owner[s] == owner[middle]), max(s for s in owner if owner[s] == owner[middle])
    on = lambda shard: [n for n, w in zip(names, where) if w == shard]
    # A held transaction has its claims on the lowest shard.
    name = {'k0': on(middle)[0], 'k1': on(low)[0], 'k2': on(high)[0], 'k3': on(before)[1], 'k4': on(behind)[2]}
    lists = {'l0': on(middle)[3], 'l3': on(before)[4], 'l4': on(high)[5]}
    own = lambda words: [name.get(w, lists.get(w, w)) for w in words]
    wrong, missed = [], []

    def judge(what, told, got, want):
        fits = isinstance(want, str) and want in str(got) or got == want
        if told is not None:
            missed.append(what)
        elif not fits:
            wrong.append(what)
            print(f'FAIL {what}: {got}, not {want}, though another client had been told that k0 is gone')

    def begins(fields):  # k0 begins its life, or a field of it. Returns how to ask for it.
        if fields:
            control.must('HSET', name['k0'], 'f', 5, 's', 1)
            control.must('HPEXPIRE', name['k0'], LIFE, 'FIELDS', 1, 'f')
            return 'HGET', name['k0'], 'f'
        control.must('SET', name['k0'], 5, 'PX', LIFE)
        return 'GET', name['k0']

    for words, want in TRANSACTIONS + FIELDS:
        control.must('DEL', *name.values())
        control.must('SET', name['k1'], 7)
        ask = begins((words, want) in FIELDS)
        control.must('DEBUG', 'TXN-PLACE-DEFER', HELD * 1000)
        for sent in (['MULTI'], ['GET', name['k2']], own(words), ['SET', name['k2'], 1], ['EXEC']):
            a.send(*sent)
        time.sleep(LIFE * 2 / 1000)
        told = b.must(*ask)
        judge('MULTI ' + ' '.join(map(str, words)), told, [a.read() for _ in range(5)][-1][1], want)
    for make, words, want in COMMANDS + POPS:
        control.must('DEL', *name.values())
        pop = (make, words, want) in POPS
        control.must(*own([make[0], 'k1', *make[2:]] if pop else ('SET', 'k1', 7)))
        if want in lists:  # it takes from the next list that is there
            for key in lists.values():
                control.must('DEL', key)
                control.must('RPUSH', key, 'x')
            want = [lists[want].encode(), [b'x']]
        control.must('DEBUG', 'TXN-PLACE-DEFER', HELD * 1000)
        for sent in (['MULTI'], ['DEL', name['k1']] if pop else ['SET', name['k1'], 7], ['SET', name['k2'], 1], ['EXEC']):
            c.send(*sent)
        time.sleep(.01)
        control.must(*own(make))
        control.must('PEXPIRE', name['k0'], LIFE)
        a.send(*own(words))
        time.sleep(LIFE * 2 / 1000)
        told = b.must('TYPE', name['k0'])
        early = select.select([a.sock], [], [], 0)[0]
        for _ in range(4):
            c.read()
        judge(' '.join(map(str, words))[:60], 'before' if early else None if told == b'none' else told, a.read(), want)
    for words in WATCHED:
        for writes in (True, False):
            alive = None
            while not alive:  # on a slow machine it can be over before the WATCH
                a.must('UNWATCH')
                control.must('DEL', *name.values())
                control.must('SET', name['k1'], 5, 'PX', LIFE)
                before = control.must(*own(words))
                a.must('WATCH', name['k1'])
                control.must('DEBUG', 'TXN-PLACE-DEFER', HELD * 1000)
                alive = b.must('GET', name['k1'])
            unit = (['MULTI'], own(words), ['SET', name['k2'], 1] if writes else ['GET', name['k2']], ['GET', name['k0']], ['EXEC'])
            for sent in unit:
                a.send(*sent)
            time.sleep(LIFE * 2 / 1000)
            told = b.must('GET', name['k1'])
            got = [a.read() for _ in unit][-1]
            order = lambda reply: sorted(reply) if isinstance(reply, list) else reply
            if not writes and got and order(got[0]) == order(before):
                got = None
            judge(f'WATCH k1 MULTI {" ".join(words)} {"SET" if writes else "GET"} k2', told, got, None)
    control.must('CONFIG', 'SET', 'notify-keyspace-events', 'KEA')
    listening = Conn('127.0.0.1', port)
    listening.cmd('PSUBSCRIBE', '__keyevent@0__:incr*')
    for text, want in SCRIPTS + HASH_SCRIPTS:
        for order in ORDERS:
            control.must('DEL', *name.values())
            ask = begins((text, want) in HASH_SCRIPTS)
            control.must('DEBUG', 'SCRIPT-APPLY-DEFER', HELD * 1000)
            a.send('EVAL', text, 3, *own(order))
            time.sleep(LIFE * 2 / 1000)
            told = b.must(*ask)
            early = select.select([a.sock], [], [], 0)[0]
            control.must('DEBUG', 'SCRIPT-APPLY-DEFER', 0)
            judge(f'EVAL {text} {" ".join(order)}', 'before' if early else told, a.read(), want)
    said = 0
    control.must('INCRBY', 'last', 1)
    while (event := listening.read())[-1] != b'last':
        said += event[0] == b'pmessage'
    control.must('CONFIG', 'SET', 'notify-keyspace-events', '')
    if said != len(ORDERS):  # a script that started over has told nobody of its first run
        wrong.append('the events')
        print(f'FAIL {said} events of {len(ORDERS)} INCR in scripts')
    units = len(TRANSACTIONS + FIELDS + COMMANDS + POPS) + 2 * len(WATCHED) + len(ORDERS) * len(SCRIPTS + HASH_SCRIPTS)
    print(f'{"FAIL" if wrong or len(missed) > 3 else "ok"}: {units} units, {len(wrong)} found a key that was gone, {len(missed)} did not wait: {", ".join(missed)}')
    sys.exit(bool(wrong) or len(missed) > 3)


if __name__ == '__main__':
    main()
