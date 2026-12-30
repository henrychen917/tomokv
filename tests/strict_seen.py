#!/usr/bin/env python3
"""Strict order: whoever sees a write that came after a unit sees the unit, too.

  strict_seen.py --binary build/tomokv --cores 0-3 --port 23400 --output DIR

A unit reads A and writes B. It is decided, but another commit is still open below its ticket (DEBUG STRICT-M-HOLD),
so nobody can see it yet. Then somebody changes A. He has waited for the unit's claim, so he comes after it. A plain write
has no ticket: it went straight into the table, and a reader found the new A beside the old B. No order explains that:
the unit read the old A, so it is before the write, and the reader is after the write and before the unit.

Every unit against every kind of write, with both keys on different workers and in one shard (there the unit has no claims,
and gets a ticket because B has versions), looked at by one command over both keys and by one after the other.

The second part: a connection writes A on top of such a unit, and reads A and B in one command behind it. It finds its own
write, and so the unit under it, however far the visible prefix is. So it has to find the unit in B, too.

The third part: a command that only reads A and writes B (COPY, a STORE command) takes A as it is now, above the visible prefix.
The next read of A on its connection comes after it. It found A older than the command had, or another key older than a unit
that the command had come behind.

The fourth part: a transaction that only reads has one moment, also for the commands that look at a key in a way of their own
(SCAN with TYPE, OBJECT, MEMORY USAGE). Somebody puts one value in the place of another all the time, which changes neither the
number of keys nor anything that a lookup has noted."""
import argparse
from pathlib import Path
import sys
import threading
import time

import _lib
from persist13_lib import Run, Server

APPEND = "local v=redis.call('GET',KEYS[1]); redis.call('APPEND',KEYS[2],'+'); return v"
BOTH = "return {redis.call('DUMP',KEYS[1]),redis.call('DUMP',KEYS[2])}"


def cases(a, b):
    text, members, scored, line, table, sketch = ('SET', a, '1'), ('SADD', a, 'x'), ('ZADD', a, 1, 'x'), ('RPUSH', a, 'x'), \
        ('HSET', a, 'f', '1'), ('PFADD', a, 'x')
    writes = {
        'string': [('SET', a, 'new'), ('SET', a, 'new', 'KEEPTTL'), ('INCR', a), ('APPEND', a, 'y'), ('SETRANGE', a, 0, 'q'), ('GETDEL', a),
                   ('DEL', a), ('EVAL', "return redis.call('APPEND',KEYS[1],'z')", 1, a), ('MULTI', a)],
        'sketch': [('PFADD', a, 'y', 'z'), ('DEL', a)],
        'set': [('SADD', a, 'y'), ('SREM', a, 'x'), ('SPOP', a)], 'zset': [('ZADD', a, 5, 'x'), ('ZREM', a, 'x')],
        'list': [('LPUSH', a, 'y'), ('LPOP', a), ('LSET', a, 0, 'q')], 'hash': [('HSET', a, 'f', '2'), ('HDEL', a, 'f')]}
    units = [
        ('COPY', text, 'string', ('COPY', a, b, 'REPLACE')), ('script', text, 'string', ('EVAL', APPEND, 2, a, b)),
        ('EXEC', text, 'string', [('MULTI',), ('GET', a), ('APPEND', b, '+'), ('EXEC',)]),
        ('EXEC after WATCH', text, 'string', [('WATCH', a), ('MULTI',), ('APPEND', b, '+'), ('EXEC',)]),
        ('BITOP', text, 'string', ('BITOP', 'NOT', b, a)), ('PFMERGE', sketch, 'sketch', ('PFMERGE', b, a)),
        ('SUNIONSTORE', members, 'set', ('SUNIONSTORE', b, a)), ('ZUNIONSTORE', scored, 'zset', ('ZUNIONSTORE', b, 1, a)),
        ('ZRANGESTORE', scored, 'zset', ('ZRANGESTORE', b, a, 0, -1)), ('SORT', line, 'list', ('SORT', a, 'ALPHA', 'STORE', b)),
        ('COPY of a list', line, 'list', ('COPY', a, b, 'REPLACE')), ('COPY of a hash', table, 'hash', ('COPY', a, b, 'REPLACE')),
        ('DEL', None, 'none', ('DEL', a, b)), ('FLUSHALL', text, 'string', ('FLUSHALL',))]
    writes['none'] = [('SET', a, 'new'), ('RPUSH', a, 'y'), ('INCR', a)]  # A is not there when the unit looks
    for name, first, kind, unit in units:
        for write in writes[kind]:
            yield name, first, unit if isinstance(unit, list) else [unit], write


