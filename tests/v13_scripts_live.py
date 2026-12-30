#!/usr/bin/env python3
"""Card Scripts on live workers: the script cache, function libraries under memory pressure and the
private copies of cross-owner scripts. tests/v13_scripts_unit.cc holds the directed schedules.

    python3 tests/v13_scripts_live.py --binary build/tomokv --output /path/new --port 23910 --cores 72-83
"""
import hashlib
import resource
import time

from _lib import RespError, cross_owner_pair, info_int, shards_of, wait_until
from v13_live import main

OOM = RespError("OOM command not allowed when used memory > 'maxmemory'.")


def sha(text):
    return hashlib.sha1(text.encode()).hexdigest()


def pipeline(conn, commands):
    for command in commands:
        conn.send(*command)
    return [conn.read() for _ in commands]


def worker_keys(conn):
    """One key per worker, so that a script reaches every interpreter."""
    names = [f'worker:{i}' for i in range(512)]
    owners = {}
    for name, (_, owner) in zip(names, shards_of(conn, names)):
        owners.setdefault(owner, name)
    return list(owners.values())


def eviction(srv):
    """Redis 7.4's rule: 500 EVAL scripts, the least recently used one leaves, SCRIPT LOAD is exempt."""
    conn = srv.conn()
    conn.must('SCRIPT', 'FLUSH')
    conn.must('CONFIG', 'RESETSTAT')
    for i in range(1, 501):
        assert conn.must('EVAL' if i % 2 else 'EVAL_RO', f'return {i}', 0) == i
    conn.must('EVAL', 'return 1', 0)
    assert conn.must('EVALSHA', sha('return 2').upper(), 0) == 2
    conn.must('EVAL', 'return 1000', 0)
    kept = pipeline(conn, [('EVALSHA', sha(f'return {i}'), 0) for i in (1, 2, 3, 4, 500, 1000)])
    assert kept == [1, 2, RespError('NOSCRIPT No matching script. Please use EVAL.'), 4, 500, 1000], kept
    assert info_int(conn, 'stats', 'evicted_scripts') == 1
    assert info_int(conn, 'memory', 'number_of_cached_scripts') == 500
    # A script that is loaded, before or after EVAL ran it, stays.
    for i in (5, 2001):
        assert conn.must('SCRIPT', 'LOAD', f'return {i}').decode() == sha(f'return {i}')
    for i in range(3000, 4000):
        conn.must('EVAL', f'return {i}', 0)
    assert conn.must('SCRIPT', 'EXISTS', *[sha(f'return {i}') for i in (1, 5, 2001, 3999)]) == [0, 1, 1, 1]
    assert info_int(conn, 'memory', 'number_of_cached_scripts') == 502
    conn.must('CONFIG', 'RESETSTAT')
    assert info_int(conn, 'stats', 'evicted_scripts') == 0


def idle_workers(srv):
    """Workers that run nothing more let go of flushed scripts and deleted libraries."""
    conn = srv.conn()
    keys = worker_keys(conn)
    load = ('#!lua name=big\nlocal t={} for i=1,20000 do t[i]=i..KEYSPACE end\n'
            "redis.register_function('big', function() return #t end)").replace('KEYSPACE', "'x'")
    conn.must('FUNCTION', 'LOAD', load.replace('20000', '1'))
    pipeline(conn, [('EVAL', 'return 1', 1, key) for key in keys] + [('FCALL', 'big', 1, key) for key in keys])

    def allocated():
        return info_int(conn, 'memory', 'allocator_allocated')
    small = allocated()
    for n in range(300):
        body = f"local t={{{','.join(str(i + n) for i in range(300))}}} return #t"
        assert pipeline(conn, [('EVAL', body, 1, key) for key in keys]) == [300] * len(keys)
    conn.must('FUNCTION', 'LOAD', 'REPLACE', load)
    assert pipeline(conn, [('FCALL', 'big', 1, key) for key in keys]) == [20000] * len(keys)
    large = allocated()
    conn.must('SCRIPT', 'FLUSH')
    conn.must('FUNCTION', 'FLUSH')
    left = []

    def settled():
        left.append(allocated())
        return left[-1] - small < (large - small) / 10
    assert wait_until(settled, 10, 0.1), (len(keys), small, large, left[-1])


def libraries_under_pressure(srv):
    """FUNCTION LOAD and RESTORE get one answer, sent on their own or queued."""
    conn = srv.conn()
    conn.must('FUNCTION', 'FLUSH')
    source = "#!lua name=lib\nredis.register_function('f', function() return %d end)"
    conn.must('FUNCTION', 'LOAD', source % 1)
    dump = conn.must('FUNCTION', 'DUMP')
    held = info_int(conn, 'server', 'function_library_bytes')
    assert held > 100_000, held
    try:
        conn.must('SET', 'data', 'x')
        conn.must('CONFIG', 'SET', 'maxmemory', 1)
        for command in (('FUNCTION', 'LOAD', 'REPLACE', source % 2), ('FUNCTION', 'RESTORE', dump, 'FLUSH')):
            assert conn.cmd(*command) == OOM
            conn.must('MULTI')
            assert conn.cmd(*command) == OOM
            assert 'EXECABORT' in str(conn.cmd('EXEC'))
        # Room for the dataset and what is loaded, but not for this library in every interpreter.
        conn.must('CONFIG', 'SET', 'maxmemory', held + 2_000_000)
        large = '#!lua name=lib\n--' + 'x' * 900_000 + '\nlocal t={} for i=1,9000 do t[i]=i..\'x\' end ' \
            "redis.register_function('f', function() return #t end)"
        assert conn.cmd('FUNCTION', 'LOAD', 'REPLACE', large) == OOM
        conn.must('MULTI')
        assert conn.must('FUNCTION', 'LOAD', 'REPLACE', large) == b'QUEUED'
        assert conn.must('EXEC') == [OOM]
        assert conn.must('FCALL', 'f', 0) == 1
        assert info_int(conn, 'server', 'function_library_bytes') == held
        conn.must('CONFIG', 'SET', 'maxmemory', 1)
        assert conn.must('FUNCTION', 'DELETE', 'lib') == b'OK'
        assert info_int(conn, 'server', 'function_library_bytes') == 0
    finally:
        conn.must('CONFIG', 'SET', 'maxmemory', 0)


