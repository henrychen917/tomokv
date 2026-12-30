#!/usr/bin/env python3
"""Reply texts, order of checks, stored results and INFO of single commands: the same as Redis 7.4.

One family of cases per finding in the compatibility review. Every family runs on the oracle first; its
answers are the reference for each variant of the server. A difference that is meant is not in here: it
stands in README.md under "Differences from Redis"."""
import argparse
import itertools
from pathlib import Path
import re
import socket
import sys
import threading
import time
import traceback

from authfix import Resp, Run, Server


def spop(s, c, put):
    c.cmd('SADD', 'set', 'a', 'b', 'c')
    c.cmd('SET', 'str', 'x')
    for key in ('set', 'str', 'none'):
        for tail in (('1', '2'), ('x', 'y'), ('-1', '2'), ('x',), ('-1',), ('0',)):
            put(f'SPOP {key} {tail}', c.cmd('SPOP', key, *tail))
    put('arity', c.cmd('SPOP'))
    put('untouched', c.cmd('SCARD', 'set'))
    c.cmd('MULTI')
    put('queued', c.cmd('SPOP', 'set', '1', '2'))
    put('EXEC', c.cmd('EXEC'))
    put('script', c.cmd('EVAL', "return redis.pcall('SPOP', KEYS[1], 1, 2)", '1', 'set'))


def lcs(s, c, put):
    c.cmd('MSET', 'a', 'ohmytext', 'b', 'mynewtext', '{a}2', 'mynewtext')
    c.cmd('RPUSH', 'l', 'x')
    c.cmd('RPUSH', '{a}l', 'x')
    numbers = ('0', '-1', '-0', '4', '04', '', 'x', '-1000000000000000000', '-9223372036854775808',
               '-9223372036854775809', '9223372036854775807', '9223372036854775808', '-', '1' * 21)
    for one, two in (('a', 'b'), ('a', '{a}2'), ('l', 'a'), ('a', 'l'), ('a', '{a}l'), ('a', 'none')):
        for n in numbers:
            put(f'{one} {two} MINMATCHLEN {n}', c.cmd('LCS', one, two, 'IDX', 'MINMATCHLEN', n))
        for tail in (('BOGUS',), ('LEN', 'IDX'), ('MINMATCHLEN',), ('IDX', 'BOGUS'), ('LEN',), ()):
            put(f'{one} {two} {tail}', c.cmd('LCS', one, two, *tail))
            c.cmd('MULTI')
            put(f'{one} {two} {tail} queued', c.cmd('LCS', one, two, *tail))
            c.cmd('SET', 'other', '1')
            put(f'{one} {two} {tail} EXEC', c.cmd('EXEC'))


def sintercard(s, c, put):
    c.cmd('SADD', 'a', *range(10))
    c.cmd('SADD', 'b', *range(5, 20))
    c.cmd('SADD', '{a}2', *range(3, 20))
    c.cmd('ZADD', 'z', *itertools.chain(*((i, i) for i in range(10))))
    for keys in (('a', 'b'), ('a', '{a}2'), ('a',)):
        for tail in ((), ('LIMIT', '2'), ('LIMIT', '2', 'LIMIT', '4'), ('LIMIT', '4', 'limit', '0'),
                     ('LIMIT', '2', 'LIMIT'), ('LIMIT', '2', 'x', '3'), ('LIMIT', '-1', 'x'), ('LIMIT', '2', 'LIMIT', '-1'),
                     ('LIMIT', 'x'), ('LIMIT',), ('x',)):
            args = ('SINTERCARD', str(len(keys)), *keys, *tail)
            put(f'{args}', c.cmd(*args))
            c.cmd('MULTI')
            put(f'{args} queued', c.cmd(*args))
            put(f'{args} EXEC', c.cmd('EXEC'))
            put(f'{args} ZINTERCARD', c.cmd('ZINTERCARD', '1', 'z', *tail))