def keys(server):
    """A and B on different workers, and in one shard. C on a third shard."""
    shards = {shard: names for owner in server.owners().values() for shard, names in owner.items()}
    first, *others = [list(owner.values()) for owner in server.owners().values()]
    return {'apart': (first[0][0], others[0][0][0]), 'one shard': (first[0][0], first[0][1])}, others[-1][-1][0]


def look(server, commands):
    # A reader may also wait until the unit can be seen. The prefix stands still here, so he is not waited for.
    conn = server.conn(.1)
    try:
        return [conn.must(*command) for command in commands]
    except TimeoutError:
        return None
    finally:
        conn.close()


def drawn(control):
    return _lib.info_int(control, 'server', 'strict_order_m_drawn')


def decided(control, ticket, patience=10):
    """Waits until the unit that takes this ticket is decided. (The prefix stands still, so nobody can see it.)"""
    end = time.monotonic() + patience
    while drawn(control) < ticket:
        if time.monotonic() > end: return False
        time.sleep(.0005)
    time.sleep(.001)
    return True


def one(server, control, a, b, c, versions, first, unit, write):
    old = 'sketch' if unit[0][0] == 'PFMERGE' else 'old'
    control.must('FLUSHALL')
    if first: control.must(*first)
    control.must(*(('PFADD', b, 'w') if old == 'sketch' else ('SET', b, old)))
    before = [control.must('DUMP', key) for key in (a, b)]
    conns = maker, writer, other = [server.conn(20) for _ in range(3)]
    try:
        control.must('DEBUG', 'STRICT-M-HOLD', 'on')
        try:
            last = drawn(control)
            if versions:  # a unit within one shard takes a ticket only then
                other.send('MSET', b, 'mset', c, 'mset') if old == 'old' else other.send('MULTI') or other.send('PFADD', b, 'v') or other.send('SET', c, 1) or other.send('EXEC')
                assert decided(control, last := last + 1)
            for command in unit: maker.send(*command)
            # (A FLUSHALL, and an EXEC on a key with a version that nobody can see yet, are decided when the prefix goes on.)
            decided(control, last + 1, .05)
            changes = [('MULTI',), ('SET', a, 'new'), ('EXEC',)] if write[0] == 'MULTI' else [write]
            for command in changes: writer.send(*command)
            time.sleep(.006)
            both, apart = look(server, [('EVAL_RO', BOTH, 2, a, b)]), look(server, [('DUMP', a), ('DUMP', b)])
        finally:
            control.must('DEBUG', 'STRICT-M-HOLD', 'off')
        answers = [maker.read() for _ in unit]
        assert not any(isinstance(x, Exception) for x in answers), (unit, answers)
        for _ in changes: writer.read()
        done = control.must('DUMP', b) != before[1]
        return done, [bool(now) and now[0] != before[0] and now[1] == before[1] for now in (both and both[0], apart)]
    finally:
        for conn in conns: conn.close()


