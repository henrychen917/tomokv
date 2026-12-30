#!/usr/bin/env python3
"""Reads that can pause (docs/design/long-reads.md) against the Redis 7.4 oracle, byte for byte.

usage: v13_pause_diff.py TOMO_PORT REDIS_PORT FAMILY [busy]     FAMILY: list set zset multi rest

Every query goes to both servers, once by itself and, with `busy`, once more in pipelines while other
connections run short commands on the same workers. The bytes must be equal; what has the order of a hash
table is compared sorted. The last line counts the replies, the differences, the commands that paused and
the versions that are left (INFO long_yield_*): a run in which nothing paused proves nothing.
Both servers are flushed. Start them first; this script starts nothing.

PDIFF_SIZES=10,700,20000  sizes of the objects (default: every edge from 0 to 100,000)
PDIFF_KINDS=small         kinds of elements (small int dup wide huge empty)
PDIFF_UNITS=1             the same queries inside MULTI/EXEC, too: an atomic unit answers the same and never pauses
PDIFF_TLS=PORT            that port of the TomoKV server speaks TLS
"""
import os, socket, sys, threading, time, random


def enc(*args):
    out = [b'*%d\r\n' % len(args)]
    for a in args:
        if not isinstance(a, bytes):
            a = str(a).encode()
        out.append(b'$%d\r\n%s\r\n' % (len(a), a))
    return b''.join(out)


class Conn:

    def __init__(self, port):
        self.s = socket.create_connection(('127.0.0.1', port))
        self.s.settimeout(120)
        self.buf = b''
        self.pos = 0
        if str(port) == os.environ.get('PDIFF_TLS'):
            import ssl
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            ctx.check_hostname = False
            ctx.verify_mode = ssl.CERT_NONE
            self.s = ctx.wrap_socket(self.s)

    def _need(self, n):
        while len(self.buf) - self.pos < n:
            d = self.s.recv(1 << 20)
            if not d:
                raise EOFError
            self.buf += d

    def _line(self):
        while True:
            i = self.buf.find(b'\r\n', self.pos)
            if i >= 0:
                line = self.buf[self.pos:i]
                self.pos = i + 2
                return line
            d = self.s.recv(1 << 20)
            if not d:
                raise EOFError
            self.buf += d

    def _skip(self):
        line = self._line()
        t = line[:1]
        if t in b'+-:_,#(':
            return
        if t in b'$=!':
            n = int(line[1:])
            if n >= 0:
                self._need(n + 2)
                self.pos += n + 2
            return
        if t in b'*~>':
            n = int(line[1:])
            for _ in range(max(n, 0)):
                self._skip()
            return
        if t == b'%':
            for _ in range(2 * int(line[1:])):
                self._skip()
            return
        raise ValueError('bad reply %r' % line[:40])

    def raw(self):
        """One complete reply as the bytes on the wire."""
        start = self.pos
        self._skip()
        out = self.buf[start:self.pos]
        if self.pos > 1 << 20:
            self.buf = self.buf[self.pos:]
            self.pos = 0
        return out

    def cmd(self, *args):
        self.s.sendall(enc(*args))
        return self.raw()

    def pipe(self, cmds):
        self.s.sendall(b''.join((enc(*c) for c in cmds)))
        return [self.raw() for _ in cmds]


def info(c, field):
    for line in c.cmd('INFO').split(b'\r\n'):
        if line.startswith(field.encode() + b':'):
            return int(line.split(b':')[1])
    raise AssertionError('missing INFO counter ' + field)


def canon_set(raw):
    """A set reply as (header kind, sorted members): the order of a hash table is not part of the contract."""
    if raw[:1] not in b'*~':
        return raw
    parts = raw.split(b'\r\n')
    n = int(parts[0][1:])
    rows = []
    i = 1
    for _ in range(n):
        ln = int(parts[i][1:])
        rows.append(parts[i + 1])
        i += 2
    return (raw[:1], n, sorted(rows))


def split_array(raw):
    """The replies inside one array reply, each as its bytes."""
    c = Conn.__new__(Conn)
    c.buf = raw
    c.pos = 0
    line = c._line()
    out = []
    if line[:1] != b'*':
        return None
    for _ in range(int(line[1:])):
        start = c.pos
        c._skip()
        out.append(raw[start:c.pos])
    return out


