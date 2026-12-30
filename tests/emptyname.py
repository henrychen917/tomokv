#!/usr/bin/env python3
"""The key, field, member and channel whose name is the empty string, wherever a glob pattern picks names.

Redis never asks its matcher about a lone `*`: KEYS and the SCAN family take it (and an absent
MATCH) as "every name". That is more than a shortcut, because the matcher answers false for `*`
against an empty string, and so does ours, a port of it. Without the test in front of the matcher
the key named "" was never returned by SCAN or `KEYS *`, while GET, EXISTS, DBSIZE and RANDOMKEY saw
it. Pub/sub and ACL patterns have no such test in Redis, so `PSUBSCRIBE *` does not receive a
message published to the channel "" there, and must not here.

Every case sends the same commands to Redis 7.4 and to the candidate. Enumerations are compared as
the sorted set of names of one full iteration (the order and the cursors are each server's own);
every other reply is compared as it came."""
import argparse
import itertools
from pathlib import Path
import sys
import traceback

from authfix import Resp, Run, Server

FIELDS = 600  # past the compact encodings of hashes, sets and sorted sets on both servers


def plain(c, *args):
    return c.cmd(*args)


def in_exec(c, *args):
    assert c.cmd('MULTI') == b'OK'
    assert c.cmd(*args) == b'QUEUED'
    return c.cmd('EXEC')[0]


def in_script(c, command, key, *args):
    # Scripts here name their keys, and SCAN and KEYS cannot run in one: the collection scans can.
    return c.cmd('EVAL', 'return redis.call(ARGV[1], KEYS[1], unpack(ARGV, 2))', 1, key, command, *args)


def walk(c, command, key, *extra, call=plain):
    """The names of one full iteration, sorted; an error reply as it came."""
    cursor, names = b'0', []
    for _ in range(100000):
        reply = call(c, command, *([key] if key is not None else []), cursor, *extra)
        if isinstance(reply, dict): return reply
        cursor = reply[0]
        names += reply[1]
        if cursor == b'0': return sorted(names)
    return 'no end after 100000 calls'


def summary(names):
    return names if isinstance(names, dict) else ('' if b'' in names else 'no ') + f'empty name, {len(names)} items'


def listed(reply):
    return sorted(reply) if isinstance(reply, list) else reply


def load(c):
    assert c.cmd('FLUSHALL') == b'OK'
    assert c.cmd('SET', '', 'v') == b'OK'
    assert c.cmd('SET', 'a', 'v') == b'OK'
    assert c.cmd('RPUSH', 'list', 'x') == 1
    many = [f'f{i}' for i in range(FIELDS)]
    assert c.cmd('HSET', 'hash-small', '', 'v', 'f', 'v') == 2
    assert c.cmd('HSET', 'hash-large', '', 'v', *itertools.chain(*((f, 'v') for f in many))) == FIELDS + 1
    assert c.cmd('SADD', 'set-small', '', 'm') == 2
    assert c.cmd('SADD', 'set-large', '', *many) == FIELDS + 1
    assert c.cmd('ZADD', 'zset-small', 1, '', 2, 'm') == 2
    assert c.cmd('ZADD', 'zset-large', 1, '', *itertools.chain(*((2, f) for f in many))) == FIELDS + 1


def keyspace(c, rows, where):
    for extra in ((), ('MATCH', '*'), ('MATCH', '**'), ('MATCH', ''), ('MATCH', '?*'), ('MATCH', 'a*'),
                  ('MATCH', '[a]'), ('MATCH', '\\*'), ('TYPE', 'string'), ('TYPE', 'list'),
                  ('MATCH', '*', 'TYPE', 'string'), ('COUNT', 1), ('COUNT', 100000),
                  ('MATCH', '*', 'COUNT', 3)):
        rows[f'{where}SCAN {" ".join(map(str, extra))}'] = walk(c, 'SCAN', None, *extra)
    for pattern in ('*', '**', '', '?*', 'a*', '[a]', '\\*', '*a', 'a'):
        rows[f'{where}KEYS {pattern!r}'] = listed(c.cmd('KEYS', pattern))
    rows[where + 'DBSIZE'] = c.cmd('DBSIZE')
    rows[where + 'EXISTS'] = c.cmd('EXISTS', '')
    rows[where + 'TYPE'] = c.cmd('TYPE', '')