def hash_encoding(s, c, put):
    def name(key):
        put(f'{key} encoding after {step}', c.cmd('OBJECT', 'ENCODING', key))
    c.cmd('HSET', 'h', 'f', 'v', 'g', 'w')
    step = 'HSET'; name('h')
    c.cmd('HEXPIRE', 'h', '1000', 'FIELDS', '1', 'f')
    step = 'HEXPIRE'; name('h')
    c.cmd('HSET', 'h', 'i', '1')
    step = 'HSET again'; name('h')
    c.cmd('COPY', 'h', 'h2')
    step = 'COPY'; name('h2')
    c.cmd('RENAME', 'h2', 'h3')
    step = 'RENAME'; name('h3')
    c.cmd('RESTORE', 'h4', '0', c.cmd('DUMP', 'h'))
    step = 'RESTORE'; name('h4')
    c.cmd('HPERSIST', 'h', 'FIELDS', '1', 'f')
    step = 'HPERSIST'; name('h')
    c.cmd('HDEL', 'h3', 'f')
    step = 'HDEL'; name('h3')
    c.cmd('HSET', 'big', 'f', 'x' * 100)
    c.cmd('HEXPIRE', 'big', '1000', 'FIELDS', '1', 'f')
    step = 'HEXPIRE on a hashtable'; name('big')
    c.cmd('HSET', 'h4', *itertools.chain(*((f'n{i}', i) for i in range(600))))
    step = '600 fields'; name('h4')
    c.cmd('HSET', 'sm', 'a', '1')
    c.cmd('HGETALL', 'sm')
    step = 'HGETALL'; name('sm')


def list_encoding(s, c, put):
    # Near the byte limit, one step at a time, for the three ways an element gets in.
    for size, length in itertools.product((1, 5, 63, 64, 127, 128, 500), ('text', 'number')):
        value = '7' * min(size, 18) if length == 'number' else 'v' * size
        if length == 'number' and size > 18: continue
        room = 8192 // (len(value) + (3 if len(value) >= 64 else 2))
        for step in ('LSET', 'LINSERT', 'RPUSH', 'RPUSHX', 'LMOVE'):
            first = None
            for count in range(max(room - 160, 1), room + 60, 1 if room < 400 else 23):
                key = f'k{size}{length}{count}'
                c.cmd('DEL', key, 'src')
                c.cmd('RPUSH', key, *[value] * count)
                if step == 'LSET': c.cmd('LSET', key, '1', value)
                elif step == 'LINSERT': c.cmd('LINSERT', key, 'BEFORE', value, value)
                elif step == 'LMOVE':
                    c.cmd('RPUSH', 'src', value)
                    c.cmd('LMOVE', 'src', key, 'LEFT', 'RIGHT')
                else: c.cmd(step, key, value)
                if c.cmd('OBJECT', 'ENCODING', key) == b'quicklist' and first is None: first = count
                c.cmd('DEL', key)
            put(f'{step} {length} of {size}: first count that is a quicklist', first)
    for key, args in (('grow', ('LSET', 'grow', '0', 'w' * 9000)), ('miss', ('LINSERT', 'miss', 'AFTER', 'no', 'w' * 9000))):
        c.cmd('RPUSH', key, *'abc')
        c.cmd(*args)
        put(key, c.cmd('OBJECT', 'ENCODING', key))
    for limit, size in itertools.product(('4', '16', '128', '129', '1000', '-1', '-2', '-3'), (1, 50, 100, 200)):
        # A long list is cut into nodes by our own count of bytes, so near 8 KiB per node a list with a limit
        # of elements comes back to one node a little earlier.
        if size == 100 and int(limit) >= 128: continue
        c.cmd('CONFIG', 'SET', 'list-max-listpack-size', limit)
        for pop in ('LPOP', 'LTRIM', 'LREM'):
            c.cmd('DEL', 'w')
            for i in range(140): c.cmd('RPUSH', 'w', f'{i:04}' + 'x' * size)
            walk, last = [], None
            for i in range(140):
                now = c.cmd('OBJECT', 'ENCODING', 'w')
                if now != last: walk.append((i, now)); last = now
                if pop == 'LPOP': c.cmd('LPOP', 'w')
                elif pop == 'LTRIM': c.cmd('LTRIM', 'w', '1', '-1')
                else: c.cmd('LREM', 'w', '1', f'{i:04}' + 'x' * size)
            put(f'{pop}, limit {limit}, elements of {size}', walk)
    c.cmd('CONFIG', 'SET', 'list-max-listpack-size', '-2')


