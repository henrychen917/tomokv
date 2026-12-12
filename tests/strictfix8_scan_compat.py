#!/usr/bin/env python3
"""STRICTFIX8 Redis-compatibility of SCAN and MEMORY USAGE where no pending version exists: the same
deterministic dataset and command script on two images (the e8d700379c negative-control and the
fixed image), in one engine configuration per call; the canonical results must be identical.

SCAN: full iterations at COUNT 1/7/100/100000 (union == the expected key set, every reply key exists,
final cursor 0), MATCH patterns, TYPE filters (every type, unknown type), MATCH+TYPE+COUNT, db
isolation (SELECT 2), and the error grammar (invalid cursor, COUNT 0/-1/abc, unknown option,
NOVALUES, COUNT 4294967296 accepted). The hash seed is random per boot, so cursor values and call
counts are not compared, only the protocol properties and the result sets.
MEMORY USAGE: every type, TTL and encoding (int, embedded, raw, large string), an elapsed-but-unreaped
key (active expiry off), a missing key, SAMPLES, and the error grammar.
Servers: LC_ALL=C, CPU-pinned, stopped by their own PID.
"""
import argparse
import json
from pathlib import Path
import time
import _lib
from strictfix8_live import Server, dec


def load(c):
    expected = {0: {}, 2: {}}
    pipe = []
    for i in range(600):
        pipe += [('SET', f'k:s:{i}', f'v{i}' * (1 + i % 5))]
        expected[0][f'k:s:{i}'] = 'string'
    for i in range(200):
        pipe += [('HSET', f'k:h:{i}', 'f', i, 'g', 'x' * (i % 40))]
        expected[0][f'k:h:{i}'] = 'hash'
        pipe += [('RPUSH', f'k:l:{i}', 'a', 'b', i)]
        expected[0][f'k:l:{i}'] = 'list'
        pipe += [('SADD', f'k:t:{i}', 'a', i)]
        expected[0][f'k:t:{i}'] = 'set'
        pipe += [('ZADD', f'k:z:{i}', 1, 'a', 2, f'm{i}')]
        expected[0][f'k:z:{i}'] = 'zset'
    for i in range(50):
        pipe += [('XADD', f'k:x:{i}', '*', 'f', i)]
        expected[0][f'k:x:{i}'] = 'stream'
        pipe += [('SET', f'k:e:{i}', 'ttl', 'EX', 3600)]
        expected[0][f'k:e:{i}'] = 'string'
    for args in pipe:
        c.send(*args)
    for _ in pipe:
        r = c.read()
        assert not isinstance(r, _lib.RespError), r
    c.must('SELECT', 2)
    for i in range(300):
        c.must('SET', f'd2:{i}', i)
        expected[2][f'd2:{i}'] = 'string'
    c.must('SELECT', 0)
    return expected


def full(c, *extra, count=100):
    seen, cursor, calls, total = set(), b'0', 0, 0
    while True:
        reply = c.must('SCAN', cursor, 'COUNT', count, *extra)
        cursor, keys = reply
        assert cursor.isdigit(), cursor
        calls += 1
        total += len(keys)
        seen.update(k.decode() for k in keys)
        if cursor == b'0':
            return seen, calls, total
        assert calls < 1_000_000


def glob_set(keys, pattern):
    import fnmatch
    return {k for k in keys if fnmatch.fnmatchcase(k, pattern)}


