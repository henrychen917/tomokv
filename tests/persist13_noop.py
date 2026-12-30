#!/usr/bin/env python3
"""The log hears of what has changed, and of nothing else (PERSIST.10).

A record holds the whole value of a key. Every command that is able to write logged one, whether it had
changed anything or not: SADD of a member that is there logged a set of 20,000 members, 220 KB; so did
errors, a refused EXPIRE, GETEX without an option and every PFCOUNT. Under `appendfsync always` each took
a sync as well.

  silent   commands that change nothing add no byte to the log, and need no sync under always. With one shard
           too, where a command over several keys takes another way.
  fuzz     random commands of all kinds, in and out of MULTI and scripts, among them many that change
           nothing, or only a part, or that fail. After kill -9 the log gives back the state of the
           moment before, key by key. This is what a missing record would break."""
import argparse
from pathlib import Path
import random
import signal
import sys
import traceback

import _lib
from persist13_lib import LEGS, Run, Server, clean


def log_size(c):
    """With all that this connection has written: WAITAOF knows, and no pause does."""
    assert c.cmd('WAITAOF', 1, 0, 20000)[0] == 1
    return int(_lib.info(c, 'persistence')['aof_current_size'])


SETUP = [
    ('SADD', 'set', *('m%d' % i for i in range(2000))), ('HSET', 'hash', *(x for i in range(2000) for x in ('f%d' % i, 'v'))),
    ('RPUSH', 'list', *('e%d' % i for i in range(2000))), ('ZADD', 'zset', *(x for i in range(2000) for x in (i, 'z%d' % i))),
    ('SET', 'string', 'x' * 50000), ('SET', 'small', 'v'), ('SET', 'number', '5'), ('SET', 'ttl', 'v', 'EX', '100000'),
    ('PFADD', 'hll', *('h%d' % i for i in range(3000))), ('PFCOUNT', 'hll'),
    ('XADD', 'stream', '1-1', 'a', 'b'), ('XADD', 'stream', '2-1', 'a', 'b'), ('XGROUP', 'CREATE', 'stream', 'g', '0'),
    ('XGROUP', 'CREATECONSUMER', 'stream', 'g', 'c'), ('XREADGROUP', 'GROUP', 'g', 'c', 'STREAMS', 'stream', '>'),
    ('GEOADD', 'geo', '13', '38', 'palermo'), ('HSET', 'hashttl', 'f', 'v'),
]
SILENT = [
    'SADD set m1', 'SREM set nosuch', 'SADD string x', 'SPOP nosuch', 'SREM nosuch x', 'SMOVE set other nosuch',
    'HSETNX hash f1 x', 'HDEL hash nosuch', 'HDEL nosuch f', 'HINCRBY hash f1 1', 'HINCRBYFLOAT hash f1 1', 'HSET string f v',
    'HPERSIST hashttl FIELDS 1 f', 'HEXPIRE hashttl 100 XX FIELDS 1 f', 'HEXPIRE nosuch 100 FIELDS 1 f',
    'LPUSHX nosuch x', 'RPUSHX nosuch x', 'LPOP nosuch', 'RPOP nosuch', 'LREM list 0 nosuch', 'LSET list 99999 x', 'LSET nosuch 0 x',
    'LINSERT list BEFORE nosuch x', 'LPUSH set x', 'LTRIM nosuch 0 1', 'LMOVE nosuch list LEFT RIGHT', 'LPOP list 0',
    'ZADD zset 1 z1', 'ZADD zset NX 5 z1', 'ZADD zset GT 0 z1', 'ZADD zset XX 5 nosuch', 'ZREM zset nosuch', 'ZREM nosuch x',
    'ZINCRBY set 1 x', 'ZREMRANGEBYSCORE zset 5000 6000', 'ZREMRANGEBYRANK zset 5000 6000', 'ZPOPMIN nosuch', 'ZPOPMAX nosuch',
    'GEOADD geo NX 1 1 palermo', 'SETNX string y', 'SET string y NX', 'SET nosuch y XX', 'SET set y NX GET', 'INCR string', 'DECRBY string 1',
    'INCRBYFLOAT string 1', 'INCR set', 'GETSET set x', 'GETDEL nosuch', 'GETDEL set', 'GETEX string', 'GETEX nosuch EX 10', 'GETEX small PERSIST',
    'SETRANGE nosuch 0 ', 'SETBIT string 1 1', 'BITFIELD string GET u8 0', 'APPEND set x',
    'EXPIRE string 100 GT', 'EXPIRE string 100 XX', 'EXPIRE ttl 1 GT', 'EXPIRE ttl 1 NX', 'EXPIRE nosuch 10', 'PERSIST string', 'PERSIST nosuch',
    'DEL nosuch', 'UNLINK nosuch', 'DEL nosuch nosuch', 'RENAME nosuch x', 'RENAMENX small string', 'COPY string small', 'MSETNX string a small b',
    'PFADD hll h1', 'PFCOUNT hll', 'PFADD string x',
    'XADD nosuch NOMKSTREAM * a b', 'XADD stream 1-1 a b', 'XDEL stream 9-9', 'XTRIM stream MAXLEN 100', 'XACK stream g 9-9', 'XACK nosuch g 1-1',
    'XREADGROUP GROUP g c STREAMS stream >', 'XCLAIM stream g c 99999999 1-1',
    'XAUTOCLAIM stream g c 99999999 0', 'XGROUP CREATE stream g 0', 'XGROUP DESTROY stream nosuch', 'XGROUP CREATECONSUMER stream g c',
    'XGROUP DELCONSUMER stream g nosuch', 'XSETID nosuch 5-5', 'RESTORE string 0 junk', 'TOUCH set',
    'SDIFFSTORE nosuch no1 no2', 'SINTERSTORE nosuch set no2', 'SUNIONSTORE nosuch no1 no2', 'ZUNIONSTORE nosuch 2 no1 no2', 'ZINTERSTORE nosuch 2 zset no2',
    'ZDIFFSTORE nosuch 2 no1 no2', 'ZRANGESTORE nosuch no1 0 5', 'ZRANGESTORE nosuch zset 5000 6000', 'BITOP AND nosuch no1 no2', 'SORT no1 STORE nosuch',
    'GEOSEARCHSTORE nosuch no1 FROMLONLAT 1 1 BYRADIUS 5 km', 'GEOSEARCHSTORE nosuch geo FROMLONLAT 1 1 BYRADIUS 5 km', 'GEORADIUS no1 1 1 5 km STORE nosuch',
    'COPY no1 no2', 'LMPOP 2 no1 no2 LEFT', 'ZMPOP 2 no1 no2 MIN', 'RENAME no1 no2', 'SMOVE no1 no2 x', 'LMOVE no1 no2 LEFT LEFT', 'RPOPLPUSH no1 no2',
]