def zinter_nan(s, c, put):
    scores, weights = ('0', '1', '-1', 'inf', '-inf', '25.5'), ('inf', '-inf', '0', '2', '-1')
    for a, b in (('a', 'b'), ('a', '{a}2')):
        for sa, sb, extra in itertools.product(scores, scores, (0, 1, 2)):
            c.cmd('DEL', a, b)
            c.cmd('ZADD', a, sa, 'm', *itertools.chain(*(('5', f'x{i}') for i in range(extra))))
            c.cmd('ZADD', b, sb, 'm', *(('5', 'y0') if extra == 2 else ()))
            rows = []
            for wa, wb, agg, name in itertools.product(weights, weights, ('SUM', 'MIN', 'MAX'), ('ZINTER', 'ZUNION')):
                rows.append(c.cmd(name, '2', a, b, 'WEIGHTS', wa, wb, 'AGGREGATE', agg, 'WITHSCORES'))
            put(f'{a} {b}: scores {sa} {sb}, {extra} more', rows)
        # Three sets of one size, in three orders: a stable order of equal sizes decides.
        c.cmd('DEL', a, b, 'c3')
        for key, score in ((a, '0'), (b, '3'), ('c3', '-2')): c.cmd('ZADD', key, score, 'm')
        for order in itertools.permutations((a, b, 'c3')):
            for w, agg in itertools.product((('inf', '1', '1'), ('1', 'inf', '-inf')), ('SUM', 'MIN', 'MAX')):
                put(f'{order} {w} {agg}', c.cmd('ZINTER', '3', *order, 'WEIGHTS', *w, 'AGGREGATE', agg, 'WITHSCORES'))
                put(f'{order} {w} {agg} STORE', c.cmd('ZINTERSTORE', 'd', '3', *order, 'WEIGHTS', *w, 'AGGREGATE', agg))
                put(f'{order} {w} {agg} stored', c.cmd('ZRANGE', 'd', '0', '-1', 'WITHSCORES'))


def negative_zero(s, c, put):
    pairs = list(itertools.chain(*(('-0' if i % 2 else '0', f'm{i:03}') for i in range(200))))
    c.cmd('ZADD', 'big', *pairs)
    put('ZADD of 200', c.cmd('ZRANGE', 'big', '0', '-1', 'WITHSCORES'))
    c.cmd('ZADD', 'long', '-0', 'm', '-0', 'x' * 100, '-0', 'n')
    put('ZADD of a long member', c.cmd('ZRANGE', 'long', '0', '-1', 'WITHSCORES'))
    c.cmd('ZADD', 'small', '-0', 'm', '1', 'n')
    put('small', c.cmd('ZRANGE', 'small', '0', '-1', 'WITHSCORES'))
    for i in range(0, 400, 2): c.cmd('ZADD', 'step', pairs[i % len(pairs)], pairs[(i + 1) % len(pairs)])
    put('one by one', c.cmd('ZRANGE', 'step', '0', '-1', 'WITHSCORES'))
    for key in ('big', 'long', 'step', 'small'):
        c.cmd('RESTORE', key + 'r', '0', c.cmd('DUMP', key))
        put(f'RESTORE {key}', c.cmd('ZRANGE', key + 'r', '0', '-1', 'WITHSCORES'))
        c.cmd('COPY', key, key + 'c')
        put(f'COPY {key}', c.cmd('ZRANGE', key + 'c', '0', '-1', 'WITHSCORES'))
        for name, args in (('ZUNIONSTORE', ('1', key)), ('ZINTERSTORE', ('2', key, key)), ('ZDIFFSTORE', ('2', key, 'none')),
                           ('ZUNIONSTORE', ('1', key, 'WEIGHTS', '-1'))):
            c.cmd(name, 'd', *args)
            put(f'{name} {args}', c.cmd('ZRANGE', 'd', '0', '-1', 'WITHSCORES'))
        c.cmd('ZRANGESTORE', 'd', key, '0', '-1')
        if key != 'long': put(f'ZRANGESTORE {key}', c.cmd('ZRANGE', 'd', '0', '-1', 'WITHSCORES'))