class Check:

    def __init__(self, tomo, redis, busy):
        self.t, self.r, self.busy = (Conn(tomo), Conn(redis), busy)
        self.units = bool(os.environ.get('PDIFF_UNITS'))
        self.tomo_port = tomo
        self.n = self.bad = 0
        self.stat = Conn(tomo)

    def both(self, *args):
        a, b = (self.t.cmd(*args), self.r.cmd(*args))
        return (a, b)

    def load(self, cmds):
        for i in range(0, len(cmds), 500):
            a = self.t.pipe(cmds[i:i + 500])
            b = self.r.pipe(cmds[i:i + 500])
            if a != b:
                raise SystemExit('setup replies differ: %r %r' % (a[:2], b[:2]))

    def same(self, a, b, cmd, unordered):
        self.n += 1
        if cmd[0] in ('HGETALL', 'HKEYS', 'HVALS', 'HRANDFIELD'):
            a, b = (sorted(a.split(b'\r\n')), sorted(b.split(b'\r\n')))
        if canon_set(a) != canon_set(b) if unordered else a != b:
            self.bad += 1
            if self.bad <= 8:
                print('  DIFF %r\n    tomo  %r\n    redis %r' % (cmd[:6], a[:120], b[:120]))

    def queries(self, cmds, unordered=False):
        loose = lambda c: unordered and c[0] in ('SMEMBERS', 'SINTER', 'SUNION', 'SDIFF')
        for c in cmds:
            a, b = self.both(*c)
            self.same(a, b, c, loose(c))
        if self.units:
            for i in range(0, len(cmds), 8):
                part = cmds[i:i + 8]
                a = self.t.pipe([('MULTI',)] + part + [('EXEC',)])
                b = self.r.pipe([('MULTI',)] + part + [('EXEC',)])
                xa, xb = (split_array(a[-1]), split_array(b[-1]))
                if xa is None or xb is None or len(xa) != len(part) or (len(xb) != len(part)):
                    self.same(a[-1], b[-1], ('EXEC',) + part[0], False)
                    continue
                for one, two, c in zip(xa, xb, part):
                    self.same(one, two, c, loose(c))
        if self.busy:
            for i in range(0, len(cmds), 16):
                part = cmds[i:i + 16]
                for a, b, c in zip(self.t.pipe(part), self.r.pipe(part), part):
                    self.same(a, b, c, loose(c))

    def counters(self):
        return {k: info(self.stat, k) for k in ('long_yield_commands', 'long_yield_resumptions',
                'long_yield_slices', 'long_yield_pins')}


def busy_thread(port, stop, n=3):

    def run(seed):
        c = Conn(port)
        rnd = random.Random(seed)
        i = 0
        while not stop.is_set():
            k = 'busy:%d' % rnd.randrange(64)
            c.pipe([('SET', k, 'v%d' % i), ('GET', k), ('INCR', 'busy:ctr'), ('RPUSH', 'busy:list', i), ('LPOP',
                    'busy:list')])
            i += 1
    ts = [threading.Thread(target=run, args=(i,), daemon=True) for i in range(n)]
    for t in ts:
        t.start()
    return ts


def elem(i, kind):
    if kind == 'int':
        return str(i * 7 - 50)
    if kind == 'small':
        return 'e%d' % i
    if kind == 'dup':
        return 'd%d' % (i % 7)
    if kind == 'wide':
        return 'w%d-' % i * 40
    if kind == 'huge':
        return ('H%d' % i).ljust(9000, 'x') if i % 50 == 0 else 'h%d' % i
    return ''