def silent(run, leg, extra, policy):
    label = '%s-silent-%s' % (leg, policy)
    with Server(run, label, ['--appendonly', 'yes', '--appendfsync', policy, '--auto-aof-rewrite-percentage', '0'] + extra) as server:
        c = server.conn(60)
        for command in SETUP: assert not isinstance(c.cmd(*command), _lib.RespError), command
        before = log_size(c)
        syncs = lambda: int(_lib.info(c, 'persistence').get('aof_fsyncs', 0))
        assert c.cmd('SADD', 'set', 'one more') == 1
        whole = log_size(c) - before
        run.check(label + ': a real change logs the whole value', whole, lambda n: n > 15000)
        loud = []
        scripts = [('EVAL', "return redis.call('GET', KEYS[1])", '1', 'string'),
                   ('EVAL', "return redis.call('SCARD', KEYS[1])", '1', 'set'), ('EVAL', 'return 1', '1', 'string')]
        begin, first = log_size(c), syncs()
        commands = [tuple(line.split(' ')) for line in SILENT] + scripts
        for command in commands:
            for _ in range(2): c.cmd(*command)
        if log_size(c) != begin:
            for command in commands:
                at = log_size(c)
                reply = c.cmd(*command)
                grown = log_size(c) - at
                if grown: loud.append((' '.join(command)[:60], grown, repr(reply)[:40]))
        run.check(label + ': %d commands that change nothing add nothing to the log' % len(commands), loud, [])
        run.check(label + ': and have no sync of their own', syncs() - first, lambda n: n <= 1)
        c.close()
        run.check(label + ': clean stop', server.stop(), 0)


