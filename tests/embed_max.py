#!/usr/bin/env python3
"""`embed-max`: how long a string may be to be stored in its key's object (audit STORE.15).

It was the constant 1,024 beside a test that could never refuse. Now it is a setting: every value of
it gives the same replies as Redis 7.4 for every command that writes, changes or moves a string, the
encoding follows the length and the setting that held when the value was built, a change at run time
leaves what is there where it is, and nothing that is saved depends on it."""
import argparse
import hashlib
from pathlib import Path
import sys
import time
import traceback

from authfix import Resp, Run, Server, is_error
from memory_budget import KB, legs, pipeline

KEYS = (1, 16, 255)
DEBUG = ['--enable-debug-command', 'yes']


def value(n, seed):
    text = b'v' + hashlib.sha256(b'%d:%d' % (n, seed)).hexdigest().encode()  # never a number
    return (text * (n // len(text) + 1))[:n]


def commands(key, n, ttl):
    """Every way in which a string of n bytes is written, changed in place, given a new header or moved."""
    v, other, copy = value(n, 1), value(n, 2), key + b'#c'
    ex = ('EX', 100000) if ttl else ()
    return [('SET', key, v, *ex), ('GET', key), ('STRLEN', key), ('GETRANGE', key, -7, -1),
            ('SET', key, other, *ex), ('GET', key), ('SET', key, v, 'KEEPTTL'), ('GET', key),
            ('GETSET', key, other), ('GET', key), ('SET', key, value(max(n - 1, 0), 3)), ('GET', key),
            ('PEXPIRE', key, 90000000), ('GET', key), ('PERSIST', key), ('GET', key),
            ('SETEX', key, 1000, v), ('MSET', key, other, copy, v), ('MGET', key, copy),
            ('MULTI',), ('SET', key, v), ('GET', key), ('EXEC',), ('GET', key),
            ('RENAME', key, copy), ('EXISTS', key), ('COPY', copy, key), ('GET', key),
            ('EVAL', "redis.call('SET', KEYS[1], ARGV[1]) return redis.call('GET', KEYS[1])", 1, key, other),
            ('SETRANGE', key, 1, 'ZZ'), ('GET', key), ('APPEND', key, 'tail'), ('GET', key),
            ('SET', key, v), ('SETBIT', key, 8 * n + 3, 1), ('GET', key), ('SETNX', copy, 'no'),
            ('DEL', key, copy)]


def replies(c, embed_max):
    sizes = sorted({0, 1, 7, 8, 44, 45, 1023, 1024, 1025, 2047, 2048, 4096, 20000} |
                   {max(embed_max + d, 0) for d in (-1, 0, 1)})
    out = []
    for n in sizes:
        for length in KEYS:
            for ttl in (False, True):
                key = (b'%d.%d.' % (n, ttl) + b'k' * length)[-length:] if length > 12 else b'k' * length
                batch = commands(key, n, ttl)
                out += zip(((n, length, ttl, command[0]) for command in batch), pipeline(c, batch, 60))
    return out


def same_replies(run, label, c, oracle, embed_max):
    different = [(what, ours, theirs) for (what, ours), (_, theirs) in
                 zip(replies(c, embed_max), replies(oracle, embed_max)) if ours != theirs]
    run.check(f'{label}: replies that differ from Redis at embed-max {embed_max}',
              [(what, str(ours)[:40], str(theirs)[:40]) for what, ours, theirs in different[:3]], [])


def encoding(c, key):
    return c.cmd('OBJECT', 'ENCODING', key)


def layouts(run, label, c, embed_max):
    """OBJECT ENCODING: embstr up to embed-max, raw above it, whichever command built the value."""
    def writes(n):
        v = value(n, 4)
        yield 'SET', [('SET', 'e', v)]
        yield 'SET over a longer one', [('SET', 'e', value(n + 5000, 5)), ('SET', 'e', v)]
        yield 'SET over APPEND', [('SET', 'e', 'x'), ('APPEND', 'e', value(n, 6)), ('SET', 'e', v)]
        yield 'SET EX', [('SET', 'e', v, 'EX', 1000)]
        yield 'EXPIRE', [('SET', 'e', v), ('EXPIRE', 'e', 1000)]
        yield 'MSET', [('MSET', 'e', v, 'f', v)]
        yield 'EXEC', [('MULTI',), ('SET', 'e', v), ('EXEC',)]
        yield 'EXEC over APPEND', [('SET', 'e', 'x'), ('APPEND', 'e', v[1:]), ('MULTI',), ('SET', 'e', v), ('EXEC',)]
        yield 'COPY', [('SET', 'f', v), ('COPY', 'f', 'e', 'REPLACE')]
        yield 'EVAL', [('EVAL', "return redis.call('SET', KEYS[1], ARGV[1])", 1, 'e', v)]

    wrong = []
    for n in sorted({0, 1, 64, 1024, 1025, 3000} | {max(embed_max + d, 0) for d in (-1, 0, 1)}):
        for name, steps in writes(n):
            c.cmd('DEL', 'e', 'f')
            pipeline(c, steps)
            if encoding(c, 'e') != (b'embstr' if n <= embed_max else b'raw'):
                wrong.append((name, n, encoding(c, 'e')))
    run.check(f'{label}: layouts by length at embed-max {embed_max}', wrong, [])


def live(run, label, c):
    """CONFIG SET decides for the values that come. What is there keeps its place and stays readable."""
    keep = {f'old:{n}': value(n, 7) for n in (1, 64, 500, 1024, 1025, 6000)}
    pipeline(c, [('SET', k, v) for k, v in keep.items()])
    before = {k: encoding(c, k) for k in keep}
    for setting, want in ((0, b'raw'), (500, b'embstr'), (499, b'raw'), ('4kb', b'embstr')):
        run.check(f'{label}: CONFIG SET embed-max {setting}', c.cmd('CONFIG', 'SET', 'embed-max', setting), b'OK')
        run.check(f'{label}: and CONFIG GET',
                  c.cmd('CONFIG', 'GET', 'embed-max')[1], b'4096' if setting == '4kb' else b'%d' % setting)
        run.check(f'{label}: what was there keeps its place at {setting}', {k: encoding(c, k) for k in keep}, before)
        run.check(f'{label}: and can be read at {setting}', pipeline(c, [('GET', k) for k in keep]), list(keep.values()))
        c.cmd('SET', 'now', value(500, 8))
        run.check(f'{label}: a value of 500 bytes written at {setting}', encoding(c, 'now'), want)
        c.cmd('SET', 'now', value(500, 9))  # the same length again: in place, or not, as the setting says
        run.check(f'{label}: and written again', (encoding(c, 'now'), c.cmd('GET', 'now')), (want, value(500, 9)))
    c.cmd('CONFIG', 'SET', 'embed-max', 1024)
    for bad in (-1, 4294967296, 'much', ''):
        run.check(f'{label}: CONFIG SET embed-max {bad!r}', c.cmd('CONFIG', 'SET', 'embed-max', bad),
                  lambda r: is_error(r, 'ERR CONFIG SET failed') if bad != '' else r == b'OK')
        c.cmd('CONFIG', 'SET', 'embed-max', 1024)


def lent(run, label, port, c):
    """A long value that lives with its key is lent to the reply like one with a block of its own: a reader that
    is slow gets it whole although the key is written, given a deadline or deleted meanwhile."""
    c.cmd('CONFIG', 'SET', 'embed-max', 300000)
    big = value(200000, 10)
    changes = {'SET': ('SET', 'big', value(200000, 11)), 'APPEND': ('APPEND', 'big', 'x'), 'DEL': ('DEL', 'big'),
               'EXPIRE': ('EXPIRE', 'big', 1000), 'FLUSHALL': ('FLUSHALL',)}
    for name, change in changes.items():
        c.cmd('SET', 'big', big)
        run.check(f'{label}: 200,000 bytes live with their key', encoding(c, 'big'), b'embstr')
        with Resp(port) as slow:
            slow.sock.settimeout(20)
            slow.sock.sendall(b'*2\r\n$3\r\nGET\r\n$3\r\nbig\r\n' * 40)
            time.sleep(.05)
            c.cmd(*change)
            c.cmd('SET', 'other', value(200000, 12))
            got = [slow.read() for _ in range(40)]
        run.check(f'{label}: 40 slow GETs beside {name}: replies that are neither the old value nor a later one',
                  sum(1 for g in got if g not in (big, c.cmd('GET', 'big'), value(200000, 11), big + b'x', None)), 0)
        run.check(f'{label}: the first of them is the old value', got[0] == big, True)
    c.cmd('CONFIG', 'SET', 'embed-max', 1024)


def saved(run, label, extra):
    """Written at one setting and loaded at another, from a snapshot and from a log."""
    lengths = (0, 1, 64, 65, 1024, 1025, 6000, 6001)
    data = {f's:{n}': value(n, 13) for n in lengths}
    for how in ('snapshot', 'log'):
        name = f'{label}-{how}'
        log = ['--appendonly', 'yes'] if how == 'log' else []
        directory = run.path / (name + '-data')
        for turn, (now, ) in enumerate(((0,), (6000,), (64,), (1024,))):
            if turn: data[f't:{turn}'] = value(700 + turn, 14)
            with Server(run, f'{name}-{turn}', '1s', extra=[*extra, *log, '--embed-max', str(now)],
                        directory=directory) as server, server.client() as c:
                c.sock.settimeout(30)
                until = time.monotonic() + 10
                while is_error(c.cmd('GET', 's:1'), 'LOADING') and time.monotonic() < until: time.sleep(.05)
                if turn:
                    old = [k for k in data if k != f't:{turn}']
                    run.check(f'{name}: loaded at embed-max {now}', pipeline(c, [('GET', k) for k in old]),
                              [data[k] for k in old])
                    run.check(f'{name}: laid out as at embed-max {now}', [k for k in old if encoding(c, k) != (
                        b'embstr' if len(data[k]) <= now else b'raw')], [])
                pipeline(c, [('SET', k, v) for k, v in data.items()])
                if how == 'snapshot': run.check(f'{name}: SAVE', c.cmd('SAVE'), b'OK')


def rewritten(run, extra):
    conf = run.conf('rewrite', 'embed-max 2kb\n')
    for turn, (expected, then) in enumerate(((2048, 77), (77, 0), (0, 1024))):
        with Server(run, f'rewrite-{turn}', '1s', conf=conf, extra=extra) as server, server.client() as c:
            run.check(f'embed-max from the file, start {turn + 1}', c.cmd('CONFIG', 'GET', 'embed-max'),
                      [b'embed-max', b'%d' % expected])
            c.cmd('SET', 'a', value(max(expected, 1), 15))
            run.check(f'and in use, start {turn + 1}', encoding(c, 'a'), b'embstr' if expected else b'raw')
            c.cmd('CONFIG', 'SET', 'embed-max', then)
            run.check('CONFIG REWRITE', c.cmd('CONFIG', 'REWRITE'), b'OK')
    for bad, text in ((['--embed-max', '-1'], 'embed-max'), (['--embed-max', 'x'], 'embed-max'),
                      (['--embed-budget', '25'], '--embed-max')):
        with Server(run, 'refused' + bad[1] + bad[0], '1s', extra=[*extra, *bad], refusal=True) as server:
            run.check(f'{" ".join(bad)} is refused at start', server.booted, False)
            run.check('and says what is right', text in (server.path / 'server.log').read_text(), True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default='all', help='all, or one of: ' + ' '.join(n for n, _ in legs()))
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    args.databases = 16
    run = Run(args, args.binary)
    # The oracle answers on the next port, beside each leg.
    beside = argparse.Namespace(**{**vars(args), 'port': args.port + 1})
    with Server(Run(beside, args.oracle, True), 'redis', '1s', extra=['--save', '']) as theirs, theirs.client() as oracle:
        oracle.sock.settimeout(60)
        for label, extra in legs():
            if args.legs not in ('all', label): continue
            args.databases = 1 if 'db1' in label else 16
            try:
                with Server(run, label, '1s', extra=[*extra, *DEBUG]) as server, server.client() as c:
                    c.sock.settimeout(60)
                    for embed_max in (1024, 0, 64, 5000):
                        assert c.cmd('CONFIG', 'SET', 'embed-max', embed_max) == b'OK'
                        layouts(run, label, c, embed_max)
                        same_replies(run, label, c, oracle, embed_max)
                    assert c.cmd('CONFIG', 'SET', 'embed-max', 1024) == b'OK'
                    live(run, label, c)
                    lent(run, label, server.port, c)
                saved(run, label, extra)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        args.databases = 16
        rewritten(run, [])
    failures = run.finish()
    print(f'embed_max: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
