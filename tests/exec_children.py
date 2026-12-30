#!/usr/bin/env python3
"""Commands over several keys and scripts inside EXEC, against Redis 7.4.

A child of EXEC follows three rules. A child that is refused before the EXEC starts (a script over
keys of two shards, a bad timeout, a wrong number of keys) names no key of the EXEC. A child that
reads has no read cut of its own, only that of its EXEC. A child runs in the role, reader or writer,
that its claims were taken for. The first once ended the strict server
(a shard without a slot), the second once kept the versions of the EXEC alive for ever, so that the
next FLUSHDB never returned, and let PFCOUNT count an older state than its neighbours read; without
the third two EXECs with PFCOUNT over two shards waited for each other for ever.

  refused  EXECs with refused children beside writes, over many shards
  cut      every reading command over several keys beside a write, then FLUSHDB; and a reader
           whose PFCOUNT has to agree with its GET while another connection changes both
  together many connections at once: each reading command in EXECs over the same keys, with and
           without a write beside it, then random EXECs; everybody gets a reply
  random   random EXECs with every family of command over several keys: replies and data of Redis
"""
import argparse
from pathlib import Path
import random
import sys
import threading
import time
import traceback

import _lib
from authfix import Run, Server

CROSS = "CROSSSLOT Keys in request don't hash to the same slot"
LIMIT = 6.0  # seconds without a reply that count as "never"
LEGS = {
    'strict': ['--strict-order', '1'],
    'default': [],
    'strict-epoll': ['--strict-order', '1', '--net-io', 'epoll'],
    'default-epoll': ['--net-io', 'epoll'],
    'strict-readlocal': ['--strict-order', '1', '--read-local', '1'],
    'default-readlocal': ['--read-local', '1'],
}


def plain(value):
    if isinstance(value, _lib.RespError): return 'error ' + str(value)
    if isinstance(value, (list, tuple)): return [plain(v) for v in value]
    return value


UNORDERED = {'SUNION', 'SINTER', 'SDIFF', 'SMEMBERS', 'KEYS', 'HGETALL'}


def same_order(command, reply):
    if command[0] in UNORDERED and isinstance(reply, list): return sorted(reply, key=repr)
    return reply


class Exec:
    """One transaction in one write; the replies of its children, or what EXEC said instead."""
    def __init__(self, conn): self.conn = conn

    def __call__(self, commands):
        self.conn.raw(b''.join(_lib.encode(*c) for c in [('MULTI',), *commands, ('EXEC',)]))
        queued = [plain(self.conn.read()) for _ in range(len(commands) + 1)]
        reply = plain(self.conn.read())
        if isinstance(reply, list) and len(reply) == len(commands):
            return [same_order(c, r) for c, r in zip(commands, reply)]
        return [queued, reply]


def refused(run, server, check):
    c = _lib.Conn('127.0.0.1', server.port, timeout=LIMIT)
    c.must('FUNCTION', 'LOAD', 'REPLACE', "#!lua name=l\nredis.register_function('f', function(k) return #k end)")
    run_exec = Exec(c)
    r = random.Random(7)
    done, wrong = 0, []
    # A shard without a slot was looked up behind the lists of the EXEC. Arguments of all lengths
    # and without a pattern leave bytes there that no lookup survives.
    text = lambda: ''.join(r.choices('abcdefghijklmnopqrstuvwxyz0123456789', k=r.randrange(8, 250)))
    for i in range(1500):
        keys = ['k%d' % r.randrange(400) + text() for _ in range(6)]
        writes = [('SET', 'w%d' % r.randrange(400), text()) for _ in range(r.choice([1, 1, 2, 5, 12]))]
        child = r.choice([
            ('EVAL', "return redis.call('SET', KEYS[1], 'never')", 6, *keys),
            ('EVAL_RO', "return redis.call('GET', KEYS[1])", 6, *keys),
            ('FCALL', 'f', 6, *keys),
            ('BLPOP', *keys, 'soon'), ('BRPOP', *keys, -1), ('BLMOVE', *keys[:2], 'LEFT', 'RIGHT', 'soon'),
            ('BZPOPMIN', *keys, 'soon'), ('BLMPOP', -1, 2, *keys[:2], 'LEFT'), ('COPY', *keys[:2], 'DB', 'x'),
            ('ZUNION', 9, *keys), ('SINTERCARD', 9, *keys), ('LMOVE', *keys[:2], 'UP', 'DOWN')])
        commands = [child, *writes]
        r.shuffle(commands)
        reply = run_exec(commands)
        done += 1
        for command, got in zip(commands, reply):
            is_error = isinstance(got, str) and got.startswith('error')
            if len(reply) != len(commands) or is_error != (command is child):
                # Six keys can share a shard only on a server with few of them.
                if command is child and command[0] in ('EVAL', 'EVAL_RO', 'FCALL'): continue
                wrong.append((commands, reply))
                break
    check('refused children beside writes, %d EXECs' % done, wrong[:2], [])
    check('the server answers afterwards', c.cmd('FLUSHDB'), b'OK')
    c.close()


