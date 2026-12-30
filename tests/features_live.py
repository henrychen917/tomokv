#!/usr/bin/env python3
"""All features at once, at random, on a few keys: writes of every size and type, transactions, scripts, functions, blocking
commands, tracking in all its forms, subscribers, monitors, keyspace events, pauses, limits, saves, moved shards; and clients
are killed at any moment. Every command gets its reply, no wake-up is missing, and when the clients have gone nothing of them is left.

features_live.py HOST PORT [SECONDS] [SEED]"""
import os
import random
import sys
import time
import traceback

from _lib import Conn, encode, info

HOST, PORT = sys.argv[1], int(sys.argv[2])
SECONDS, SEED = float(sys.argv[3]) if len(sys.argv) > 3 else 5, int(sys.argv[4]) if len(sys.argv) > 4 else 1
WRITERS, EARS, SWITCHES = 40, 8, 2
LATE = 15  # seconds; a pause lasts 60 ms at most
SCRIPT = "redis.call('SET',KEYS[1],ARGV[1]) return redis.call('GET',KEYS[2])"
LIBRARY = """#!lua name=storm
redis.register_function('both', function(keys, args) redis.call('SET', keys[1], args[1]) return redis.call('GET', keys[2]) end)
redis.register_function{function_name='look', callback=function(keys) return {redis.call('GET', keys[1]), redis.call('GET', keys[2])} end, flags={'no-writes'}}"""
end = time.monotonic() + SECONDS