def private_copies(srv):
    """A cross-owner script copies what memory allows, and one that is refused changes nothing."""
    conn = srv.conn()
    a, b = cross_owner_pair(conn, 'copies')[:2]
    size = 2 * 1024 * 1024 + 1
    conn.must('MSET', a, 'A' * size, b, 'B' * size)
    assert conn.must('EVAL', "local v=redis.call('GET',KEYS[2]) redis.call('SET',KEYS[1],'changed') return #v",
                     2, a, b) == size
    assert conn.must('GET', a) == b'changed'
    grow = "for i=1,#KEYS do redis.call('SET',KEYS[i],string.rep('x',ARGV[1])) end return 1"
    before = info_int(conn, 'stats', 'script_group_aborts_oom')
    conn.must('MSET', a, 'a', b, 'b')
    try:
        conn.must('CONFIG', 'SET', 'maxmemory', 4 * 1024 * 1024)
        refused = conn.cmd('EVAL', grow, 2, a, b, 3 * 1024 * 1024)
        assert refused == RespError('ERR cross-shard script workbench limit exceeded'), refused
        assert conn.must('MGET', a, b) == [b'a', b'b']
        assert info_int(conn, 'stats', 'script_group_aborts_oom') == before + 1
    finally:
        conn.must('CONFIG', 'SET', 'maxmemory', 0)
    assert conn.must('EVAL', grow, 2, a, b, 3 * 1024 * 1024) == 1
    assert [conn.must('STRLEN', k) for k in (a, b)] == [3 * 1024 * 1024] * 2
    conn.must('DEL', a, b)


def slow_native_calls(srv):
    """SCRIPT KILL reaches a script that spends its time inside single native calls. The first look
    comes after 1,000 instructions, thus after hundreds of calls. From then on they are counted."""
    conn, killer = srv.conn(), srv.conn()
    conn.must('CONFIG', 'SET', 'busy-reply-threshold', 20)
    try:
        begun = time.monotonic()
        conn.send('EVAL', "while true do local v=string.rep('x',2000000) end", 0)
        assert wait_until(lambda: 'BUSY' in str(killer.cmd('PING')), 20, 0.002), 'never busy'
        busy = time.monotonic()
        assert killer.must('SCRIPT', 'KILL') == b'OK'
        assert 'Script killed by user' in str(conn.read())
        killed = time.monotonic()
        assert killed - busy < (busy - begun) / 5, (busy - begun, killed - busy)
        assert conn.must('PING') == b'PONG' and killer.must('EVAL', 'return 7', 0) == 7
    finally:
        killer.must('CONFIG', 'SET', 'busy-reply-threshold', 5000)


def deep_patterns(srv):
    """A pattern too long for the stack of its worker fails its script. Redis 7.4 crashes on it."""
    conn, other = srv.conn(), srv.conn()
    stack = resource.getrlimit(resource.RLIMIT_STACK)[0]
    stack = 2 << 20 if stack == resource.RLIM_INFINITY else stack  # what glibc gives a thread
    # An item takes 48 bytes of it here, and at least a return address and a saved register anywhere.
    fits, far = stack // 64, stack // 16
    match = "return #string.match(string.rep('a',%s[1]),string.rep('a?',%s[1]))"
    body = "redis.call('SET',KEYS[1],ARGV[1]) " + match % ('ARGV', 'ARGV')
    conn.must('FUNCTION', 'LOAD', 'REPLACE', "#!lua name=deep\nredis.register_function('deep', "
              'function(keys,args) %s end)' % (match % ('args', 'args')))
    for key in worker_keys(conn):
        for command in (('EVAL', body, 1, key), ('FCALL', 'deep', 1, key)):
            assert conn.must(*command, fits) == fits
            refused = conn.cmd(*command, far)
            assert 'pattern too complex' in str(refused), refused
            assert conn.must(*command, 7) == 7 and other.must(*command, 8) == 8
        conn.must('MULTI')
        for command in (('SET', key, 1), ('EVAL', body, 1, key, far), ('INCR', key), ('FCALL', 'deep', 1, key, far),
                        ('EVAL', body, 1, key, 7), ('INCR', key)):
            assert conn.must(*command) == b'QUEUED'
        replies = conn.must('EXEC')
        assert [replies[i] for i in (0, 2, 4, 5)] == [b'OK', far + 1, 7, 8], replies
        assert all('pattern too complex' in str(replies[i]) for i in (1, 3)), replies
        assert other.must('GET', key) == b'8'
    a, b = cross_owner_pair(conn, 'deep')[:2]
    refused = conn.cmd('EVAL', "redis.call('SET',KEYS[2],'v') " + body, 2, a, b, far)
    assert 'pattern too complex' in str(refused), refused
    assert other.must('MGET', a, b) == [str(far).encode(), b'v']


def groups(args):
    return [('scripts', [eviction, idle_workers, libraries_under_pressure, private_copies,
                         slow_native_calls, deep_patterns], [], None)]


if __name__ == '__main__':
    raise SystemExit(main('v13_scripts_live', __doc__, groups))