def state(c):
    """{(db, key): what a client can see of it}."""
    out = {}
    for db in (0, 1):
        if isinstance(c.cmd('SELECT', db), _lib.RespError): break
        for key in c.cmd('KEYS', '*'):
            kind = c.cmd('TYPE', key)
            if kind == b'string':
                value = c.cmd('GET', key)
                # A HyperLogLog keeps its last count in the header. That is no data: PFCOUNT makes it anew.
                if value[:4] == b'HYLL': value = value[:8] + value[16:]
            elif kind == b'set': value = sorted(c.cmd('SMEMBERS', key))
            elif kind == b'list': value = c.cmd('LRANGE', key, 0, -1)
            elif kind == b'zset': value = c.cmd('ZRANGE', key, 0, -1, 'WITHSCORES')
            elif kind == b'hash':
                flat = c.cmd('HGETALL', key)
                fields = sorted(zip(flat[::2], flat[1::2]))
                value = fields, c.cmd('HPEXPIRETIME', key, 'FIELDS', len(fields), *(f for f, _ in fields)) if fields else []
            else:
                value = strip(c.cmd('XINFO', 'STREAM', key, 'FULL', 'COUNT', 0))
            out[db, key] = kind, value, c.cmd('PEXPIRETIME', key)
    c.cmd('SELECT', 0)
    return out


def strip(value):
    """Without when a consumer was last seen: reading that nobody answers is no change."""
    if not isinstance(value, list): return value
    out, skip = [], False
    for i, item in enumerate(value):
        if skip: skip = False
        elif item in (b'seen-time', b'active-time', b'radix-tree-keys', b'radix-tree-nodes'): skip = True
        else: out.append(strip(item))
    return out