FILL = [x.split() for x in (
    'SADD S0 a b|SADD S1 b c|RPUSH l0 1 2|RPUSH l1 1|SET s0 x|SET s2 y|ZADD z0 1 a|ZADD z1 2 b|PFADD p0 a|PFADD p2 b'
).split('|')]
READS = [x.split() for x in (
    'PFCOUNT p0 p2|PFCOUNT p0 p1 p2 p3|PFCOUNT p0 p0|SUNION S0 S1|SINTER S0 S1|SDIFF S0 S1|SINTERCARD 2 S0 S1|'
    'MGET s0 s2|EXISTS s0 s2|TOUCH s0 s2|LCS s0 s2|ZUNION 2 z0 z1|ZINTER 2 z0 z1|ZDIFF 2 z0 z1|ZINTERCARD 2 z0 z1|'
    'SORT l0|SORT l0 BY w_* GET s*|XREAD STREAMS x0 x1 0 0|DBSIZE|KEYS *').split('|')]


def one_state(server, check):
    # `on` says whether pa holds its one element. Both change in one EXEC.
    stop, trouble, rounds = threading.Event(), [], [0]

    def change():
        try:
            w = _lib.Conn('127.0.0.1', server.port, timeout=LIMIT)
            both = Exec(w)
            while not stop.is_set():
                both([('PFADD', 'pa', 'x'), ('SET', 'on', 1)])
                both([('DEL', 'pa'), ('SET', 'on', 0)])
            w.close()
        except Exception as e: trouble.append(repr(e))

    def read(n):
        try:
            conn = _lib.Conn('127.0.0.1', server.port, timeout=LIMIT)
            both = Exec(conn)
            while not stop.is_set():
                count, on, _ = both([('PFCOUNT', 'pa', 'pb'), ('GET', 'on'), ('SET', 'mark%d' % n, 1)])
                rounds[0] += 1
                if count != int(on or 0): trouble.append((count, on))
            conn.close()
        except Exception as e: trouble.append(repr(e))
    threads = [threading.Thread(target=change)] + [threading.Thread(target=read, args=(n,)) for n in range(3)]
    for t in threads: t.start()
    time.sleep(3)
    stop.set()
    for t in threads: t.join()
    check('PFCOUNT and GET of one EXEC saw one state (%d of %d not)' % (len(trouble), rounds[0]), trouble[:3], [])


def crowd(server, workers):
    """Runs the workers, each on its own connection, to their end. What went wrong."""
    trouble = []

    def work(worker):
        try:
            conn = _lib.Conn('127.0.0.1', server.port, timeout=LIMIT)
            worker(Exec(conn))
            conn.close()
        except Exception as e: trouble.append(repr(e))
    threads = [threading.Thread(target=work, args=(w,)) for w in workers]
    for t in threads: t.start()
    for t in threads: t.join()
    return trouble


def together(run, server, check, seed, count, databases, strict):
    for read in READS + [['RANDOMKEY']]:
        def reader(n):
            def work(run_exec):
                for i in range(60): run_exec([read, ('SET', 'mark%d' % n, i)] if i % 3 else [read, ('GET', 's0')])
            return work

        def writer(run_exec):
            for i in range(60): run_exec([FILL[i % len(FILL)], ('DEL', FILL[(i + 5) % len(FILL)][1])])
        trouble = crowd(server, [reader(0), reader(1), reader(2), writer])
        check('three EXECs with %s at once, and a writer' % ' '.join(read), trouble, [])
        if trouble: return

    def anything(n):
        make = Commands(100 * seed + n, databases, strict)

        def work(run_exec):
            for _ in range(count): run_exec([make.one() for _ in range(make.r.choice([1, 2, 3, 5]))])
        return work
    check('seed %d: random EXECs of six connections at once' % seed, crowd(server, [anything(n) for n in range(6)]), [])
    c = _lib.Conn('127.0.0.1', server.port, timeout=LIMIT)
    check('seed %d: FLUSHALL afterwards' % seed, c.cmd('FLUSHALL'), b'OK')
    c.close()