def probe(run, label, extra, databases):
    rows = {}
    with Server(run, label, '1s', extra=extra) as server, Resp(server.port) as c:
        load(c)
        keyspace(c, rows, '')
        # The same walks as children of EXEC, which are never paused midway.
        for more in ((), ('MATCH', '*'), ('MATCH', '', 'COUNT', 1000), ('TYPE', 'string')):
            rows[f'EXEC SCAN {" ".join(map(str, more))}'] = walk(c, 'SCAN', None, *more, call=in_exec)
        rows['EXEC KEYS *'] = listed(in_exec(c, 'KEYS', '*'))
        for command, kind in (('HSCAN', 'hash'), ('SSCAN', 'set'), ('ZSCAN', 'zset')):
            for size in ('small', 'large'):
                for more in ((), ('MATCH', '*'), ('MATCH', '**'), ('MATCH', ''), ('MATCH', '?*'),
                             ('COUNT', 1), ('MATCH', '*', 'COUNT', 7)):
                    rows[f'{command} {size} {" ".join(map(str, more))}'] = \
                        summary(walk(c, command, f'{kind}-{size}', *more))
                for how, call in (('EXEC', in_exec), ('EVAL', in_script)):
                    rows[f'{how} {command} {size}'] = \
                        summary(walk(c, command, f'{kind}-{size}', 'MATCH', '*', call=call))
        rows['HSCAN NOVALUES'] = walk(c, 'HSCAN', 'hash-small', 'MATCH', '*', 'NOVALUES')
        if databases > 1:
            # The tables are shared by the databases: a name shows only where it is.
            assert c.cmd('SELECT', 1) == b'OK'
            keyspace(c, rows, 'db1 before: ')
            assert c.cmd('SET', 'only-in-1', 'v') == b'OK'
            keyspace(c, rows, 'db1 without it: ')
            assert c.cmd('SELECT', 0) == b'OK'
            rows['COPY'] = c.cmd('COPY', '', '', 'DB', 1)
            keyspace(c, rows, 'db0 after the copy: ')
            assert c.cmd('SELECT', 1) == b'OK'
            keyspace(c, rows, 'db1 with it: ')
            assert c.cmd('FLUSHDB') == b'OK'
            assert c.cmd('SELECT', 0) == b'OK'
        # Patterns of pub/sub: Redis asks the matcher itself, so `*` does not match the channel "".
        with Resp(server.port) as exact, Resp(server.port) as star, Resp(server.port) as none:
            rows['SUBSCRIBE ""'] = exact.cmd('SUBSCRIBE', '')
            rows['PSUBSCRIBE *'] = star.cmd('PSUBSCRIBE', '*')
            rows['PSUBSCRIBE ""'] = none.cmd('PSUBSCRIBE', '')
            rows['PUBLISH ""'] = c.cmd('PUBLISH', '', 'm')
            rows['PUBLISH "x"'] = c.cmd('PUBLISH', 'x', 'm')
            rows['message to SUBSCRIBE ""'] = exact.read()
            rows['message to PSUBSCRIBE ""'] = none.read()
            rows['message to PSUBSCRIBE *'] = star.read()
            for more in ((), ('*',), ('',), ('**',)):
                rows[f'PUBSUB CHANNELS {more}'] = c.cmd('PUBSUB', 'CHANNELS', *more)
            rows['PUBSUB NUMPAT'] = c.cmd('PUBSUB', 'NUMPAT')
        # Key and channel patterns of ACL users: `~*` and `&*` are flags in Redis ("all keys"), any
        # other spelling is a pattern and goes through the matcher.
        for user, rules in (('all', ('~*', '&*')), ('words', ('allkeys', 'allchannels')),
                            ('twostars', ('~**', '&**')), ('named', ('~a', '&a')),
                            ('emptypattern', ('~', '&'))):
            rows[f'ACL SETUSER {user}'] = c.cmd('ACL', 'SETUSER', user, 'on', 'nopass', '+@all', *rules)
            for args in (('GET', ''), ('GET', 'a'), ('SET', '', 'v'), ('PUBLISH', '', 'm'), ('PUBLISH', 'a', 'm'),
                         ('KEYS', '*')):
                rows[f'ACL DRYRUN {user} {args}'] = c.cmd('ACL', 'DRYRUN', user, *args)
            with Resp(server.port) as u:
                assert u.cmd('AUTH', user, 'x') == b'OK'
                rows[f'{user}: GET ""'] = u.cmd('GET', '')
                rows[f'{user}: EXISTS ""'] = u.cmd('EXISTS', '')
                rows[f'{user}: PUBLISH ""'] = u.cmd('PUBLISH', '', 'm')
                rows[f'{user}: KEYS *'] = listed(u.cmd('KEYS', '*'))
                rows[f'{user}: SCAN'] = walk(u, 'SCAN', None, 'COUNT', 100000)
        # The name stays listed through a rename, and goes with the key.
        rows['RENAME'] = c.cmd('RENAME', '', 'was-empty')
        keyspace(c, rows, 'renamed away: ')
        rows['RENAME back'] = c.cmd('RENAME', 'was-empty', '')
        rows['DEL'] = c.cmd('DEL', '')
        keyspace(c, rows, 'deleted: ')
        assert c.cmd('PING') == b'PONG'
    return rows


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    failures, reference = 0, {}
    for binary, oracle in [(args.oracle, True), (args.binary, False)]:
        run = Run(args, binary, oracle)
        legs = [('redis', 0, 16, 0)] if oracle else \
            list(itertools.product(('uring', 'epoll'), (0, 1), (1, 16), (0,))) + [('uring', 0, 16, 1)]
        for engine, strict, databases, read_local in legs:
            args.databases = databases
            label = 'redis' if oracle else f'{engine}-strict{strict}-db{databases}-rl{read_local}'
            extra = [] if oracle else ['--net-io', engine, '--strict-order', str(strict),
                                       '--read-local', str(read_local)]
            try:
                rows = probe(run, label, extra, databases)
                if oracle:
                    reference = rows
                    # The test must test something: the oracle lists the empty name.
                    run.check('redis lists the empty key', b'' in rows['SCAN '] and b'' in rows["KEYS '*'"], True)
                    continue
                for name, value in rows.items():
                    run.check(f'{label}: Redis reply for {name}', value, reference.get(name))
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'emptyname: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