def run(binary, port, cores, out, strict, atomic):
    srv = Server(binary, port, cores, out, strict, atomic)
    res = {}
    try:
        c = _lib.Conn('127.0.0.1', port)
        c.must('DEBUG', 'SET-ACTIVE-EXPIRE', 0)
        expected = load(c)
        keys0 = set(expected[0])
        for count in (1, 7, 100, 100000):
            seen, calls, total = full(c, count=count)
            res[f'full-count{count}'] = dict(equal=seen == keys0, missing=len(keys0 - seen),
                                            extra=len(seen - keys0), duplicates_ok=total >= len(seen))
        for pattern in ('k:s:*', 'k:h:1*', '*:z:*', '?:s:1?', 'k:[st]:5', 'nomatch*'):
            seen, _, _ = full(c, 'MATCH', pattern, count=50)
            res[f'match-{pattern}'] = dict(equal=seen == glob_set(keys0, pattern), size=len(seen))
        for typ in ('string', 'hash', 'list', 'set', 'zset', 'stream', 'STRING', 'nosuchtype'):
            seen, _, _ = full(c, 'TYPE', typ, count=100)
            want = {k for k, t in expected[0].items() if t == typ.lower()}
            res[f'type-{typ}'] = dict(equal=seen == want, size=len(seen))
        seen, _, _ = full(c, 'MATCH', 'k:*:1*', 'TYPE', 'zset', count=3)
        res['match-type-count'] = dict(equal=seen == {k for k in glob_set(keys0, 'k:*:1*') if expected[0][k] == 'zset'})
        c.must('SELECT', 2)
        seen, _, _ = full(c, count=10)
        res['db2'] = dict(equal=seen == set(expected[2]))
        c.must('SELECT', 0)
        errors = {}
        for name, args in (('cursor-abc', ('SCAN', 'abc')), ('cursor-neg', ('SCAN', -1)),
                           ('count0', ('SCAN', 0, 'COUNT', 0)), ('count-neg', ('SCAN', 0, 'COUNT', -1)),
                           ('count-abc', ('SCAN', 0, 'COUNT', 'abc')), ('unknown', ('SCAN', 0, 'FOO')),
                           ('novalues', ('SCAN', 0, 'NOVALUES')), ('match-noarg', ('SCAN', 0, 'MATCH')),
                           ('count-huge', ('SCAN', 0, 'COUNT', 4294967296)),
                           ('cursor-garbage', ('SCAN', 18446744073709551615))):
            r = c.cmd(*args)
            errors[name] = ('ERR ' + str(r)) if isinstance(r, _lib.RespError) else (
                'array' if isinstance(r, list) and len(r) == 2 else repr(r))
        res['errors'] = errors
        mem = {}
        c.must('SET', 'm:int', 12345)
        c.must('SET', 'm:emb', 'x' * 20)
        c.must('SET', 'm:raw', 'y' * 300)
        c.must('SET', 'm:big', 'z' * 70000)
        c.must('SET', 'm:ttl', 'w' * 30, 'EX', 3600)
        c.must('SET', 'm:gone', 'q' * 10, 'PX', 30)
        time.sleep(0.1)
        for key in ('m:int', 'm:emb', 'm:raw', 'm:big', 'm:ttl', 'm:gone', 'k:h:3', 'k:l:3', 'k:t:3',
                    'k:z:3', 'k:x:3', 'missing'):
            mem[key] = dec(c.cmd('MEMORY', 'USAGE', key))
        mem['samples'] = dec(c.cmd('MEMORY', 'USAGE', 'm:raw', 'SAMPLES', 5))
        mem['samples-bad'] = dec(c.cmd('MEMORY', 'USAGE', 'm:raw', 'SAMPLES', 'x'))
        mem['arity'] = dec(c.cmd('MEMORY', 'USAGE'))
        res['memory'] = mem
        res['records_present'] = None
        c.close()
    finally:
        res['returncode'] = srv.stop()
    return res


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--base', required=True, type=Path)
    p.add_argument('--fix', required=True, type=Path)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--cores', default='96-103')
    p.add_argument('--port', type=int, default=22650)
    p.add_argument('--strict', type=int, default=1)
    p.add_argument('--atomic', type=int, default=1)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=True)
    results = {}
    for name, binary in (('base', a.base), ('fix', a.fix)):
        results[name] = run(binary.resolve(), a.port, a.cores, a.output / name, a.strict, a.atomic)
    keys = sorted(set(results['base']) | set(results['fix']))
    diffs = {k: dict(base=results['base'].get(k), fix=results['fix'].get(k))
             for k in keys if k != 'returncode' and results['base'].get(k) != results['fix'].get(k)}
    props = all(v.get('equal', True) for r in results.values() for k, v in r.items()
                if isinstance(v, dict) and 'equal' in v)
    summary = dict(strict=a.strict, atomic=a.atomic, identical=not diffs, properties_hold=props,
                   differences=diffs, clean_exits=all(r['returncode'] == 0 for r in results.values()))
    (a.output / 'result.json').write_text(json.dumps(results, indent=2) + '\n')
    (a.output / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(json.dumps(summary))
    return 0 if (not diffs and props) else 1


if __name__ == '__main__':
    raise SystemExit(main())