def batch(rng):
    """The next commands of a client, as (command, whether it is answered)."""
    k = lambda: b'g:%d' % rng.randrange(40)
    l = lambda: b'l:%d' % rng.randrange(4)
    v = lambda: b'v' * rng.choice((1, 1, 1, 100, 300, 5000, 9000, 60000))  # each is stored, sent or received in a way of its own

    def plain():
        return rng.choice((
            ('GET', k()), ('GET', k()), ('SET', k(), v()), ('SET', k(), v(), 'PX', rng.randrange(1, 9)), ('SET', k(), v(), 'GET'),
            ('SET', k(), v(), 'XX', 'KEEPTTL'), ('SET', b'%0*d' % (rng.choice((10, 200, 8000)), rng.randrange(40)), b'x'), ('SETNX', k(), v()),
            ('GETEX', k(), 'PX', 3), ('GETDEL', k()), ('GETSET', k(), v()), ('APPEND', k(), v()), ('SETRANGE', k(), 9, v()),
            ('PEXPIRE', k(), 2), ('PERSIST', k()), ('DEL', k(), k()), ('UNLINK', k()), ('MGET', k(), k(), k()), ('MSET', k(), v(), k(), v()),
            ('MSETNX', k(), v(), k(), 1), ('COPY', k(), k(), 'REPLACE'), ('RENAME', k(), k()), ('INCR', b'n:%d' % rng.randrange(9)),
            ('BITOP', 'OR', k(), k(), k()), ('PUBLISH', b'c:%d' % rng.randrange(9), v()), ('SPUBLISH', 'c:s', v()), ('RPUSH', l(), v(), 1),
            ('LPOP', l()), ('LMOVE', l(), l(), 'LEFT', 'RIGHT'), ('LRANGE', l(), 0, -1), ('SADD', 's:%d' % rng.randrange(3), k()),
            ('SUNIONSTORE', 's:0', 's:1', 's:2'), ('XADD', 'x:1', 'MAXLEN', 50, '*', 'f', v()), ('EVAL', SCRIPT, 2, k(), k(), v()),
            ('OBJECT', 'ENCODING', k()), ('PING',), ('CLIENT', 'NO-TOUCH', rng.choice(('ON', 'OFF'))), ('CLIENT', 'TRACKINGINFO')))

    def typed():
        """Hashes, sorted sets, streams, bits and what else has a type of its own; the names meet those above now and then."""
        h, z, x = b'h:%d' % rng.randrange(4), b'z:%d' % rng.randrange(4), b'x:%d' % rng.randrange(1, 4)
        any_key, field, score = rng.choice((h, z, x, k(), l())), b'f%d' % rng.randrange(200), rng.randrange(1000)
        return rng.choice((
            ('HSET', h, field, v(), b'f1', 1), ('HGET', h, field), ('HGETALL', h), ('HDEL', h, field), ('HINCRBY', h, 'n', 1), ('HMGET', h, 'f1', field),
            ('HPEXPIRE', h, rng.randrange(1, 9), 'FIELDS', 1, field), ('HTTL', h, 'FIELDS', 1, field), ('HSCAN', h, 0), ('HRANDFIELD', h, 3),
            ('ZADD', z, score, field, 1, 'a'), ('ZADD', z, 'GT', 'CH', score, field), ('ZREM', z, field), ('ZRANGE', z, 0, 20, 'WITHSCORES'), ('ZPOPMIN', z),
            ('ZUNIONSTORE', 'z:0', 2, 'z:1', 'z:2'), ('ZRANGESTORE', 'z:3', z, 0, 9), ('ZINTERCARD', 2, z, 'z:1'), ('ZMSCORE', z, 'a', field), ('ZDIFFSTORE', 'z:2', 2, z, 'z:3'),
            ('XADD', x, 'NOMKSTREAM', '*', 'f', v()), ('XGROUP', 'CREATE', x, 'g', '$', 'MKSTREAM'), ('XREADGROUP', 'GROUP', 'g', field, 'COUNT', 3, 'STREAMS', x, '>'),
            ('XACK', x, 'g', '1-1'), ('XAUTOCLAIM', x, 'g', 'c', 0, 0), ('XTRIM', x, 'MAXLEN', 5), ('XRANGE', x, '-', '+', 'COUNT', 5), ('XINFO', 'STREAM', x), ('XDEL', x, '1-1'),
            ('SETBIT', k(), rng.randrange(1 << 17), 1), ('BITCOUNT', k()), ('BITFIELD', k(), 'INCRBY', 'u8', 100, 7), ('GETRANGE', k(), 3, 999), ('STRLEN', k()),
            ('PFADD', 'p:%d' % rng.randrange(3), field), ('PFCOUNT', 'p:0', 'p:1'), ('PFMERGE', 'p:0', 'p:1', 'p:2'), ('LCS', k(), k(), 'LEN'),
            ('GEOADD', 'e:1', 13.3, 38.1, field), ('GEOSEARCHSTORE', 'e:2', 'e:1', 'FROMLONLAT', 15, 37, 'BYRADIUS', 300, 'km'),
            ('SORT', l(), 'ALPHA', 'STORE', 'l:9'), ('SORT_RO', l(), 'BY', 'g:*', 'GET', 'g:*', 'ALPHA'), ('LMPOP', 2, l(), l(), 'LEFT', 'COUNT', 3), ('LINSERT', l(), 'BEFORE', 1, v()),
            ('LTRIM', l(), 0, 30), ('LREM', l(), 0, 1), ('LPOS', l(), 1), ('SINTERSTORE', 's:2', 's:0', 's:1'), ('SMOVE', 's:0', 's:1', k()), ('SPOP', 's:1'), ('SDIFF', 's:0', 's:1'),
            ('DUMP', any_key), ('RESTORE', any_key, 0, 'no dump'), ('TYPE', any_key), ('TOUCH', k(), k()), ('EXISTS', k(), k(), any_key), ('DEL', any_key, k(), h), ('UNLINK', h, z, x),
            ('PEXPIRE', any_key, rng.randrange(1, 20)), ('PTTL', any_key), ('PEXPIREAT', any_key, 1), ('RENAMENX', any_key, k()), ('COPY', any_key, k()), ('RENAME', any_key, any_key),
            ('MOVE', k(), 1), ('SELECT', rng.choice((0, 0, 1))), ('RANDOMKEY',), ('DBSIZE',), ('MEMORY', 'USAGE', any_key), ('OBJECT', 'FREQ', k()), ('LOLWUT',),
            ('FCALL', 'both', 2, k(), k(), v()), ('FCALL_RO', 'look', 2, k(), k()), ('EVAL', "return redis.call('HGETALL', KEYS[1])", 1, h),
            ('EVALSHA', '0' * 40, 0), ('EVAL_RO', "return {redis.call('GET', KEYS[1]), redis.call('ZCARD', KEYS[2])}", 2, k(), z), ('WAITAOF', 0, 0, 1)))

    what = rng.random()
    if what < .8:
        return [((plain if rng.random() < .6 else typed)(), True)]
    if what < .88:
        unit = [(plain if rng.random() < .6 else typed)() for _ in range(rng.randrange(1, 5))]
        watch = [(('WATCH', k(), k()), True)] * (rng.random() < .4)
        return watch + [(one, True) for one in (('MULTI',), *unit, rng.choice((('EXEC',), ('EXEC',), ('DISCARD',))))]
    if what < .94:
        return [(rng.choice((('BLPOP', l(), l(), '0.01'), ('BLMOVE', l(), l(), 'LEFT', 'LEFT', '0.01'), ('WAIT', 1, 5),
                             ('XREAD', 'BLOCK', 9, 'STREAMS', 'x:1', 'x:2', '$', '$'), ('BZPOPMIN', 'z:1', 'z:2', '0.01'),
                             ('BLMPOP', '0.01', 2, l(), l(), 'RIGHT'), ('XREADGROUP', 'GROUP', 'g', 'c', 'BLOCK', 9, 'STREAMS', 'x:1', '>'))), True)]
    if what < .96:
        return [(('CLIENT', 'REPLY', 'SKIP'), False), (plain(), False)]
    if what < .98:
        return [(('CLIENT', 'TRACKING', *rng.choice((('OFF',), ('ON',), ('ON', 'NOLOOP'), ('ON', 'OPTIN'), ('ON', 'BCAST', 'PREFIX', 'g:1')))), True),
                (('CLIENT', 'CACHING', 'YES'), True)]
    return [(rng.choice((('RESET',), ('HELLO', 3), ('HELLO', 2), ('CLIENT', 'LIST'), ('INFO',), ('UNWATCH',), ('KEYS', 'g*'), ('SCAN', 0),
                         ('CLIENT', 'UNBLOCK', rng.randrange(9, 200)))), True)]