def own_reads(a, b, keys):
    """(what the unit writes, the connection's own write, its reply if the unit came first, [(reader, right answer)])"""
    read = "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}"
    both, streams = [b'1x', b'1'], [[a.encode(), [[b'1-1', [b'f', b'v']], [b'1-2', [b'f', b'v']]]], [b.encode(), [[b'1-1', [b'f', b'v']]]]]
    count = "local c=redis.call('PFCOUNT',KEYS[1]) redis.call('PFADD',KEYS[1],'n') return c"
    text = [(('MGET', a, b), both), (('MGET', b, a), both[::-1]), (('EXISTS', a, b), 2), (('TOUCH', b, a), 2), (('LCS', a, b), b'1'),
            ([('GET', a), ('GET', b)], both), ([('GET', b), ('GET', a)], both[::-1]), ([('MGET', b, a)], [both[::-1]]), (('EVAL_RO', read, 2, a, b), both),
            (('EVAL', read, 2, b, a), both[::-1]), (('KEYS', '*'), keys), (('DBSIZE',), keys)]
    yield [('MSET', a, 1, b, 1)], ('APPEND', a, 'x'), 2, text
    yield [('EVAL', "redis.call('SET',KEYS[1],1) return redis.call('SET',KEYS[2],1)", 2, a, b)], ('EVAL', "return redis.call('APPEND',KEYS[1],'x')", 1, a), 2, text
    yield [('DEL', a, b)], ('SET', a, 'new', 'NX'), b'OK', [
        (('MGET', a, b), [b'new', None]), (('EXISTS', b, a), 1), ([('GET', b), ('GET', a)], [None, b'new']), (('EVAL_RO', read, 2, a, b), [b'new', None])]
    yield [('SADD', a, 'm'), ('SADD', b, 'm', 'o')], ('SADD', a, 'n', 'm'), 1, [
        (('SINTER', a, b), {b'm'}), (('SUNION', a, b), {b'm', b'n', b'o'}), (('SDIFF', b, a), {b'o'}), (('SINTERCARD', 2, a, b), 1), ([('SINTER', b, a)], [{b'm'}])]
    yield [('ZADD', a, 1, 'm'), ('ZADD', b, 1, 'm', 2, 'o')], ('ZADD', a, 'NX', 3, 'n', 5, 'm'), 1, [
        (('ZINTER', 2, a, b), {b'm'}), (('ZUNION', 2, a, b), {b'm', b'n', b'o'}), (('ZDIFF', 2, b, a), {b'o'}), (('ZINTERCARD', 2, a, b), 1)]
    yield [('PFADD', a, 'm'), ('PFADD', b, 'o')], ('EVAL', count, 1, a), 1, [(('PFCOUNT', a, b), 3), ([('PFCOUNT', b, a)], [3])]
    yield [('XADD', a, '1-1', 'f', 'v'), ('XADD', b, '1-1', 'f', 'v')], ('XADD', a, '1-*', 'f', 'v'), b'1-2', [
        (('XREAD', 'STREAMS', a, b, 0, 0), streams), (('XREAD', 'STREAMS', b, a, 0, 0), streams[::-1]), (('XREAD', 'BLOCK', 50, 'STREAMS', a, b, 0, 0), streams)]


def reads_behind(a, b, c):
    """(start, what the unit writes, a command that only reads A, its reply if the unit came first, [(reader, right answer)])"""
    read, two = "return redis.call('GET',KEYS[1])", "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}"
    old, new = ('MSET', a, 'old', b, 'old', c, 'old'), [('MSET', a, 1, c, 1)]
    text = [(('GET', a), b'1'), (('STRLEN', a), 1), (('GETRANGE', a, 0, 9), b'1'), (('MGET', a, c), [b'1', b'1']), (('MGET', c, a), [b'1', b'1']), (('LCS', a, c), b'1'),
            ([('GET', a)], [b'1']), ([('GET', c), ('GET', a)], [b'1', b'1']), (('EVAL_RO', read, 1, a), b'1'), (('EVAL_RO', two, 2, a, c), [b'1', b'1']), (('EVAL', two, 2, c, a), [b'1', b'1'])]
    yield old, new, ('COPY', a, b, 'REPLACE'), 1, text
    yield old, new, ('BITOP', 'NOT', b, a), 1, text[:4]
    # A stays as it is. But the unit wrote B before the command did, so a reader behind the command finds the unit in C.
    both = [b'old', b'1']
    yield old, [('MSET', b, 1, c, 1)], ('COPY', a, b, 'REPLACE'), 1, [
        (('MGET', a, c), both), (('MGET', c, a), both[::-1]), ([('GET', a), ('GET', c)], both), (('EVAL_RO', two, 2, a, c), both), (('EVAL', two, 2, c, a), both[::-1])]
    for first, second, command, reads in (
            (('SADD', a, 'm'), ('SADD', a, 'n'), ('SUNIONSTORE', b, a), [(('SCARD', a), 2), (('SMEMBERS', a), {b'm', b'n'}), (('SINTER', a, a), {b'm', b'n'}), ([('SISMEMBER', a, 'n')], [1])]),
            (('RPUSH', a, 'm'), ('RPUSH', a, 'n'), ('SORT', a, 'ALPHA', 'STORE', b), [(('LLEN', a), 2), (('LRANGE', a, 0, -1), [b'm', b'n']), (('SORT_RO', a, 'ALPHA'), [b'm', b'n'])]),
            (('ZADD', a, 1, 'm'), ('ZADD', a, 2, 'n'), ('ZRANGESTORE', b, a, 0, -1), [(('ZCARD', a), 2), (('ZSCORE', a, 'n'), b'2'), (('ZUNION', 1, a), [b'm', b'n'])]),
            (('ZADD', a, 1, 'm'), ('ZADD', a, 2, 'n'), ('ZUNIONSTORE', b, 1, a), [(('ZRANGE', a, 0, -1), [b'm', b'n'])]),
            (('HSET', a, 'm', 1), ('HSET', a, 'n', 2), ('COPY', a, b, 'REPLACE'), [(('HLEN', a), 2), (('HGET', a, 'n'), b'2'), (('HMGET', a, 'm', 'n'), [b'1', b'2'])]),
            (('PFADD', a, 'm'), ('PFADD', a, 'n'), ('PFMERGE', b, a), [(('PFCOUNT', a), 2)])):
        yield first, [second, ('SET', c, 1)], command, 1 if command[0] == 'COPY' else b'OK' if command[0] == 'PFMERGE' else 2, reads


