#!/usr/bin/env python3
"""Broad boundaries in both directions, including strings, hash views and MGET.

The forced production schedules cover unfinished reads even when a read-only
broad command has no wire-visible mutation. These live checks use exact keysets
and the destructive boundaries to detect younger reads/writes crossing them.
"""
import argparse
import json
import _lib


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--read-local', type=int, choices=(0, 1), default=1)
    p.add_argument('--databases', type=int, default=1)
    a = p.parse_args()
    c = _lib.Conn('127.0.0.1', a.port)
    admin = _lib.Conn('127.0.0.1', a.port)
    counts = {}
    before = _lib.info(admin, 'stats')
    routes = [('KEYS', ('*',)), ('SCAN', (0, 'COUNT', 100000)), ('DBSIZE', ()),
              ('DBSIZE', ('NOW',)), ('RANDOMKEY', ()), ('FLUSHDB', ()), ('FLUSHALL', ()),
              ('FLUSHDB', ('ASYNC',)), ('FLUSHALL', ('SYNC',)),
              ('SWAPDB', (0, 1 if a.databases > 1 else 0)), ('INFO', ('keyspace',)),
              ('CONFIG', ('GET', 'maxmemory')), ('CONFIG', ('SET', 'maxmemory', 0)),
              ('DEBUG', ('REHASH-STATE',)), ('DEBUG', ('BORROWCOUNT',)),
              ('MEMORY', ('STATS',)), ('OBJECT', ('HELP',)), ('XINFO', ('HELP',)),
              ('XGROUP', ('HELP',)), ('EVAL', ('return 1', 0, 'argument-is-not-a-key')),
              ]
    try:
        for name, args in routes:
            label = ' '.join(map(str, (name, *args)))
            for trial in range(32):
                admin.must('FLUSHALL')
                admin.must('SET', 'rl12:s', 'string')
                admin.must('HSET', 'rl12:h', 'f', 'hash')
                for _ in range(3):
                    assert c.must('GET', 'rl12:s') == b'string'
                    assert c.must('HGET', 'rl12:h', 'f') == b'hash'
                # Plain DBSIZE intentionally reports batch-published counts.
                # Keep its key count stable and test its ordering in the forced
                # fixture; DBSIZE NOW separately checks insertion visibility.
                sampled_size = name == 'DBSIZE' and not args
                older_key = 'rl12:s' if sampled_size else 'rl12:older'
                older_value = 'prior' if sampled_size else 'older'
                commands = [('GET', 'rl12:s'), ('HGET', 'rl12:h', 'f'),
                            ('MGET', 'rl12:s'), ('SET', older_key, older_value),
                            (name, *args), ('GET', 'rl12:s'), ('HGET', 'rl12:h', 'f'),
                            ('SET', 'rl12:younger', 'younger'), ('HSET', 'rl12:younghash', 'f', 'young'),
                            ('MGET', 'rl12:younger'), ('HGET', 'rl12:younghash', 'f')]
                c.raw(b''.join(_lib.encode(*cmd) for cmd in commands))
                replies = [c.read() for _ in commands]
                assert replies[:4] == [b'string', b'hash', [b'string'], b'OK'], ('older commands crossed broad', label, replies)
                clears = name.startswith('FLUSH') or (name == 'SWAPDB' and a.databases > 1)
                assert replies[5:7] == ([None, None] if clears else [b'prior' if sampled_size else b'string', b'hash']), ('younger reads crossed broad', label, replies)
                assert replies[7:] == [b'OK', 1, [b'younger'], b'young'], ('younger writes crossed broad', label, replies)
                broad = replies[4]
                keys = {b'rl12:s', b'rl12:h', b'rl12:older'}
                if name == 'KEYS':
                    assert set(broad) == keys, ('broad keyset crossed older/younger writes', label, broad)
                elif name == 'SCAN':
                    assert isinstance(broad, list) and len(broad) == 2 and set(broad[1]) <= keys, (label, broad)
                elif name == 'DBSIZE':
                    assert broad == (2 if sampled_size else 3), (label, broad)
                elif name == 'RANDOMKEY':
                    assert broad in keys, (label, broad)
                elif name.startswith('FLUSH') or name == 'SWAPDB':
                    assert broad == b'OK', (label, broad)
                else:
                    assert not isinstance(broad, _lib.RespError), (label, broad)
                counts[label] = counts.get(label, 0) + 1
        after = _lib.info(admin, 'stats')
        delta = {k: int(after.get(k, 0)) - int(before.get(k, 0))
                 for k in ('read_local_hits', 'read_local_hash_hits')}
        if a.read_local:
            assert min(delta.values()) > 0, ('NOT-ARMED: string/hash local reads absent', delta)
        else:
            assert max(delta.values()) == 0, ('read-local-zero unexpectedly armed', delta)
        assert len(counts) == len(routes) and min(counts.values()) == 32, counts
        print(json.dumps(dict(status='PASS', checks=counts, counters=delta)))
    finally:
        c.close()
        admin.close()


if __name__ == '__main__':
    main()
