#!/usr/bin/env python3
"""C.C21: every physical delete of an elapsed key reports one Expired and one invalidation.

Active expiry is off, so only the command under test can delete the key. Redis 7.4 runs the
same steps and gives the order of the events. TomoKV may answer from the elapsed key's absence
and leave its bytes in place, or overwrite them. Then expired_keys does not move and no Expired
is due yet; active expiry is switched on afterwards and must report whatever was left. A second
connection has cached the key and gets exactly one invalidation in the end. Keymiss events are
not part of the comparison.
"""
import argparse
from contextlib import closing
import os
from pathlib import Path
from time import sleep

from _lib import Conn, encode, info
from notify_order import barrier, poll
from rlhash_lane import boot
from strict_order_lane import oracle

TTL_MS = 60
STRING, LIST, SET, ZSET, HASH, STREAM = (
    ('SET', '{k}', 'v'), ('RPUSH', '{k}', 'a', 'b'), ('SADD', '{k}', 'a'),
    ('ZADD', '{k}', '1', 'a'), ('HSET', '{k}', 'f', 'v'), ('XADD', '{k}', '1-1', 'f', 'v'))
# Covers every shard. Its version records are still live when the command behind it runs.
FILL = ('MSET', *(part for i in range(128) for part in ('{o}:%d' % i, 'n')))
# name: (seed of the key that expires, commands sent in one write)
CASES = {
    'get': (STRING, [('GET', '{k}')]),
    'mget': (STRING, [('MGET', '{o}', '{k}')]),
    'exists': (STRING, [('EXISTS', '{k}', '{o}')]),
    'set': (STRING, [('SET', '{k}', 'n')]),
    'mset': (STRING, [('MSET', '{o}', 'n', '{k}', 'n')]),
    'del': (STRING, [('DEL', '{o}', '{k}')]),
    'incr': (STRING, [('INCR', '{k}')]),
    'exec-get': (STRING, [('MULTI',), ('GET', '{k}'), ('EXEC',)]),
    'exec-set': (STRING, [('MULTI',), ('SET', '{k}', 'n'), ('EXEC',)]),
    'exec-mget': (STRING, [('MULTI',), ('MGET', '{o}', '{k}'), ('EXEC',)]),
    'exec-mset': (STRING, [('MULTI',), ('MSET', '{o}', 'n', '{k}', 'n'), ('EXEC',)]),
    'exec-del': (STRING, [('MULTI',), ('DEL', '{o}', '{k}'), ('EXEC',)]),
    'exec-lpop': (LIST, [('MULTI',), ('LPOP', '{k}'), ('EXEC',)]),
    'exec-pop-block': (LIST, [('MULTI',), ('BLPOP', '{k}', '0'), ('EXEC',)]),
    'exec-two': (STRING, [('MULTI',), ('SET', '{o}', 'n'), ('GET', '{k}'), ('SET', '{k}', 'n'),
                          ('GET', '{k}'), ('EXEC',)]),
    'eval-get': (STRING, [('EVAL', "return redis.call('get',KEYS[1])", '1', '{k}')]),
    'eval-two': (STRING, [('EVAL', "redis.call('get',KEYS[2]) return redis.call('get',KEYS[1])",
                           '2', '{k}', '{o}')]),
    'eval-set': (STRING, [('EVAL', "redis.call('get',KEYS[2]) return redis.call('set',KEYS[1],'n')",
                           '2', '{k}', '{o}')]),
    'exec-eval': (STRING, [('MULTI',), ('EVAL', "return redis.call('get',KEYS[1])", '1', '{k}'),
                           ('EXEC',)]),
    'msetnx': (STRING, [('MSETNX', '{o}', 'n', '{k}', 'n')]),
    'rename': (STRING, [('RENAME', '{k}', '{d}')]),
    'rename-onto': (STRING, [('RENAME', '{o}', '{k}')]),
    'renamenx-onto': (STRING, [('RENAMENX', '{o}', '{k}')]),
    'exec-rename-onto': (STRING, [('MULTI',), ('RENAME', '{o}', '{k}'), ('EXEC',)]),
    'copy': (STRING, [('COPY', '{k}', '{d}')]),
    'copy-onto': (STRING, [('COPY', '{o}', '{k}')]),
    'move-list': (LIST, [('LMOVE', '{k}', '{d}', 'LEFT', 'RIGHT')]),
    'move-list-onto': (LIST, [('LMOVE', '{o}', '{k}', 'LEFT', 'RIGHT')]),
    'move-set': (SET, [('SMOVE', '{k}', '{d}', 'a')]),
    'move-set-onto': (SET, [('SMOVE', '{o}', '{k}', 'a')]),
    'store-set': (SET, [('SUNIONSTORE', '{d}', '{k}', '{k}')]),
    'store-set-onto': (SET, [('SUNIONSTORE', '{k}', '{o}', '{d}')]),
    'store-zset': (ZSET, [('ZUNIONSTORE', '{d}', '1', '{k}')]),
    'store-bits': (STRING, [('BITOP', 'NOT', '{d}', '{k}')]),
    'store-bits-onto': (STRING, [('BITOP', 'NOT', '{k}', '{o}')]),
    'sort-store': (LIST, [('SORT', '{k}', 'ALPHA', 'STORE', '{d}')]),
    'sort-store-onto': (LIST, [('SORT', '{o}', 'ALPHA', 'STORE', '{k}')]),
    'block-list': (LIST, [('BLPOP', '{k}', '0.05')]),
    'block-two': (LIST, [('BLPOP', '{k}', '{d}', '0.05')]),
    'block-move': (LIST, [('BLMOVE', '{k}', '{d}', 'LEFT', 'RIGHT', '0.05')]),
    'block-zset': (ZSET, [('BZPOPMIN', '{k}', '0.05')]),
    'lmpop': (LIST, [('LMPOP', '2', '{k}', '{d}', 'LEFT')]),
    'hash': (HASH, [('HGETALL', '{k}')]),
    'stream': (STREAM, [('XREAD', 'STREAMS', '{k}', '0')]),
    'ttl': (STRING, [('TTL', '{k}')]),
    'type': (STRING, [('TYPE', '{k}')]),
    'records-get': (STRING, [FILL, ('GET', '{k}')]),
    'records-del': (STRING, [FILL, ('DEL', '{o}', '{k}')]),
    'records-rename': (STRING, [FILL, ('RENAME', '{k}', '{d}')]),
    'records-eval': (STRING, [FILL, ('EVAL', "return redis.call('del',KEYS[1])", '1', '{k}')]),
    'records-exec-get': (STRING, [FILL, ('MULTI',), ('GET', '{k}'), ('EXEC',)]),
    'records-exec-set': (STRING, [FILL, ('MULTI',), ('SET', '{k}', 'n'), ('EXEC',)]),
    'records-exec-del': (STRING, [FILL, ('MULTI',), ('DEL', '{k}'), ('EXEC',)]),
    'records-exec-lpop': (LIST, [FILL, ('MULTI',), ('LPOP', '{k}'), ('EXEC',)]),
}