def plain(value, right):
    if isinstance(value, Exception): return str(value)
    if isinstance(right, set): return set(value)
    if isinstance(right, int) and isinstance(value, list): return len(value)
    return [plain(v, r) for v, r in zip(value, right)] if isinstance(right, list) and isinstance(value, list) and len(value) == len(right) else value


def own(*case):
    # An EXEC in one shard on a key with a version that nobody can see yet is decided when the prefix goes on. Until
    # then only time tells that it stands there, and a busy machine needs more of it.
    for patience in (.05, .2, 1):
        came_first, answer = own_once(patience, *case)
        if came_first: break
    return came_first, answer


def own_once(patience, server, control, a, b, c, versions, unit, write, first, reader, right, start=()):
    control.must('FLUSHALL')
    deletes = unit[0][0] == 'DEL'
    if deletes: control.must('MSET', a, 'old', b, 'old')
    elif versions: control.must('SET', b, 'old')
    if start: control.must(*start)
    conns = maker, mine, other = [server.conn(20) for _ in range(3)]
    try:
        control.must('DEBUG', 'STRICT-M-HOLD', 'on')
        try:
            last = drawn(control)
            if versions:
                for command in (('MULTI',), ('SET', b, 'w') if deletes else ('DEL', b), ('SET', c, 1), ('EXEC',)): other.send(*command)
                assert decided(control, last := last + 1)
            for command in unit if len(unit) == 1 else [('MULTI',), *unit, ('EXEC',)]: maker.send(*command)
            decided(control, last + 1, patience)
            commands = [write, *([('MULTI',), *reader, ('EXEC',)] if isinstance(reader, list) else [reader])]
            mine.sock.sendall(b''.join(_lib.encode(*command) for command in commands))
            time.sleep(.004)
        finally:
            control.must('DEBUG', 'STRICT-M-HOLD', 'off')
        answers = [mine.read() for _ in commands]
        return answers[0] == first, plain(answers[-1], right)
    finally:
        for conn in conns: conn.close()


def away(server, *busy):
    """A connection whose worker owns none of these keys. The reader may wait for the prefix on their owners."""
    conns = []
    while True:
        conns.append(server.conn(20))
        owners = [owner for _, owner in _lib.shards_of(conns[-1], busy)]
        if conns[-1].must('DEBUG', 'IO-THREAD') not in owners: break
        assert len(conns) < 200, 'no connection away from these owners'
    for conn in conns[:-1]: conn.close()
    return conns[-1]


def text(word):
    return word.decode() if isinstance(word, bytes) else word