class Commands:
    def __init__(self, seed, databases, strict=False):
        self.r = random.Random(seed)
        self.databases, self.strict = databases, strict
        self.id = 0

    def key(self, kind=None):
        # Mostly a key of the right type, sometimes of any other, sometimes one that is not there.
        kind = kind or self.r.choice('shlzSx')
        if self.r.random() < .06: kind = self.r.choice('shlzSxp')
        return '%s%d' % (kind, self.r.randrange(4))

    def member(self): return 'm%d' % self.r.randrange(8)
    def number(self): return self.r.choice([-3, -1, 0, 1, 2, 5, 100])
    def when(self): return self.r.choice([4_000_000, 5_000_000, -1])
    def condition(self): return self.r.choice([(), (), ('NX',), ('XX',), ('GT',), ('LT',)])

    def one(self):
        r, k, m, n = self.r, self.key, self.member, self.number
        self.id += r.randrange(3)
        kind = r.randrange(12)
        table = {
            0: [('SET', k('s'), m()), ('SET', k('s'), n(), 'NX'), ('SET', k('s'), m(), 'XX', 'GET'), ('SET', k('s'), m(), 'KEEPTTL'),
                ('SET', k('s'), m(), 'EX', 4_000_000), ('SETNX', k('s'), m()), ('GETSET', k('s'), n()), ('GETDEL', k('s')), ('GETEX', k('s')),
                ('GETEX', k('s'), 'EX', 4_000_000), ('GETEX', k('s'), 'PERSIST'), ('APPEND', k('s'), m()), ('APPEND', k('s'), ''),
                ('SETRANGE', k('s'), r.randrange(9), r.choice(['', 'zz'])), ('INCR', k('s')), ('DECRBY', k('s'), n()), ('INCRBYFLOAT', k('s'), n()),
                ('SETBIT', k('s'), r.randrange(40), r.randrange(2)), ('SETEX', k('s'), 4_000_000, m()), ('PSETEX', k('s'), 4_000_000_000, m()),
                ('BITFIELD', k('s'), 'SET', 'u8', 0, r.randrange(256), 'INCRBY', 'i5', 9, 1), ('BITFIELD', k('s'), 'OVERFLOW', 'FAIL', 'INCRBY', 'u2', 0, 3),
                ('BITOP', 'AND', k('s'), k('s'), k('s'))],
            1: [('HSET', k('h'), m(), n()), ('HSET', k('h'), m(), m(), m(), n()), ('HSETNX', k('h'), m(), n()), ('HDEL', k('h'), m(), m()),
                ('HINCRBY', k('h'), m(), n()), ('HINCRBYFLOAT', k('h'), m(), n()), ('HMSET', k('h'), m(), m()),
                ('HEXPIRE', k('h'), self.when(), *self.condition(), 'FIELDS', 2, m(), m()), ('HPERSIST', k('h'), 'FIELDS', 2, m(), m()),
                ('HPEXPIREAT', k('h'), 4_000_000_000_000 + r.randrange(3), 'FIELDS', 1, m())],
            2: [('LPUSH', k('l'), m(), m()), ('RPUSH', k('l'), m()), ('LPUSHX', k('l'), m()), ('RPUSHX', k('l'), m()), ('LPOP', k('l')),
                ('RPOP', k('l'), 2), ('LPOP', k('l'), 0), ('LREM', k('l'), n(), m()), ('LSET', k('l'), n(), m()), ('LTRIM', k('l'), 0, r.randrange(9)),
                ('LINSERT', k('l'), r.choice(['BEFORE', 'AFTER']), m(), m()), ('LMOVE', k('l'), k('l'), 'LEFT', 'RIGHT'), ('RPOPLPUSH', k('l'), k('l')),
                ('LMPOP', 2, k('l'), k('l'), 'LEFT', 'COUNT', 2)],
            3: [('SADD', k('S'), m(), m()), ('SREM', k('S'), m(), m()), ('SPOP', k('S')), ('SMOVE', k('S'), k('S'), m()), ('SPOP', k('S'), 2),
                ('SINTERSTORE', k('S'), k('S'), k('S')), ('SUNIONSTORE', k('S'), k('S'), k('S')), ('SDIFFSTORE', k('S'), k('S'), k('S'))],
            4: [('ZADD', k('z'), n(), m()), ('ZADD', k('z'), *self.condition()[:1], n(), m()), ('ZADD', k('z'), 'CH', n(), m(), n(), m()),
                ('ZADD', k('z'), 'INCR', n(), m()), ('ZINCRBY', k('z'), n(), m()), ('ZREM', k('z'), m()), ('ZPOPMIN', k('z')), ('ZPOPMAX', k('z'), 2),
                ('ZREMRANGEBYSCORE', k('z'), n(), n()), ('ZREMRANGEBYRANK', k('z'), n(), n()), ('ZREMRANGEBYLEX', k('z'), '[m1', '[m3'),
                ('ZUNIONSTORE', k('z'), 2, k('z'), k('z')), ('ZINTERSTORE', k('z'), 2, k('z'), k('S')), ('ZRANGESTORE', k('z'), k('z'), 0, 2),
                ('ZDIFFSTORE', k('z'), 2, k('z'), k('z')), ('ZMPOP', 2, k('z'), k('z'), 'MIN'), ('GEOADD', k('z'), 13, 38, m()),
                ('GEOSEARCHSTORE', k('z'), k('z'), 'FROMLONLAT', 13, 38, 'BYRADIUS', 100, 'km')],
            5: [('XADD', k('x'), '*', 'a', m()), ('XADD', k('x'), 'NOMKSTREAM', '*', 'a', m()), ('XADD', k('x'), '%d-1' % self.id, 'a', m()),
                ('XADD', k('x'), 'MAXLEN', r.randrange(6), '*', 'a', 'b'), ('XDEL', k('x'), '%d-1' % r.randrange(1, 90)), ('XTRIM', k('x'), 'MAXLEN', r.randrange(8)),
                ('XGROUP', 'CREATE', k('x'), r.choice('gh'), r.choice('0$'), *r.choice([(), ('MKSTREAM',)])), ('XGROUP', 'DESTROY', k('x'), 'h'),
                ('XGROUP', 'CREATECONSUMER', k('x'), r.choice('gh'), m()), ('XGROUP', 'DELCONSUMER', k('x'), r.choice('gh'), m()),
                ('XGROUP', 'SETID', k('x'), r.choice('gh'), r.choice('0$')), ('XSETID', k('x'), '%d-1' % (self.id + r.randrange(-3, 50)))],
            6: [('XREADGROUP', 'GROUP', r.choice('gh'), m(), 'COUNT', 2, *r.choice([(), ('NOACK',)]), 'STREAMS', k('x'), r.choice('>>>0')),
                ('XACK', k('x'), r.choice('gh'), '%d-1' % r.randrange(1, 90), '%d-1' % r.randrange(1, 90)),
                ('XCLAIM', k('x'), r.choice('gh'), m(), r.choice([0, 0, 99999999]), '%d-1' % r.randrange(1, 90), *r.choice([(), ('FORCE',), ('JUSTID',), ('LASTID', '%d-1' % r.randrange(90))])),
                ('XAUTOCLAIM', k('x'), r.choice('gh'), m(), r.choice([0, 0, 99999999]), 0, 'COUNT', 2)],
            7: [('EXPIRE', k(), self.when(), *self.condition()), ('PEXPIREAT', k(), 4_000_000_000_000 + r.randrange(3), *self.condition()), ('PERSIST', k()),
                ('DEL', k()), ('DEL', k(), k(), k()), ('UNLINK', k()), ('UNLINK', k(), k())],
            8: [('RENAME', k(), k()), ('RENAMENX', k(), k()), ('COPY', k(), k()), ('COPY', k(), k(), 'REPLACE'), ('MSET', k('s'), m(), k('s'), n()),
                ('MSETNX', k('s'), m(), k('s'), n()), ('SORT', k('l'), 'ALPHA', 'STORE', k('l')), ('PFADD', k('p'), m(), m()), ('PFCOUNT', k('p')),
                ('PFMERGE', k('p'), k('p'), k('p')), ('TOUCH', k()), ('PFCOUNT', k('p'), k('p'))],
        }
        if kind in table: return r.choice(table[kind])
        if kind == 9:
            a, b = k(), k()
            body = r.choice(["redis.call('SADD', KEYS[1], ARGV[1])", "redis.pcall('INCR', KEYS[1])", "redis.pcall('DEL', KEYS[1], KEYS[2])",
                             "redis.pcall('RENAME', KEYS[1], KEYS[2])", "return redis.pcall('TYPE', KEYS[1])", "redis.pcall('SET', KEYS[2], ARGV[1], 'NX')",
                             "redis.pcall('LPUSH', KEYS[1], ARGV[1]); redis.pcall('ZADD', KEYS[2], 1, ARGV[1])", "redis.pcall('PFCOUNT', KEYS[1])",
                             "redis.pcall('XREADGROUP', 'GROUP', 'g', 'lua', 'STREAMS', KEYS[1], '>'); redis.pcall('XACK', KEYS[1], 'g', '3-1')",
                             "redis.pcall('SET', KEYS[1], ARGV[1]); return redis.error_reply('late')", "redis.pcall('MSET', KEYS[1], 'a', KEYS[2], 'b')"])
            return ('EVAL', body, 2, a, b, m())
        if kind == 10:
            inside = [self.one() for _ in range(r.randrange(1, 5))]
            # Two other defects of the strict engine, with or without a log, that this test keeps out of the
            # way of: a FLUSHDB after an EXEC with a PFCOUNT of two keys and a write never returns, and an EXEC
            # with a script over keys of two shards beside a write can end the server (prepare_claims).
            if self.strict: inside = [c for c in inside if c[0] != 'EVAL' and (c[0] != 'PFCOUNT' or len(c) < 3)]
            return ('MULTI', inside)
        return r.choice([('SELECT', r.randrange(2)) if self.databases else ('PING',), ('SWAPDB', 0, 1) if self.databases and r.random() < .1 else ('PING',),
                         ('FLUSHDB',) if r.random() < .05 else ('PING',), ('MOVE', k(), 1) if self.databases else ('PING',)])