def writer(rng, report):
    conn, done, longest = Conn(HOST, PORT, LATE), 0, 0.0
    while time.monotonic() < end:
        todo = [one for _ in range(rng.choice((1, 1, 3, 30, 200))) for one in batch(rng)]
        frames, asked, got = b''.join(encode(*c) for c, _ in todo), [c for c, answered in todo if answered], 0
        began = time.monotonic()
        try:
            cut = rng.randrange(len(frames)) if rng.random() < .2 else 0  # in two pieces, anywhere
            if cut:
                conn.raw(frames[:cut])
                time.sleep(rng.random() / 200)
            conn.raw(frames[cut:])
            if rng.random() < .05:
                time.sleep(rng.random() / 10)  # it does not read for a while
            for got in range(len(asked)):
                while conn.file.peek(1)[:1] == b'>':  # news about keys that it has read
                    conn.read()
                conn.read()
            done += len(asked)
            longest = max(longest, time.monotonic() - began)
        except TimeoutError:
            report(f'HANG: {got} of {len(asked)} replies after {time.monotonic() - began:.1f} s; the next is for {str(asked[got])[:90]}')
            return 1
        except (AssertionError, OSError, EOFError):  # killed
            conn.close()
            conn = Conn(HOST, PORT, LATE)
    report(f'{done} {longest * 1000:.0f}')
    return 0


def ear(rng, _):
    while time.monotonic() < end:
        conn = Conn(HOST, PORT, LATE)
        try:
            conn.raw(rng.choice((
                encode('PSUBSCRIBE', '*'), encode('SUBSCRIBE', *(f'c:{i}' for i in range(9))) + encode('UNSUBSCRIBE', 'c:3'), encode('SSUBSCRIBE', 'c:s'),
                encode('MONITOR'), encode('HELLO', 3) + encode('CLIENT', 'TRACKING', 'ON', 'BCAST') + encode('PSUBSCRIBE', '__key*'))))
            stop = min(end, time.monotonic() + rng.choice((.01, .1, .5)))
            while time.monotonic() < stop:
                conn.sock.settimeout(.05)
                try:
                    if not conn.sock.recv(1 << 20):
                        break
                except TimeoutError:
                    pass
                if rng.random() < .01:
                    time.sleep(rng.random() / 20)  # it reads slowly for a moment
        except OSError:
            pass
        conn.close()
    return 0