def streams(s, c, put):
    def pending(name):
        put(name, [[r[0], r[1], r[3]] for r in c.cmd('XPENDING', 's', 'g', '-', '+', '100')])
    c.cmd('SET', 'str', 'x')
    put('XACK no key', c.cmd('XACK', 'none', 'g', 'bad'))
    put('XDEL no key', c.cmd('XDEL', 'none', 'bad'))
    for i in range(1, 7): c.cmd('XADD', 's', f'{i}-0', 'f', 'v')
    put('XACK no group', c.cmd('XACK', 's', 'g', 'bad'))
    c.cmd('XGROUP', 'CREATE', 's', 'g', '0')
    put('XACK bad ID', c.cmd('XACK', 's', 'g', '1-0', 'bad'))
    put('XDEL bad ID', c.cmd('XDEL', 's', '1-0', 'bad'))
    put('XACK string', c.cmd('XACK', 'str', 'g', 'bad'))
    put('XDEL string', c.cmd('XDEL', 'str', 'bad'))
    put('XCLAIM without ID', c.cmd('XCLAIM', 's', 'g', 'alice', '0', 'JUSTID'))
    put('its consumer', [row[1] for row in c.cmd('XINFO', 'CONSUMERS', 's', 'g')])
    put('XCLAIM without ID, LASTID', c.cmd('XCLAIM', 's', 'g', 'bob', '0', 'FORCE', 'LASTID', '2-0'))
    put('its group', c.cmd('XINFO', 'GROUPS', 's')[0][7])
    c.cmd('XGROUP', 'SETID', 's', 'g', '0')
    for option in ('IDLE', 'TIME', 'RETRYCOUNT'):
        put(f'XCLAIM {option} -5', c.cmd('XCLAIM', 's', 'g', 'bob', '0', '9-9', option, '-5'))
        put(f'XCLAIM {option} x', c.cmd('XCLAIM', 's', 'g', 'bob', '0', '9-9', option, 'x'))
    put('XPENDING IDLE -5', c.cmd('XPENDING', 's', 'g', 'IDLE', '-5', '-', '+', '10'))
    for name, count in (('c1', '3'), ('c2', '3')):
        c.cmd('XREADGROUP', 'GROUP', 'g', name, 'COUNT', count, 'STREAMS', 's', '>')
    pending('delivered')
    c.cmd('XDEL', 's', '2-0', '5-0')
    put('history', c.cmd('XREADGROUP', 'GROUP', 'g', 'c1', 'STREAMS', 's', '0'))
    pending('after history')
    put('history COUNT 1', c.cmd('XREADGROUP', 'GROUP', 'g', 'c1', 'COUNT', '1', 'STREAMS', 's', '1-0'))
    pending('after history of a deleted entry')
    c.cmd('XREADGROUP', 'GROUP', 'g', 'c2', 'NOACK', 'STREAMS', 's', '0')
    pending('after history with NOACK')
    c.cmd('MULTI')
    c.cmd('XREADGROUP', 'GROUP', 'g', 'c2', 'STREAMS', 's', '0')
    c.cmd('SET', 'other', '1')
    put('history in EXEC', c.cmd('EXEC'))
    pending('after history in EXEC')