def cut(run, server, check):
    if not run.oracle: one_state(server, check)
    c = _lib.Conn('127.0.0.1', server.port, timeout=LIMIT)
    run_exec = Exec(c)
    for read in READS + [['RANDOMKEY']]:
        for command in FILL: c.cmd(*command)
        name = ' '.join(read)
        reply = run_exec([read, ['SET', 's1', 1]])
        if read[0] != 'RANDOMKEY': check('EXEC of %s and SET' % name, reply, None)
        check('FLUSHDB after EXEC of %s and SET' % name, c.cmd('FLUSHDB'), b'OK')
    c.close()


class Commands:
    """Random children. Few names, so that they meet; mostly of the right type."""
    def __init__(self, seed, databases, exact_count):
        self.r, self.databases, self.exact_count = random.Random(seed), databases, exact_count

    def key(self, kind):
        if self.r.random() < .05: kind = self.r.choice('slSzxph')
        return '%s%d' % (kind, self.r.randrange(4))

    def one(self):
        r, k = self.r, self.key
        m = lambda: 'm%d' % r.randrange(6)
        n = lambda: r.randrange(-2, 9)
        side = lambda: r.choice(['LEFT', 'RIGHT'])
        any2 = r.choice('slSzxph')
        s, l, S, z, x, p = (lambda t=t: k(t) for t in 'slSzxp')
        script = r.choice([
            "return redis.call('SET', KEYS[1], ARGV[1])", "return {redis.pcall('GETDEL', KEYS[1]), redis.call('TYPE', KEYS[2])}",
            "return {redis.call('EXISTS', KEYS[1]), redis.call('DEL', KEYS[2])}", "return {redis.pcall('PFCOUNT', KEYS[1]), redis.pcall('PFADD', KEYS[2], ARGV[1])}",
            "redis.pcall('LPUSH', KEYS[1], ARGV[1]); return redis.pcall('SADD', KEYS[2], ARGV[1])",
            "redis.call('SET', KEYS[1], ARGV[1]); return redis.error_reply('ERR late')"])
        rows = [
            [('SET', s(), m()), ('GET', s()), ('APPEND', s(), m()), ('INCR', s()), ('SETRANGE', s(), 3, m())],
            [('MSET', s(), m(), s(), n()), ('MSET', s(), m(), s(), n(), s(), m()), ('MSETNX', s(), m(), s(), n()), ('MGET', s(), s(), s()),
             ('BITOP', r.choice(['AND', 'OR', 'XOR']), s(), s(), s()), ('LCS', s(), s())],
            [('DEL', k(any2), k('s'), k('l')), ('UNLINK', k(any2), k('S')), ('EXISTS', k(any2), k('z'), k('p')), ('TOUCH', k(any2), k('l'))],
            [('RENAME', k(any2), k(any2)), ('RENAMENX', k(any2), k(any2)), ('COPY', k(any2), k(any2)), ('COPY', k(any2), k(any2), 'REPLACE')],
            [('RPUSH', l(), n(), n()), ('LPUSH', l(), n()), ('LRANGE', l(), 0, -1), ('LPOP', l())],
            [('LMOVE', l(), l(), side(), side()), ('RPOPLPUSH', l(), l()), ('LMPOP', 2, l(), l(), side(), 'COUNT', 2),
             ('BLMOVE', l(), l(), side(), side(), 0), ('BRPOPLPUSH', l(), l(), 0), ('BLPOP', l(), l(), 0), ('BRPOP', l(), l(), l(), 0),
             ('BLMPOP', 0, 2, l(), l(), side())],
            [('SADD', S(), m(), m()), ('SMEMBERS', S()), ('SREM', S(), m())],
            [('SMOVE', S(), S(), m()), ('SUNION', S(), S()), ('SINTER', S(), S()), ('SDIFF', S(), S(), S()), ('SINTERCARD', 2, S(), S()),
             ('SUNIONSTORE', S(), S(), S()), ('SINTERSTORE', S(), S(), S()), ('SDIFFSTORE', S(), S(), S())],
            [('ZADD', z(), n(), m(), n(), m()), ('ZRANGE', z(), 0, -1, 'WITHSCORES'), ('GEOADD', z(), 13, 38, m())],
            [('ZUNION', 2, z(), z(), 'WITHSCORES'), ('ZINTER', 2, z(), z()), ('ZDIFF', 2, z(), z()), ('ZINTERCARD', 2, z(), z()),
             ('ZUNIONSTORE', z(), 2, z(), S()), ('ZINTERSTORE', z(), 2, z(), z()), ('ZDIFFSTORE', z(), 2, z(), z()), ('ZRANGESTORE', z(), z(), 0, 2),
             ('ZMPOP', 2, z(), z(), 'MIN'), ('BZPOPMIN', z(), z(), 0), ('BZPOPMAX', z(), z(), 0), ('BZMPOP', 0, 2, z(), z(), 'MAX', 'COUNT', 2),
             ('GEOSEARCHSTORE', z(), z(), 'FROMLONLAT', 13, 38, 'BYRADIUS', 100, 'km')],
            [('PFADD', p(), m(), m()), ('PFCOUNT', p(), p()), ('PFCOUNT', p(), p(), p()), ('PFMERGE', p(), p(), p()), ('PFCOUNT', p())],
            [('SORT', l(), 'ALPHA'), ('SORT', l(), 'ALPHA', 'STORE', l()), ('SORT', l(), 'BY', 's*', 'GET', 's*', 'GET', '#', 'ALPHA'),
             ('SORT', l(), 'BY', 's*', 'GET', 's*', 'ALPHA', 'STORE', l())],
            [('XADD', x(), '%d-1' % r.randrange(1, 99), 'f', m()), ('XREAD', 'COUNT', 2, 'STREAMS', x(), x(), 0, 0), ('XLEN', x()),
             ('XGROUP', 'CREATE', x(), 'g', 0, 'MKSTREAM'), ('XREADGROUP', 'GROUP', 'g', m(), 'STREAMS', x(), '>')],
            [('EVAL', script, 2, k(any2), k(any2), m()), ('EVAL', script, 2, s(), s(), m()), ('EVAL', script, 2, p(), p(), m()),
             ('EVAL', "return redis.call('SET', KEYS[1], ARGV[1])", 1, s(), m()), ('EVAL', "return 1", 0),
             ('EVAL_RO', "return redis.pcall('EXISTS', KEYS[2])", 2, s(), l())],
            [('DBSIZE',) if self.exact_count else ('PING',), ('KEYS', '*'), ('PING',), ('HSET', k('h'), m(), n()), ('HGETALL', k('h')), ('EXPIRE', k(any2), 4000000)],
        ]
        # Not in here, because the server documents them as limits: XREADGROUP of several streams, and
        # commands over several keys in a script. The plain DBSIZE of the default order is not exact.
        if self.databases > 1:
            rows.append([('MOVE', k(any2), 1), ('COPY', k(any2), k(any2), 'DB', 1), ('SWAPDB', 0, 1), ('SWAPDB', 1, 2)])
        return r.choice(r.choice(rows))