def expired(admin):
    return int(info(admin, 'stats')['expired_keys'])


def run_case(port, target, tag, name):
    seed, commands = CASES[name]
    keys = {k: f'reap:{tag}:{name}:{k}' for k in 'kod'}
    fill = lambda command: [part.format(**keys) if '{' in part else part for part in command]
    connect = lambda: closing(Conn('127.0.0.1', port))
    with connect() as admin, connect() as driver, connect() as cache, connect() as listener:
        for command in (fill(seed), ('PEXPIRE', keys['k'], TTL_MS)):
            assert not isinstance(admin.cmd(*command), Exception)
        if name not in ('mset', 'msetnx', 'exec-mset'):
            seed_other = seed if name.endswith('-onto') else STRING
            admin.must(*[part.format(k=keys['o']) for part in seed_other])
        settle = lambda: poll(lambda: not target or not int(info(admin)['pubsub_inflight']),
                              'events in flight')
        settle()  # the events of the seeds
        listener.must('PSUBSCRIBE', '__keyevent@0__:*')
        cache.must('HELLO', 3)
        cache.must('CLIENT', 'TRACKING', 'ON')
        cache.must('EXISTS', keys['k'])
        sleep(TTL_MS / 1000 + .02)
        before = expired(admin)
        driver.raw(b''.join(encode(*fill(command)) for command in commands))
        replies = [repr(driver.read()) for _ in commands]

        def collect():
            settle()
            return [(frame[1].partition(b':')[2].decode(), frame[2].decode())
                    for frame in ([part for part in event[1:]] for event in barrier(listener))
                    if not frame[1].endswith(b':keymiss')]

        events, now = collect(), expired(admin) - before
        later, after = [], 0
        if target and not now:
            # Whatever the command left in place is reaped now, or it was overwritten.
            admin.must('DEBUG', 'SET-ACTIVE-EXPIRE', 1)
            admin.must('SET', f'reap:{tag}:{name}:clock', 'v', 'PX', 1)
            poll(lambda: expired(admin) - before >= 1 and not admin.must(
                'EXISTS', f'reap:{tag}:{name}:clock'), 'active expiry ran')
            sleep(.15)
            admin.must('DEBUG', 'SET-ACTIVE-EXPIRE', 0)
            later = [e for e in collect() if not e[1].endswith(':clock')]
            after = expired(admin) - before - 1  # the clock key itself
        cache.send('PING')
        pushes = []
        while (item := cache.read()) != b'PONG':
            pushes.append(item)
        return dict(replies=replies, events=events, pushes=pushes, now=now, later=later,
                    after=after)