def moments(server, seconds):
    """(what, transactions, how many found the second of two states, answers that belong to two moments)"""
    names = [f'typed:{i}' for i in range(300)]
    z = server.conn(20)
    for name in names: z.must('SET', name, 'v')
    k, source = z.must('SCAN', 0, 'COUNT', 100000)[1][:2]  # of the shard with which a SCAN of this connection begins
    z.must('DEL', source)
    z.must('RPUSH', source, 'a', 'b')
    keys, look = ('KEYS', '*'), [('OBJECT', 'ENCODING', k), ('MEMORY', 'USAGE', k)]
    for what, second, reads, state in (
            ('SCAN with TYPE, and TYPE', ('COPY', source, k, 'REPLACE'), [('SCAN', 0, 'COUNT', 100000, 'TYPE', 'list'), keys, ('TYPE', k)],
             lambda r: (text(k) in map(text, r[0][1]), text(r[2]) == 'list')),
            ('OBJECT ENCODING and MEMORY USAGE before and after KEYS', ('SET', k, 'v' * 1000), [*look, keys, *look],
             lambda r: (r[:2], r[3:]))):
        stop = threading.Event()

        def change():
            c = server.conn(20)
            while not stop.is_set():
                for _ in range(8):
                    c.send('SET', k, 'v')
                    c.send(*second)
                for _ in range(16): c.read()
            c.close()

        writer = threading.Thread(target=change)
        writer.start()
        found, wrong, end = [], [], time.monotonic() + seconds
        while time.monotonic() < end:
            for _ in range(4):
                for command in (('MULTI',), *reads, ('EXEC',)): z.send(*command)
            for _ in range(4):
                for _ in range(1 + len(reads)): z.read()
                before, after = state(z.read())
                found.append(after)
                if before != after: wrong.append((before, after))
        stop.set()
        writer.join()
        yield what, len(found), sum(state != found[0] for state in found), wrong
    z.must('DEL', *names)
    z.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True)
    run = Run(args)
    for label, extra in (('ring', []), ('epoll, one database, local reads', ['--net-io', 'epoll', '--databases', '1', '--read-local', '1']),
                         ('reorder, local reads', ['--reorder', '1', '--read-local', '1'])):
        with Server(run, label.split(',')[0], ['--shards', '16', '--strict-order', '1', '--enable-debug-command', 'yes', *extra]) as server:
            control = server.conn(20)
            places, c = keys(server)
            for place, (a, b) in places.items():
                wrong, idle, count = {}, [], 0
                for name, first, unit, write in cases(a, b):
                    if place == 'one shard' and name == 'FLUSHALL': continue
                    done, torn = one(server, control, a, b, c, place == 'one shard', first, unit, write)
                    count += 1
                    if not done: idle.append(name)  # the unit has changed nothing: the case shows nothing
                    if any(torn): wrong.setdefault(name, []).append(str(write[0] if write[0] != 'EVAL' else 'script'))
                run.check(f'{label}: keys {place}: {count} pairs, every unit has written', sorted(set(idle)), [])
                run.check(f'{label}: keys {place}: a write behind a unit is not seen before it', wrong, {})
            for place, (a, b) in places.items():
                wrong, idle, count, versions, aside = {}, [], 0, place == 'one shard', away(server, a, b)
                for unit, write, first, reads in own_reads(a, b, 2 + (place == 'one shard')):
                    for reader, right in reads:
                        came_first, got = own(server, aside, a, b, c, versions, unit, write, first, reader, right)
                        count += 1
                        if not came_first: idle.append((unit, reader))
                        elif got != right: wrong[str(reader)] = got
                run.check(f'{label}: keys {place}: {count} reads behind an own write that came behind a unit', idle, [])
                run.check(f'{label}: keys {place}: who reads his own write sees the unit under it', wrong, {})
                wrong, idle, count = {}, [], 0
                for start, unit, command, first, reads in reads_behind(a, b, c):
                    for reader, right in reads:
                        came_first, got = own(server, aside, a, b, c, False, unit, command, first, reader, right, start)
                        count += 1
                        if not came_first: idle.append((command, reader))
                        elif got != right: wrong[f'{command[0]} behind {unit[0][0]}, then {reader}'] = got
                run.check(f'{label}: keys {place}: {count} reads behind a command that only read their key', idle, [])
                run.check(f'{label}: keys {place}: a read finds what the command before it has found', wrong, {})
                aside.close()
            for what, judged, second, wrong in moments(server, 1.5):
                run.check(f'{label}: {what}: {judged} transactions, {second} in the other of two states', 0 < second < judged, True)
                run.check(f'{label}: {what}: one moment', [len(wrong), wrong[:2]], [0, []])
            control.close()
    return bool(run.finish('strict_seen'))


if __name__ == '__main__':
    sys.exit(main())