def state(conn, databases):
    read = {b'string': ('GET',), b'list': ('LRANGE', 0, -1), b'set': ('SMEMBERS',), b'zset': ('ZRANGE', 0, -1, 'WITHSCORES'),
            b'hash': ('HGETALL',), b'stream': ('XRANGE', '-', '+')}
    rows = {}
    for db in range(min(databases, 3)):
        if databases > 1: conn.must('SELECT', db)
        for key in conn.cmd('KEYS', '*'):
            name, *rest = read[conn.cmd('TYPE', key)]
            rows[db, key] = same_order((name,), plain(conn.cmd(name, key, *rest)))
            if name == 'HGETALL': rows[db, key] = sorted(rows[db, key], key=repr)
    if databases > 1: conn.must('SELECT', 0)
    return rows


def without_count(value):
    """In strict order PFCOUNT is a reader and does not write its result into the header of the key,
    where Redis keeps it for the next PFCOUNT. GET shows these eight bytes."""
    if isinstance(value, (list, tuple)): return [without_count(v) for v in value]
    if isinstance(value, dict): return {k: without_count(v) for k, v in value.items()}
    if isinstance(value, bytes) and value[:4] == b'HYLL': return value[:8] + value[16:]
    return value


def fuzz(run, server, check, oracle_port, seed, count, databases, strict):
    make = Commands(seed, databases, strict)
    r = random.Random(seed + 1000)
    mine, theirs = (_lib.Conn('127.0.0.1', port, timeout=LIMIT) for port in (server.port, oracle_port))
    other = [_lib.Conn('127.0.0.1', port, timeout=LIMIT) for port in (server.port, oracle_port)]
    for c in (mine, theirs): c.must('FLUSHALL')
    crossed, told = 0, []
    comparable = without_count if strict else lambda value: value
    try:
        for i in range(count):
            commands = [make.one() for _ in range(r.choice([1, 2, 2, 3, 3, 4, 6, 9]))]
            told = told[-3:] + [commands]
            if r.random() < .2:
                watch = [make.key('s'), make.key('l')]
                touch = make.one() if r.random() < .5 else ('PING',)
                while touch[0][0] == 'B' and touch[0] != 'BITOP': touch = make.one()
                for c, o in zip((mine, theirs), other):
                    c.must('WATCH', *watch)
                    if touch[0] not in ('EVAL', 'EVAL_RO'): o.cmd(*touch)
            got = Exec(mine)(commands)
            # A script has to keep its keys on one shard. Redis gets one that says the same.
            model = [('EVAL', 'return redis.error_reply(ARGV[1])', 0, CROSS) if g == 'error ' + CROSS else c
                     for c, g in zip(commands, got)] if len(got) == len(commands) else commands
            crossed += model != commands
            want = Exec(theirs)(model)
            if comparable(got) != comparable(want):
                check('seed %d, EXEC %d of %s' % (seed, i, commands), got, want)
                return
            if i % 8 == 7:
                a, b = (comparable(state(c, databases)) for c in (mine, theirs))
                if a != b:
                    check('seed %d, data after EXEC %d %s' % (seed, i, told),
                          {k: a.get(k) for k in {*a, *b} if a.get(k) != b.get(k)}, {k: b.get(k) for k in {*a, *b} if a.get(k) != b.get(k)})
                    return
            if r.random() < .1:
                command = r.choice([('FLUSHDB',), ('FLUSHALL',), ('FLUSHDB', 'ASYNC')])
                told[-1] = [*commands, command]
                if mine.cmd(*command) != b'OK' or theirs.cmd(*command) != b'OK': raise AssertionError(command)
        check('seed %d: %d random EXECs as in Redis, %d with a refused script' % (seed, count, crossed), True, True)
    except (OSError, EOFError) as e:
        check('seed %d, EXEC %d: %r after %s (process %s)' % (seed, i, e, told[-2:], server.process.poll()), False, True)
    finally:
        for c in (mine, theirs, *other): c.close()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True, help='and the port above it, for Redis')
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--case', choices=['refused', 'cut', 'together', 'random'], action='append')
    p.add_argument('--leg', choices=LEGS, action='append')
    p.add_argument('--seeds', default='1-3')
    p.add_argument('--count', type=int, default=400)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    first, _, last = args.seeds.partition('-')
    seeds = range(int(first), int(last or first) + 1)
    cases = args.case or ['refused', 'cut', 'together', 'random']
    port = args.port
    reference = {}
    args.port = port + 1
    oracle = Run(args, args.oracle, True)
    with Server(oracle, 'redis', '') as redis:
        cut(oracle, redis, lambda label, actual, expected: reference.__setitem__(label, actual))
        args.port = port
        run = Run(args, args.binary)

        def check(label, actual, expected):
            if actual == expected: print('ok   ' + label, flush=True)
            else: print('expected', repr(expected)[:1500], flush=True)
            run.check(label, actual, expected)
        for leg in args.leg or LEGS:
            for case in cases:
                for databases, shards in ((16, 16), (1, 4)) if case != 'cut' else ((16, 16), (1, 1)):
                    for seed in seeds if case in ('random', 'together') else [0]:
                        args.databases = databases
                        label = '%s-db%d-shards%d-%s-%d' % (leg, databases, shards, case, seed)
                        say = lambda text, actual, expected: check(
                            label + ': ' + text, actual, reference[text] if expected is None else expected)
                        try:
                            with Server(run, label, '1s', extra=['--shards', str(shards), *LEGS[leg]]) as server:
                                if case == 'random': fuzz(run, server, say, redis.port, seed, args.count, databases, 'strict' in leg)
                                elif case == 'together': together(run, server, say, seed, args.count, databases, 'strict' in leg)
                                else: dict(refused=refused, cut=cut)[case](run, server, say)
                        except Exception:
                            check(label + ': completed: ' + traceback.format_exc(limit=-2), False, True)
    print('exec_children: %d of %d checks failed' % (sum(not c['passed'] for c in run.checks), len(run.checks)), flush=True)
    return any(not c['passed'] for c in run.checks)


if __name__ == '__main__':
    sys.exit(main())