def fuzz(run, leg, extra, seeds, count):
    for seed in seeds:
        label = '%s-fuzz-%d' % (leg, seed)
        args = ['--appendonly', 'yes', '--appendfsync', 'always', '--auto-aof-rewrite-percentage', '0'] + extra
        make = Commands(seed, leg != 'db1', leg.startswith('strict'))
        told = []
        with Server(run, label, args) as server:
            c = server.conn(60)
            errors = 0
            for i in range(count):
                command = make.one()
                if command[0] == 'MULTI':
                    inner = [x for x in command[1] if x[0] not in ('MULTI', 'SELECT', 'SWAPDB', 'FLUSHDB')]
                    reply = [c.cmd('MULTI')] + [c.cmd(*x) for x in inner] + [c.cmd('EXEC')]
                    reply = reply[-1]
                else:
                    reply = c.cmd(*command)
                errors += isinstance(reply, _lib.RespError)
                told.append((command, repr(reply)[:80]))
            before = state(c)
            c.close()
            server.stop(sig=signal.SIGKILL)
        with Server(run, label, args) as server:
            c = server.conn(60)
            after = state(c)
            c.close()
            wrong = []
            for key in sorted(set(before) | set(after)):
                if before.get(key) != after.get(key):
                    name = key[1].decode()
                    wrong.append((key, clean(before.get(key)), clean(after.get(key)),
                                  [t for t in told if name in repr(t[0])][-3:]))
            run.check('%s: the log gives back the state before the kill (%d commands, %d errors, %d keys)' % (
                label, count, errors, len(before)), wrong[:2], [])
            server.stop()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default=','.join(LEGS))
    p.add_argument('--arms', default='silent,fuzz')
    p.add_argument('--seeds', default='1,2,3')
    p.add_argument('--commands', type=int, default=3000)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    first, _, last = args.seeds.partition('-')
    seeds = range(int(first), int(last) + 1) if last else [int(s) for s in args.seeds.split(',')]
    for leg in args.legs.split(','):
        try:
            if 'silent' in args.arms:
                silent(run, leg, LEGS[leg], 'everysec')
                if leg in ('uring', 'strict'): silent(run, leg + '-1shard', LEGS[leg] + ['--shards', '1'], 'everysec')
                if leg in ('uring', 'strict', 'epoll'): silent(run, leg, LEGS[leg], 'always')
            if 'fuzz' in args.arms: fuzz(run, leg, LEGS[leg], seeds, args.commands)
            if 'fuzz' in args.arms and leg in ('uring', 'strict'): fuzz(run, leg + '-1shard', LEGS[leg] + ['--shards', '1'], seeds, args.commands)
        except Exception:
            traceback.print_exc()
            run.check(leg + ': completed', False, True)
    return bool(run.finish('persist13_noop'))


if __name__ == '__main__':
    sys.exit(main())