def verdict(name, got, want, key):
    """want is Redis: it reaps at the access, so `events` holds its Expired in place."""
    order = [e for e in want['events'] if got['now'] or e != ('expired', key)]
    if name == 'move-list-onto':
        order[-2:] = reversed(order[-2:])  # LMOVE reports its pop first here, see notify.py
    problems = []
    if got['replies'] != want['replies']:
        problems.append('reply')
    if got['now'] not in (0, 1) or got['events'] != order:
        problems.append('events at the access')
    if got['later'] != [('expired', key)] * got['after']:
        problems.append('events of the later reap')
    if got['pushes'] != want['pushes'] or len(got['pushes']) != 1:
        problems.append('invalidation')
    return problems


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--engine', choices=('epoll', 'uring'), default='epoll')
    p.add_argument('--only', choices=CASES, nargs='+')
    args = p.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    os.environ['STRICTORDER_REDIS'] = str(args.oracle.resolve())
    failures = 0
    with oracle(args.port + 1, args.cores, args.output):
        with closing(Conn('127.0.0.1', args.port + 1)) as reference:
            reference.must('CONFIG', 'SET', 'notify-keyspace-events', 'E$glshzxtm')
            reference.must('DEBUG', 'SET-ACTIVE-EXPIRE', 0)
        wanted = {name: run_case(args.port + 1, False, 'x', name) for name in args.only or CASES}
        for strict in (0, 1):
            for db in (1, 16):
                for rl in (0, 1):
                    label = f'strict{strict}-db{db}-rl{rl}'
                    with boot(args.binary, args.port, args.cores, args.output / label,
                              engine=args.engine, read_local=rl,
                              extra=('--strict-order', str(strict), '--databases', str(db),
                                     '--bind', '127.0.0.1')):
                        with closing(Conn('127.0.0.1', args.port)) as admin:
                            admin.must('CONFIG', 'SET', 'notify-keyspace-events', 'E$glshzxtm')
                            admin.must('DEBUG', 'SET-ACTIVE-EXPIRE', 0)
                        for name, want in wanted.items():
                            try:
                                got = run_case(args.port, True, 'x', name)
                                problems = verdict(name, got, want, f'reap:x:{name}:k')
                                assert not problems, f'{problems} got {got} expected {want}'
                                print('PASS', label, name, 'reaped', got['now'], got['after'],
                                      flush=True)
                            except Exception as error:
                                failures += 1
                                print('FAIL', label, name, str(error)[:700], flush=True)
    return int(bool(failures))


if __name__ == '__main__':
    raise SystemExit(main())