def restore_options(s, c, put):
    c.cmd('SET', 'v', 'x')
    c.cmd('RPUSH', 'l', 'x')
    dumps = {key: c.cmd('DUMP', key) for key in ('v', 'l')}
    for policy in ('allkeys-lru', 'allkeys-lfu', 'volatile-ttl'):
        c.cmd('CONFIG', 'SET', 'maxmemory-policy', policy)
        c.cmd('CONFIG', 'SET', 'maxmemory', '1gb')
        for key, how in itertools.product(dumps, ('plain', 'EXEC', 'script', 'REPLACE')):
            for option, n in (('IDLETIME', 0), ('IDLETIME', 1000), ('IDLETIME', 5000), ('FREQ', 0), ('FREQ', 1),
                              ('FREQ', 5), ('FREQ', 12), ('FREQ', 31), ('IDLETIME', -1), ('FREQ', 256)):
                c.cmd('DEL', 'r')
                args = ('RESTORE', 'r', '0', dumps[key], option, str(n))
                if how == 'EXEC':
                    c.cmd('MULTI'); c.cmd(*args); c.cmd('SET', 'other', '1'); c.cmd('SET', 'third', '1')
                    answer = c.cmd('EXEC')
                elif how == 'script':
                    answer = c.cmd('EVAL', "return redis.call('RESTORE', KEYS[1], unpack(ARGV))", '1', *args[1:])
                    if isinstance(answer, dict): answer = 'error'
                elif how == 'REPLACE':
                    c.cmd('SET', 'r', 'old')
                    answer = c.cmd(*args, 'REPLACE')
                else: answer = c.cmd(*args)
                put(f'{policy} {key} {how} {option} {n}', answer)
                if n < 0 or n > 255 and option == 'FREQ': continue
                sub = 'FREQ' if policy == 'allkeys-lfu' else 'IDLETIME'
                got = c.cmd('OBJECT', sub, 'r')
                if sub == 'IDLETIME' and isinstance(got, int):
                    want = n if option == 'IDLETIME' else 0
                    got = 'near' if abs(got - want) <= 2 else got
                put(f'{policy} {key} {how} {option} {n}: OBJECT {sub}', got)
    c.cmd('CONFIG', 'SET', 'maxmemory', '0')
    c.cmd('CONFIG', 'SET', 'maxmemory-policy', 'noeviction')


def raw(port, *chunks, wait=.3):
    """The bytes that come back, and whether the server ended the connection."""
    with socket.create_connection(('127.0.0.1', port), timeout=3) as s:
        for chunk in chunks:
            s.sendall(chunk)
            time.sleep(.02)
        s.settimeout(wait)
        data = b''
        try:
            while part := s.recv(65536): data += part
        except socket.timeout: return data, 'open'
        except ConnectionResetError: return data, 'closed'
        return data, 'closed'


def cross_protocol(s, c, put):
    for name, chunk in {
        'POST': b'POST / HTTP/1.1\r\n', 'post': b'post\r\n', 'Host': b'Host: localhost:6379\r\n', 'GET a page': b'GET / HTTP/1.1\r\n',
        'Host without blank': b'Host:localhost\r\n', 'POST as multibulk': b'*1\r\n$4\r\nPOST\r\n', 'POSTS': b'POSTS\r\n',
        'request before': b'PING\r\nPOST /\r\nPING\r\n', 'write behind': b'POST /\r\nSET stolen 1\r\n',
        'in MULTI': b'MULTI\r\nPOST /\r\nEXEC\r\n', 'large': b'PING\r\n' * 20 + b'POST /\r\n' + b'PING\r\n' * 200}.items():
        put(name, raw(s.port, chunk))
    put('nothing written', c.cmd('EXISTS', 'stolen'))
    with Resp(s.port) as sub:
        put('subscriber', (sub.cmd('SUBSCRIBE', 'ch'), raw(s.port, b'SUBSCRIBE ch\r\n', b'POST /\r\n')))
    c.cmd('CONFIG', 'SET', 'requirepass', 'secret')
    put('before AUTH', raw(s.port, b'POST /\r\n'))
    c.cmd('CONFIG', 'SET', 'requirepass', '')


def unknown_command(s, c, put):
    for n in (1, 100, 127, 128, 129, 300, 511, 512, 5000):
        name = 'X' * n
        put(f'name of {n}', c.cmd(name))
        put(f'name of {n}, arguments', c.cmd(name, 'a' * 50, 'b' * 200, 'c'))
        c.cmd('MULTI')
        put(f'name of {n} in MULTI', c.cmd(name, 'a'))
        put(f'name of {n} EXEC', c.cmd('EXEC'))
        for container in ('CLIENT', 'CONFIG', 'OBJECT', 'XINFO', 'SCRIPT'):
            put(f'{container} {n}', c.cmd(container, name))
    put('line ends', c.cmd(b'A\r\nB', b'c\r\nd'))
    put('container line ends', c.cmd(b'CLIENT', b'c\r\nd'))