def list_cases(n, kind):
    key = 'l:%s:%d' % (kind, n)
    setup = [('DEL', key)] + [('RPUSH', key) + tuple((elem(i, kind) for i in range(j, min(n,
            j + 200)))) for j in range(0, n, 200)]
    idx = sorted(set([0, 1, -1, -2, 2, n // 2, n - 1, n, n + 1, -n, -n - 1, -n + 1, 5, -5, 100, -100, 10 ** 12,
            -10 ** 12]))
    q = [('LLEN', key), ('LRANGE', key, 0, -1), ('LRANGE', key, 0, 0), ('LRANGE', key, -1, -1), ('LRANGE', key,
            1, -2), ('LRANGE', key, 5, 2), ('LRANGE', key, n // 3, n // 3 + 10), ('LRANGE', key, -100, -1),
            ('LRANGE', key, n, n + 5), ('LRANGE', key, -n - 5, 3), ('LRANGE', key, n // 2, -1), ('LRANGE', key,
            0, n // 2), ('LRANGE', key, -10 ** 12, 10 ** 12), ('LRANGE', key, 'x', 1), ('LRANGE', key, 0,
            '1.5')]
    q += [('LINDEX', key, i) for i in idx]
    needles = [elem(0, kind), elem(n // 2, kind), elem(max(n - 1, 0), kind), elem(3, kind), 'absent', '']
    for e in needles:
        q += [('LPOS', key, e), ('LPOS', key, e, 'RANK', 2), ('LPOS', key, e, 'RANK', -1), ('LPOS', key, e,
                'RANK', -2), ('LPOS', key, e, 'COUNT', 0), ('LPOS', key, e, 'COUNT', 1), ('LPOS', key, e,
                'COUNT', 3, 'RANK', -1), ('LPOS', key, e, 'COUNT', 0, 'MAXLEN', max(n // 2, 1)), ('LPOS', key,
                e, 'MAXLEN', 1), ('LPOS', key, e, 'RANK', -1, 'MAXLEN', max(n // 3, 1)), ('LPOS', key, e,
                'COUNT', 0, 'RANK', 3, 'MAXLEN', 0)]
    q += [('LPOS', key, 'a', 'RANK', 0), ('LPOS', key, 'a', 'COUNT', -1), ('LPOS', key, 'a', 'MAXLEN', -1),
            ('LPOS', key, 'a', 'RANK', 'x'), ('LPOS', key, 'a', 'COUNT'), ('LPOS', key, 'a', 'BOGUS', 1),
            ('LPOS', key, 'a', 'RANK', -9223372036854775808)]
    return (setup, q, False)


def set_cases(n, kind):
    key = 's:%s:%d' % (kind, n)
    members = [elem(i, kind) for i in range(n)]
    setup = [('DEL', key)] + [('SADD', key) + tuple(members[j:j + 200]) for j in range(0, n, 200)]
    q = [('SCARD', key), ('SISMEMBER', key, elem(0, kind)), ('SISMEMBER', key, 'absent'), ('SMEMBERS', key),
            ('SMEMBERS', key)]
    return (setup, q, True)


def zset_cases(n, kind):
    key, lex = ('z:%s:%d' % (kind, n), 'zl:%s:%d' % (kind, n))
    members = [elem(i, kind) for i in range(n)]
    setup = [('DEL', key, lex)]
    for j in range(0, n, 100):
        setup.append(('ZADD', key) + tuple((x for i in range(j, min(n,
                j + 100)) for x in ('%g' % (i // 3 * 0.25 - 10), members[i]))))
        setup.append(('ZADD', lex) + tuple((x for i in range(j, min(n, j + 100)) for x in ('0', members[i]))))
    pairs = [(0, -1), (0, 0), (-1, -1), (1, -2), (5, 2), (n // 3, n // 3 + 10), (-100, -1), (n, n + 5), (-n - 5,
            3), (n // 2, -1), (-10 ** 12, 10 ** 12)]
    q = [('ZCARD', key)]
    for a, b in pairs:
        q += [('ZRANGE', key, a, b), ('ZRANGE', key, a, b, 'WITHSCORES'), ('ZRANGE', key, a, b, 'REV'),
                ('ZREVRANGE', key, a, b), ('ZREVRANGE', key, a, b, 'WITHSCORES'), ('ZRANGE', key, a, b, 'REV',
                'WITHSCORES')]
    hi = n // 3 * 0.25
    for lo, up in [('-inf', '+inf'), ('-10', '%g' % (hi / 2 - 10)), ('(-10', '(%g' % (hi - 10)), ('0', '0'),
            ('5', '-5'), ('(1', '(1'), ('-inf', '-11'), ('1e300', '+inf'), ('%g' % (hi / 3 - 10), '+inf')]:
        q += [('ZRANGEBYSCORE', key, lo, up), ('ZRANGEBYSCORE', key, lo, up, 'WITHSCORES'), ('ZREVRANGEBYSCORE',
                key, up, lo), ('ZREVRANGEBYSCORE', key, up, lo, 'WITHSCORES'), ('ZRANGEBYSCORE', key, lo, up,
                'LIMIT', 0, -1), ('ZRANGEBYSCORE', key, lo, up, 'LIMIT', 3, 10), ('ZRANGEBYSCORE', key, lo, up,
                'WITHSCORES', 'LIMIT', max(n // 2, 1), 100000), ('ZRANGEBYSCORE', key, lo, up, 'LIMIT', n + 5,
                2), ('ZREVRANGEBYSCORE', key, up, lo, 'LIMIT', 1, -1), ('ZREVRANGEBYSCORE', key, up, lo,
                'WITHSCORES', 'LIMIT', 2, 7), ('ZRANGE', key, lo, up, 'BYSCORE'), ('ZRANGE', key, up, lo,
                'BYSCORE', 'REV', 'WITHSCORES', 'LIMIT', 1, -1), ('ZRANGE', key, lo, up, 'BYSCORE', 'LIMIT', 0,
                5, 'WITHSCORES')]
    m0, m1 = (sorted(members)[len(members) // 4], sorted(members)[len(members) * 3 // 4]) if members else ('a',
            'b')
    for lo, up in [('-', '+'), ('[' + m0, '[' + m1), ('(' + m0, '(' + m1), ('[' + m1, '[' + m0), ('-',
            '[' + m0), ('(' + m1, '+'), ('+', '-'), ('[zzzz', '+')]:
        q += [('ZRANGEBYLEX', lex, lo, up), ('ZREVRANGEBYLEX', lex, up, lo), ('ZRANGEBYLEX', lex, lo, up,
                'LIMIT', 2, 9), ('ZRANGEBYLEX', lex, lo, up, 'LIMIT', 1, -1), ('ZREVRANGEBYLEX', lex, up, lo,
                'LIMIT', max(n // 2, 1), 50), ('ZRANGE', lex, lo, up, 'BYLEX'), ('ZRANGE', lex, up, lo, 'BYLEX',
                'REV', 'LIMIT', 0, -1)]
    q += [('ZRANGE', key, 'a', 1), ('ZRANGEBYSCORE', key, 'x', 1), ('ZRANGEBYLEX', lex, 'a', 'b'), ('ZRANGE',
            lex, '-', '+', 'BYLEX', 'WITHSCORES'), ('ZRANGE', key, 0, -1, 'LIMIT', 0, 1), ('ZRANGEBYSCORE', key,
            0, 1, 'LIMIT', -1, 5), ('ZRANGEBYSCORE', key, 0, 1, 'LIMIT', 0), ('ZRANGE', key, 0, -1, 'BYSCORE',
            'BYLEX'), ('ZRANGE', key, '(1', '(2', 'BYSCORE', 'LIMIT', 0, 0)]
    return (setup, q, False)


def chunks(verb, key, rows, per=200):
    return [(verb, key) + tuple((x for r in rows[j:j + per] for x in r)) for j in range(0, len(rows), per)]


def multi_cases(n, kind):
    """Set and sorted-set algebra, SORT, LCS: keys on several owners."""
    k = lambda x: 'm:%s:%d:%s' % (kind, n, x)
    e = lambda i: elem(i, kind)
    setup = [('DEL',) + tuple((k(x) for x in ('s1', 's2', 's3', 'z1', 'z2', 'z3', 'z4', 'l', 'num', 'a', 'b', 'w')))]
    setup += chunks('SADD', k('s1'), [(e(i),) for i in range(n)]) + chunks('SADD', k('s2'), [(e(i + n // 3),) for i in range(n)]) + chunks('SADD',
            k('s3'), [(e(i * 2),) for i in range(n // 2)])
    setup += chunks('ZADD', k('z1'), [('%g' % (i % 97 * 0.5 - 7), e(i)) for i in range(n)],
            100) + chunks('ZADD', k('z2'), [('%g' % -(i % 13), e(i + n // 2)) for i in range(n)], 100)
    # Infinite scores: with a weight of zero, or of both signs, they make a NaN, and where it goes is a rule.
    score = lambda i: 'inf' if i % 5 == 0 else '-inf' if i % 5 == 1 else i % 7 - 3
    setup += chunks('ZADD', k('z3'), [(score(i), e(i)) for i in range(n)], 100)
    setup += chunks('ZADD', k('z4'), [(score(i * 3 + 1), e(i + n // 4)) for i in range(n)], 100)
    setup += chunks('RPUSH', k('l'), [(e(i * 7919 % max(n, 1)),) for i in range(n)]) + chunks('RPUSH', k('num'),
            [('%g' % (i * 7919 % max(n, 1) * 0.25 - 11),) for i in range(n)])
    m = min(n, 1500)
    setup += [('SET', k('a'), ''.join((chr(97 + i * i % 7) for i in range(m)))), ('SET', k('b'),
            ''.join((chr(97 + i * 3 % 5) for i in range(m))))]
    s1, s2, s3, z1, z2, no = (k('s1'), k('s2'), k('s3'), k('z1'), k('z2'), k('none'))
    q = []
    for v in ('SINTER', 'SUNION', 'SDIFF'):
        q += [(v, s1), (v, s1, s2), (v, s2, s1, s3), (v, s1, s1), (v, s1, no), (v, no, s1), (v, no), (v, s1,
                z1), (v, z1, s1)]
    for a in ((s1, s2), (s1, s2, s3), (s1,), (s1, no)):
        q += [('SINTERCARD', len(a)) + a, ('SINTERCARD', len(a)) + a + ('LIMIT', 5), ('SINTERCARD',
                len(a)) + a + ('LIMIT', 0), ('SINTERCARD', len(a)) + a + ('LIMIT', 10 ** 9),
                ('SINTERCARD', len(a)) + a + ('LIMIT', 10 ** 9, 'LIMIT', 3), ('SINTERCARD', len(a)) + a + ('LIMIT', 3, 'LIMIT', 0)]
    for v in ('ZUNION', 'ZINTER', 'ZDIFF'):
        for a in ((z1, z2), (z2, z1), (z1, z2, s1), (s1, s2), (z1,), (z1, no), (no, z1), (z1, z1)):
            q += [(v, len(a)) + a, (v, len(a)) + a + ('WITHSCORES',)]
            if v != 'ZDIFF':
                q += [(v, len(a)) + a + ('AGGREGATE', g, 'WITHSCORES') for g in ('MIN', 'MAX', 'SUM')] + [(v,
                        len(a)) + a + ('WEIGHTS',) + tuple([2, -1.5, 0][:len(a)]) + ('WITHSCORES',)]
        q += [(v, 2, z1, k('l')), (v, 2, k('l'), z1)]
    for v in ('ZUNION', 'ZINTER'):
        for a in ((k('z3'), k('z4')), (k('z4'), k('z3')), (k('z3'), z1, k('z4'))):
            for w in ((0, 1, 1), (1, 0, 0), (0, 0, 2), (2, -1, 0)):
                q += [(v, len(a)) + a + ('WEIGHTS',) + w[:len(a)] + ('AGGREGATE', g, 'WITHSCORES') for g in ('SUM', 'MIN', 'MAX')]
    q += [('ZINTERCARD', 2, z1, z2), ('ZINTERCARD', 2, z1, z2, 'LIMIT', 3), ('ZINTERCARD', 3, z1, z2, s1),
            ('ZINTERCARD', 1, z1, 'LIMIT', 7), ('ZINTERCARD', 2, z1, z2, 'LIMIT', 10 ** 9, 'LIMIT', 3)]
    for v in ('SORT', 'SORT_RO'):
        q += [(v, k('num')), (v, k('num'), 'DESC'), (v, k('num'), 'LIMIT', 3, 10), (v, k('num'), 'DESC',
                'LIMIT', max(n // 2, 1), 100000), (v, k('l'), 'ALPHA'), (v, k('l'), 'ALPHA', 'DESC', 'LIMIT', 0,
                50), (v, k('l'), 'BY', 'nosort'), (v, k('l'), 'BY', 'nosort', 'GET', '#', 'GET', '#'), (v,
                k('l')), (v, z1, 'ALPHA'), (v, z1, 'BY', 'nosort', 'DESC'), (v, no), (v, k('a')), (v, k('num'),
                'GET', 'nokey_*', 'GET', '#'), (v, k('num'), 'LIMIT', -5, 7)]
    q += [('LCS', k('a'), k('b')), ('LCS', k('a'), k('b'), 'LEN'), ('LCS', k('a'), k('b'), 'IDX'), ('LCS',
            k('a'), k('b'), 'IDX', 'MINMATCHLEN', 4, 'WITHMATCHLEN'), ('LCS', k('a'), no), ('LCS', k('a'), s1),
            ('LCS', k('a'), k('b'), 'LEN', 'IDX'), ('LCS', k('a'), k('b'), 'IDX', 'MINMATCHLEN', 'x'), ('LCS', k('a'), k('b'), 'NOPE')]
    return (setup, q, True)


def rest_cases(n, kind):
    """One key: hashes, strings, streams, geo."""
    k = lambda x: 'r:%s:%d:%s' % (kind, n, x)
    e = lambda i: elem(i, kind)
    rnd = random.Random(n)
    setup = [('DEL',) + tuple((k(x) for x in ('h', 'b', 'zero', 'x', 'g')))]
    setup += chunks('HSET', k('h'), [('f%d' % i, e(i)) for i in range(n)], 100)
    setup += [('XADD', k('x'), '%d-%d' % (1 + i // 7, i % 7), 'f', e(i), 'g' if i % 11 else 'rare',
            i) for i in range(min(n, 30000))]
    setup += [('XDEL', k('x')) + tuple(('%d-%d' % (1 + i // 7, i % 7) for i in range(j, min(n, j + 50),
            5))) for j in range(0, min(n, 5000), 500) if j < n]
    setup += chunks('GEOADD', k('g'), [('%.6f' % rnd.uniform(-179, 179), '%.6f' % rnd.uniform(-84, 84),
            'g%d' % i) for i in range(n)], 100)
    text = b''.join((bytes([i * 37 % 251]) for i in range(min(n, 100000))))
    setup += [('SET', k('b'), text), ('SET', k('zero'), bytes(n) + b'\x10'), ('SET', k('ones'), b'\xff' * n)]
    q = [('HGETALL', k('h')), ('HKEYS', k('h')), ('HVALS', k('h')), ('HLEN', k('h')), ('HRANDFIELD', k('h'),
            10 ** 9), ('HRANDFIELD', k('h'), 10 ** 9, 'WITHVALUES'), ('HRANDFIELD', k('h'), 0)]
    for key in (k('b'), k('zero'), k('ones'), k('none')):
        for bit in (0, 1):
            q += [('BITPOS', key, bit), ('BITPOS', key, bit, 2), ('BITPOS', key, bit, -3), ('BITPOS', key, bit,
                    1, -2), ('BITPOS', key, bit, 5, -9, 'BIT'), ('BITPOS', key, bit, 3, n // 2, 'BYTE'),
                    ('BITPOS', key, bit, n, 1), ('BITPOS', key, bit, 9, 8 * n, 'BIT')]
        q += [('BITCOUNT', key), ('BITCOUNT', key, 1, -2), ('GETRANGE', key, 0, -1), ('GETRANGE', key, 3,
                n // 2), ('GETRANGE', key, -10, -1), ('SUBSTR', key, n, 5), ('GETRANGE', key, 5, 10 ** 9)]
    x = k('x')
    for a, b in (('-', '+'), ('3', '+'), ('-', '5-2'), ('(2-1', '(9'), ('5', '3'), ('%d' % (n // 14), '+'),
            ('-', '%d' % (n // 14))):
        q += [('XRANGE', x, a, b), ('XREVRANGE', x, b, a), ('XRANGE', x, a, b, 'COUNT', 3), ('XREVRANGE', x, b,
                a, 'COUNT', max(n // 2, 1)), ('XRANGE', x, a, b, 'COUNT', 0)]
    g = k('g')
    for shape in (('BYRADIUS', 100, 'km'), ('BYRADIUS', 3000, 'km'), ('BYRADIUS', 25000, 'km'), ('BYBOX', 4000,
            2000, 'km'), ('BYBOX', 50000, 50000, 'km')):
        for tail in (('ASC',), ('DESC', 'WITHDIST'), ('ASC', 'WITHCOORD', 'WITHHASH', 'WITHDIST'), ('COUNT', 7),
                ('COUNT', max(n // 3, 1), 'DESC')):
            q += [('GEOSEARCH', g, 'FROMLONLAT', 15, 37) + shape + tail, ('GEOSEARCH', g, 'FROMMEMBER',
                    'g0') + shape + tail]
    q += [('GEORADIUS', g, 15, 37, 5000, 'km', 'ASC'), ('GEORADIUS_RO', g, 15, 37, 5000, 'km', 'WITHDIST',
            'DESC'), ('GEORADIUSBYMEMBER', g, 'g0', 5000, 'km', 'ASC'), ('GEORADIUSBYMEMBER_RO', g, 'g0', 5000,
            'km', 'COUNT', 9), ('GEOSEARCH', g, 'FROMMEMBER', 'nobody', 'BYRADIUS', 5, 'km'), ('GEOSEARCH', g,
            'FROMLONLAT', 1, 2, 'BYRADIUS', -5, 'km'), ('GEOSEARCH', k('h'), 'FROMLONLAT', 1, 2, 'BYRADIUS', 5,
            'km')]
    return (setup, q, True)
FAMILIES = {'multi': (multi_cases, ['small', 'int', 'wide']), 'rest': (rest_cases, ['small', 'wide']),
        'list': (list_cases, ['small', 'int', 'dup', 'wide', 'huge', 'empty']), 'set': (set_cases, ['small',
        'int', 'wide', 'dup']), 'zset': (zset_cases, ['small', 'int', 'wide', 'dup'])}


def main():
    tomo, redis, family = (int(sys.argv[1]), int(sys.argv[2]), sys.argv[3])
    busy = 'busy' in sys.argv[4:]
    sizes = [0, 1, 2, 3, 15, 16, 17, 63, 64, 65, 127, 128, 129, 255, 256, 257, 511, 512, 513, 1000, 1023, 1024,
            1025, 2047, 2048, 2049, 4095, 4096, 4097, 20000, 100000]
    if os.environ.get('PDIFF_SIZES'):
        sizes = [int(x) for x in os.environ['PDIFF_SIZES'].split(',')]
    cases, kinds = FAMILIES[family]
    if os.environ.get('PDIFF_KINDS'):
        kinds = os.environ['PDIFF_KINDS'].split(',')
    ck = Check(tomo, redis, busy)
    stop = threading.Event()
    for c in (ck.t, ck.r):
        c.cmd('FLUSHALL')
    if busy:
        busy_thread(tomo, stop)
    total = ck.counters()
    for proto in (2, 3):
        for c in (ck.t, ck.r):
            c.cmd('HELLO', proto)
        for kind in kinds:
            before = ck.counters()
            n0, bad0 = (ck.n, ck.bad)
            for n in sizes:
                if n > 20000 and kind in ('wide', 'huge') and (proto == 3):
                    continue
                setup, q, unordered = cases(n, kind)
                ck.load(setup)
                ck.queries(q, unordered)
                ck.queries([('SET', 'wrongtype', 'x')] + [(c[0], 'wrongtype') + tuple(c[2:]) for c in q[:4]])
            after = ck.counters()
            print('%s resp%d %-6s %s: %d replies compared, %d differ; paused commands +%d, resumed slices +%d, pins now %d' % (family,
                    proto, kind, 'busy' if busy else 'idle', ck.n - n0, ck.bad - bad0,
                    after['long_yield_commands'] - before['long_yield_commands'],
                    after['long_yield_resumptions'] - before['long_yield_resumptions'],
                    after['long_yield_pins']))
    stop.set()
    time.sleep(0.2)
    end = ck.counters()
    print('TOTAL %s %s: %d replies compared, %d differ; paused commands %d, resumed slices %d, pins left %d' % (family,
            'busy' if busy else 'idle', ck.n, ck.bad, end['long_yield_commands'] - total['long_yield_commands'],
            end['long_yield_resumptions'] - total['long_yield_resumptions'], end['long_yield_pins']))
    sys.exit(1 if ck.bad else 0)


if __name__ == '__main__':
    main()