def switches(rng, _):
    conn = Conn(HOST, PORT, LATE)
    me = conn.must('CLIENT', 'ID')
    while time.monotonic() < end:
        # A soft limit for an hour bounds the room of messages, and nobody is closed because this script is slow.
        command = rng.choice((
            ('CLIENT', 'PAUSE', rng.randrange(1, 60), rng.choice(('WRITE', 'ALL'))), ('CLIENT', 'UNPAUSE'),
            ('CONFIG', 'SET', 'notify-keyspace-events', rng.choice(('KEA', 'KEA', 'KEA', ''))),
            ('CONFIG', 'SET', 'client-output-buffer-limit', f'pubsub 0 {rng.choice((1 << 16, 1 << 18, 1 << 20))} 3600'),
            ('CLIENT', 'KILL', 'ID', me + rng.randrange(2, 99)), ('CLIENT', 'KILL', 'ID', me + rng.randrange(2, 999)),
            ('CONFIG', 'SET', 'maxmemory', rng.choice((0, 0, '40mb'))), ('CONFIG', 'SET', 'maxmemory-policy', rng.choice(('allkeys-lru', 'noeviction'))),
            ('CONFIG', 'SET', 'tracking-table-max-keys', rng.choice((5, 1000000))), ('DEBUG', 'HANDOFF', rng.randrange(4), rng.randrange(4)),
            ('BGSAVE',), ('BGREWRITEAOF',), ('FLUSHALL', rng.choice(('ASYNC', 'SYNC'))), ('SWAPDB', 0, 1), ('SCRIPT', 'FLUSH')))
        try:
            conn.cmd(*command)  # some are refused: a save runs, the shard is on its way
        except TimeoutError:
            print(f'HANG: {command}', flush=True)
            return 1
        except (OSError, EOFError):  # the other one has killed this connection
            conn = Conn(HOST, PORT, LATE)
        time.sleep(rng.random() / 30)
    return 0


def left_behind(admin):
    """What INFO still counts of the clients, all of which have gone."""
    until = time.monotonic() + LATE
    while True:
        now = {**info(admin, 'clients'), **info(admin, 'stats')}
        left = {name: now[name] for name in ('connected_clients', 'blocked_clients', 'tracking_clients', 'pubsub_clients', 'watching_clients', 'pubsub_channels',
                                             'pubsub_patterns', 'pubsubshard_channels', 'tracking_total_keys', 'tracking_total_prefixes')
                if name in now and int(now[name]) != (name == 'connected_clients')}
        if not left or time.monotonic() > until:
            return left
        time.sleep(.05)


def main():
    admin = Conn(HOST, PORT, LATE)
    admin.must('FUNCTION', 'LOAD', 'REPLACE', LIBRARY)
    admin.close()
    read, write = os.pipe()
    jobs = [(writer, lambda text: os.write(write, text.encode() + b'\n'))] * WRITERS + [(ear, None)] * EARS + [(switches, None)] * SWITCHES
    children = {}
    for n, (work, arg) in enumerate(jobs):
        if pid := os.fork():
            children[pid] = work.__name__
            continue
        try:
            code = work(random.Random(SEED * 1000 + n), arg)
        except BaseException:
            traceback.print_exc()
            code = 2
        os._exit(code)
    failed = [children[pid] for pid in children if os.waitpid(pid, 0)[1]]
    os.close(write)
    with os.fdopen(read) as lines:
        reports = lines.read().splitlines()
    for line in reports:
        if line.startswith('HANG'):
            print(line)
    numbers = [line.split() for line in reports if not line.startswith('HANG')]
    admin = Conn(HOST, PORT, LATE)
    for command in (('CLIENT', 'UNPAUSE'), ('CONFIG', 'SET', 'notify-keyspace-events', '', 'maxmemory', 0), ('FLUSHALL',)):
        admin.must(*command)
    left, missing = left_behind(admin), int(info(admin, 'server').get('park_wakes_missing', 0))
    if left:
        print('LEFT BEHIND:', left)
    print(f'features_live: {sum(int(n[0]) for n in numbers)} commands of {WRITERS} clients answered, the slowest batch after '
          f'{max((int(n[1]) for n in numbers), default=0)} ms, {len(failed)} failed {sorted(set(failed)) or ""}, wake-ups missing: {missing}')
    return bool(failed or missing or left)


if __name__ == '__main__':
    sys.exit(main())