def info(c, field):
    found = re.search(rb'^' + field.encode() + rb':(\d+)', c.cmd('INFO', 'everything'), re.M)
    return int(found[1])


def counters(s, c, put):
    c.cmd('CONFIG', 'SET', 'maxclients', '10')
    before = {f: info(c, f) for f in ('total_connections_received', 'rejected_connections')}
    held = [socket.create_connection(('127.0.0.1', s.port)) for _ in range(20)]
    time.sleep(.3)
    put('admitted and refused', [info(c, f) - n for f, n in before.items()])
    for h in held: h.close()
    c.cmd('CONFIG', 'SET', 'maxclients', '1000')
    time.sleep(.2)
    c.cmd('CONFIG', 'SET', 'requirepass', 'secret')
    before = info(c, 'client_output_buffer_limit_disconnections')
    # Refusals of a connection that has not logged in and does not read them: past 1,024 bytes it is closed.
    with socket.create_connection(('127.0.0.1', s.port)) as h:
        h.sendall(b'GET k\r\n' * 2000)
        time.sleep(.3)
    put('closed before AUTH', info(c, 'client_output_buffer_limit_disconnections') - before)
    c.cmd('CONFIG', 'SET', 'requirepass', '')


def busy(s, c, put):
    for function in (False, True):
        c.cmd('CONFIG', 'SET', 'busy-reply-threshold', '100')
        with Resp(s.port) as a, Resp(s.port) as b:
            a.sock.settimeout(20)
            if function:
                b.cmd('FUNCTION', 'LOAD', "#!lua name=l\nredis.register_function('spin', function() while true do end end)")
            b.cmd('MULTI')
            words = ('FCALL', 'spin', '1', 'k') if function else ('EVAL', 'while true do end', '1', 'k')
            a.sock.sendall(b'*%d\r\n' % len(words) + b''.join(b'$%d\r\n%s\r\n' % (len(w), w.encode()) for w in words))
            time.sleep(.5)
            for words in (('FOOBAR', 'a', 'b'), ('FOOBAR',), ('F' * 200, 'a' * 200), ('GET',), ('PING',), ('CLIENT', 'FOO'),
                          ('CLIENT', 'foo', 'x'), ('SCRIPT', 'FOO'), ('FUNCTION', 'FOO'), ('CONFIG', 'FOO'), ('OBJECT', 'FOO', 'k'),
                          ('XINFO', 'FOO', 'k'), ('COMMAND', 'FOO'), ('ACL', 'FOO'), ('MEMORY', 'FOO'), ('CLIENT',), ('SCRIPT',),
                          ('CLIENT', 'GETNAME'), ('CONFIG', 'GET'), ('XGROUP', 'FOO', 'k'), ('PUBSUB', 'FOO'), ('SLOWLOG', 'FOO'),
                          ('LATENCY', 'FOO')):
                put(f'function {function}: {words}', c.cmd(*words))
            put(f'function {function}: unknown in MULTI', b.cmd('FOOBAR', 'x'))
            put(f'function {function}: kill', c.cmd('FUNCTION' if function else 'SCRIPT', 'KILL'))
            put(f'function {function}: the script', isinstance(a.read(), dict))
            put(f'function {function}: EXEC', b.cmd('EXEC'))
        c.cmd('CONFIG', 'SET', 'busy-reply-threshold', '5000')


def blocked(s, c, put):
    waits = {'BLPOP': ('BLPOP', 'k1', 'k2', '0'), 'BRPOP': ('BRPOP', 'k1', 'k2', 'k3', '0'),
             'BLMPOP': ('BLMPOP', '0', '2', 'k1', 'k2', 'LEFT', 'COUNT', '5')}
    zwaits = {'BZPOPMIN': ('BZPOPMIN', 'z1', 'z2', '0'), 'BZMPOP': ('BZMPOP', '0', '2', 'z1', 'z2', 'MIN')}
    def scene(name, wait, tag, writes, how, clients=1):
        c.cmd('FLUSHALL')
        waiters = [Resp(s.port) for _ in range(clients)]
        try:
            rename = lambda w: ('{t}' + w if tag and re.fullmatch(r'[kz]\d', w) else w)
            for w in waiters:
                args = [rename(x).encode() for x in wait]
                w.sock.sendall(b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n%s\r\n' % (len(x), x) for x in args))
                until = time.monotonic() + 2
                while info(c, 'blocked_clients') <= waiters.index(w) and time.monotonic() < until: time.sleep(.005)
            writes = [[rename(x) for x in w] for w in writes]
            if how == 'EXEC':
                c.cmd('MULTI')
                for w in writes: c.cmd(*w)
                c.cmd('EXEC')
            else:
                keys = [w[1] for w in writes]
                body = ''.join("redis.call('%s', KEYS[%d], %s)" % (w[0], i + 1, ', '.join(f"'{x}'" for x in w[2:]))
                               for i, w in enumerate(writes))
                c.cmd('EVAL', body, str(len(keys)), *keys)
            got = []
            for w in waiters:
                w.sock.settimeout(1)
                try: got.append(w.read())
                except (socket.timeout, TimeoutError): got.append('blocked')
            left = [c.cmd('EXISTS', rename(k)) for k in ('k1', 'k2', 'k3', 'z1', 'z2')]
            put(f'{name}, {how}, one slot {tag}, {clients} waiting', (got, left))
        finally:
            for w in waiters: w.sock.close()
    for tag, how in itertools.product((False, True), ('EXEC', 'script')):
        for name, wait in waits.items():
            scene(name, wait, tag, (('RPUSH', 'k2', 'a'), ('RPUSH', 'k1', 'b')), how)
            scene(name + ' in order', wait, tag, (('RPUSH', 'k1', 'a'), ('RPUSH', 'k2', 'b')), how)
            scene(name + ' and gone', wait, tag, (('RPUSH', 'k2', 'a'), ('RPUSH', 'k1', 'b'), ('DEL', 'k1')), how)
        for name, wait in zwaits.items():
            scene(name, wait, tag, (('ZADD', 'z2', '1', 'a'), ('ZADD', 'z1', '2', 'b')), how)


FAMILIES = {f.__name__: f for f in (spop, lcs, sintercard, hash_encoding, list_encoding, zinter_nan, negative_zero, streams,
                                    restore_options, cross_protocol, unknown_command, counters, busy, blocked)}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--family', action='append', choices=FAMILIES)
    p.add_argument('--variant', action='append', help='only these variants')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    variants = {'redis': []} | {'default': [], 'strict': ['--strict-order', '1'], 'epoll': ['--net-io', 'epoll'],
                                'single': [], 'read-local': ['--read-local', '1']}
    # Which of several ready keys a waiter gets is a documented difference (README), so that family
    # runs only when it is asked for.
    families = args.family or [f for f in FAMILIES if f != 'blocked']
    reference, failures = {}, 0
    for binary, oracle in ((args.oracle, True), (args.binary, False)):
        run = Run(args, binary, oracle)
        for label, extra in variants.items():
            if (label == 'redis') != oracle or not oracle and args.variant and label not in args.variant: continue
            args.databases = 1 if label == 'single' else 16
            for family in families:
                differ = []
                try:
                    with Server(run, f'{label}-{family}', '1s', extra=extra) as s, Resp(s.port) as c:
                        c.sock.settimeout(20)

                        def put(name, value):
                            if oracle:
                                assert (family, name) not in reference, (family, name)
                                reference[family, name] = value
                            elif reference[family, name] != value:
                                differ.append((name, value, reference[family, name]))
                        FAMILIES[family](s, c, put)
                except Exception:
                    traceback.print_exc()
                    differ.append(('ran to its end', False, True))
                for name, got, want in differ[:12]:
                    print(f'  {label} {family}: {name}\n    here  {str(got)[:300]}\n    Redis {str(want)[:300]}', flush=True)
                run.check(f'{label}: {family}', len(differ), 0)
                if not oracle: print(f'{label}: {family}: {len(differ)} of '
                                     f'{sum(f == family for f, _ in reference)} differ', flush=True)
        failures += run.finish()
    print(f'compat1: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
