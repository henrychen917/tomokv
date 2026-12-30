#!/usr/bin/env python3
"""Script and function calls inside EXEC see what the commands queued before them did.

SCRIPT and FUNCTION are answered by the connection's worker, EVALSHA and FCALL by the owner of
their keys. Inside EXEC the first ran when the transaction retired, after every keyed child, so
`FUNCTION DELETE lib; FCALL f` ran the deleted function and wrote, `FUNCTION LOAD; FCALL` answered
"Function not found", LOAD REPLACE ran the old body, `SCRIPT LOAD; EVALSHA` answered NOSCRIPT and
`SCRIPT FLUSH; EVALSHA` ran the flushed script. FUNCTION now runs at its place among the children,
and EVALSHA is resolved against what the children before it enter and remove.

Every sequence is sent step by step to Redis 7.4 and to the candidate, each reply compared: the
replies of EXEC, the keys the calls wrote, and what the registry and the script cache hold
afterwards. Then several connections replace their own library and call it in one EXEC, over and
over beside each other: every call must return the version its own transaction has just loaded."""
import argparse
import hashlib
import itertools
from pathlib import Path
import sys
import threading
import traceback

from authfix import Run, Server


def sha(source):
    return hashlib.sha1(source.encode()).hexdigest()


def library(name, step, text):
    return (f"#!lua name={name}\n"
            f"redis.register_function('{name}_inc', function(keys, args) return redis.call('incrby', keys[1], {step}) end)\n"
            f"redis.register_function{{function_name='{name}_say', callback=function(keys, args) return '{text}' end, "
            "flags={'no-writes'}}\n")


LIB, LIB2, OTHER = library('lib', 1, 'one'), library('lib', 1000, 'two'), library('other', 7, 'other')
PLAIN, INCR, BAD = 'return 42', "return redis.call('incr', KEYS[1])", 'return ]'
KEYS = [f'eso:{i}' for i in range(8)]  # owners differ; no call names two keys

# name -> steps. 'EXEC*' is an EXEC that another connection has made fail its WATCH.
CASES = {
    'FUNCTION DELETE before FCALL': [
        ['FUNCTION', 'LOAD', LIB], ['MULTI'], ['FCALL', 'lib_inc', 1, KEYS[0]], ['FUNCTION', 'DELETE', 'lib'],
        ['FCALL', 'lib_inc', 1, KEYS[0]], ['FCALL', 'lib_say', 0], ['FCALL_RO', 'lib_say', 0], ['EXEC'],
        ['GET', KEYS[0]], ['FUNCTION', 'LIST']],
    'FUNCTION LOAD before FCALL': [
        ['MULTI'], ['FCALL', 'lib_say', 0], ['FUNCTION', 'LOAD', LIB], ['FCALL', 'lib_inc', 1, KEYS[1]],
        ['FCALL', 'lib_say', 0], ['FCALL_RO', 'lib_say', 0], ['EXEC'], ['GET', KEYS[1]], ['FCALL', 'lib_say', 0]],
    'FUNCTION FLUSH between FCALLs': [
        ['FUNCTION', 'LOAD', LIB], ['FUNCTION', 'LOAD', OTHER], ['MULTI'], ['FCALL', 'lib_inc', 1, KEYS[2]],
        ['FCALL', 'other_inc', 1, KEYS[3]], ['FUNCTION', 'FLUSH'], ['FCALL', 'lib_inc', 1, KEYS[2]],
        ['FCALL', 'other_inc', 1, KEYS[3]], ['EXEC'], ['MGET', KEYS[2], KEYS[3]], ['FUNCTION', 'LIST']],
    'FUNCTION LOAD REPLACE between FCALLs on eight keys': [
        ['FUNCTION', 'LOAD', LIB], ['MULTI'], *[['FCALL', 'lib_inc', 1, k] for k in KEYS], ['FCALL', 'lib_say', 0],
        ['FUNCTION', 'LOAD', 'REPLACE', LIB2], *[['FCALL', 'lib_inc', 1, k] for k in KEYS], ['FCALL', 'lib_say', 0],
        ['EXEC'], ['MGET', *KEYS], ['FCALL', 'lib_say', 0]],
    'FUNCTION commands in their order': [
        ['MULTI'], ['FUNCTION', 'LIST'], ['FUNCTION', 'LOAD', LIB], ['FUNCTION', 'STATS'], ['FUNCTION', 'LIST'],
        ['FUNCTION', 'LOAD', LIB], ['FUNCTION', 'DELETE', 'lib'], ['FUNCTION', 'DELETE', 'lib'], ['FUNCTION', 'LIST'],
        ['FUNCTION', 'LOAD', 'REPLACE', OTHER], ['FCALL', 'other_say', 0], ['EXEC'], ['FUNCTION', 'LIST']],
    'FUNCTION RESTORE before FCALL': [
        ['FUNCTION', 'LOAD', LIB], ['FUNCTION', 'DUMP'], ['FUNCTION', 'FLUSH'], ['MULTI'], ['FCALL', 'lib_say', 0],
        ['FUNCTION', 'RESTORE', '<dump>'], ['FCALL', 'lib_inc', 1, KEYS[4]], ['FUNCTION', 'RESTORE', '<dump>'],
        ['EXEC'], ['GET', KEYS[4]]],
    'a failed FUNCTION LOAD changes nothing': [
        ['FUNCTION', 'LOAD', LIB], ['MULTI'], ['FUNCTION', 'LOAD', LIB], ['FUNCTION', 'LOAD', "#!lua name=bad\nreturn ]"],
        ['FCALL', 'lib_inc', 1, KEYS[5]], ['EXEC'], ['GET', KEYS[5]]],
    'FUNCTION and writes beside a clean WATCH': [
        ['WATCH', KEYS[6]], ['MULTI'], ['SET', KEYS[6], 5], ['FUNCTION', 'LOAD', LIB], ['FCALL', 'lib_inc', 1, KEYS[6]],
        ['FUNCTION', 'DELETE', 'lib'], ['APPEND', KEYS[6], 'x'], ['EXEC'], ['GET', KEYS[6]], ['FUNCTION', 'LIST']],
    'a failed WATCH runs none of it': [
        ['FUNCTION', 'LOAD', OTHER], ['SCRIPT', 'LOAD', PLAIN], ['WATCH', KEYS[7]], ['MULTI'], ['FUNCTION', 'LOAD', LIB],
        ['FUNCTION', 'DELETE', 'other'], ['SCRIPT', 'FLUSH'], ['SCRIPT', 'LOAD', INCR], ['SET', KEYS[0], 'x'], ['EXEC*'],
        ['FUNCTION', 'LIST'], ['SCRIPT', 'EXISTS', sha(PLAIN), sha(INCR)], ['GET', KEYS[0]]],
    'DISCARD runs none of it': [
        ['MULTI'], ['FUNCTION', 'LOAD', LIB], ['SCRIPT', 'LOAD', PLAIN], ['EVALSHA', sha(PLAIN), 0], ['DISCARD'],
        ['FUNCTION', 'LIST'], ['SCRIPT', 'EXISTS', sha(PLAIN)]],
    'SCRIPT LOAD before EVALSHA': [
        ['MULTI'], ['EVALSHA', sha(PLAIN), 0], ['SCRIPT', 'LOAD', PLAIN], ['EVALSHA', sha(PLAIN), 0],
        ['EVALSHA', sha(PLAIN).upper(), 0], ['EVALSHA_RO', sha(PLAIN), 0], ['SCRIPT', 'LOAD', INCR],
        ['EVALSHA', sha(INCR), 1, KEYS[0]], ['EVALSHA', sha(INCR), 1, KEYS[1]], ['SCRIPT', 'EXISTS', sha(PLAIN), sha(INCR)],
        ['EXEC'], ['MGET', KEYS[0], KEYS[1]], ['EVALSHA', sha(INCR), 1, KEYS[0]]],
    'SCRIPT FLUSH before EVALSHA': [
        ['SCRIPT', 'LOAD', PLAIN], ['SCRIPT', 'LOAD', INCR], ['MULTI'], ['EVALSHA', sha(INCR), 1, KEYS[2]],
        ['EVALSHA', sha(PLAIN), 0], ['SCRIPT', 'FLUSH'], ['EVALSHA', sha(INCR), 1, KEYS[2]], ['EVALSHA', sha(PLAIN), 0],
        ['SCRIPT', 'EXISTS', sha(PLAIN), sha(INCR)], ['EXEC'], ['GET', KEYS[2]], ['EVALSHA', sha(PLAIN), 0]],
    'SCRIPT FLUSH, then EVAL and SCRIPT LOAD enter again': [
        ['SCRIPT', 'LOAD', PLAIN], ['SCRIPT', 'LOAD', INCR], ['MULTI'], ['SCRIPT', 'FLUSH'],
        ['SCRIPT', 'EXISTS', sha(PLAIN), sha(INCR)], ['EVAL', INCR, 1, KEYS[3]], ['EVALSHA', sha(INCR), 1, KEYS[4]],
        ['SCRIPT', 'EXISTS', sha(PLAIN), sha(INCR)], ['SCRIPT', 'LOAD', PLAIN], ['EVALSHA', sha(PLAIN), 0],
        ['SCRIPT', 'EXISTS', sha(PLAIN), sha(INCR)], ['EXEC'], ['MGET', KEYS[3], KEYS[4]],
        ['SCRIPT', 'EXISTS', sha(PLAIN), sha(INCR)], ['EVALSHA', sha(INCR), 1, KEYS[3]]],
    'SCRIPT LOAD, then SCRIPT FLUSH': [
        ['MULTI'], ['SCRIPT', 'LOAD', PLAIN], ['EVAL', INCR, 1, KEYS[5]], ['SCRIPT', 'FLUSH', 'SYNC'],
        ['EVALSHA', sha(PLAIN), 0], ['EVALSHA', sha(INCR), 1, KEYS[5]], ['EXEC'], ['GET', KEYS[5]],
        ['SCRIPT', 'EXISTS', sha(PLAIN), sha(INCR)]],
    'EVALSHA before the EVAL that enters it': [
        ['MULTI'], ['EVALSHA', sha(INCR), 1, KEYS[6]], ['EVAL', INCR, 1, KEYS[6]], ['EVALSHA', sha(INCR), 1, KEYS[7]],
        ['EXEC'], ['MGET', KEYS[6], KEYS[7]]],
    'SCRIPT commands that fail enter and remove nothing': [
        ['SCRIPT', 'LOAD', PLAIN], ['MULTI'], ['SCRIPT', 'LOAD', BAD], ['SCRIPT', 'FLUSH', 'SOMEHOW'],
        ['EVALSHA', sha(PLAIN), 0], ['EVALSHA', sha(BAD), 0], ['EXEC'], ['SCRIPT', 'EXISTS', sha(PLAIN), sha(BAD)]],
    'scripts and functions in one transaction': [
        ['MULTI'], ['FUNCTION', 'LOAD', LIB], ['SCRIPT', 'LOAD', INCR], ['FCALL', 'lib_inc', 1, KEYS[0]],
        ['EVALSHA', sha(INCR), 1, KEYS[0]], ['FUNCTION', 'DELETE', 'lib'], ['SCRIPT', 'FLUSH'],
        ['FCALL', 'lib_inc', 1, KEYS[0]], ['EVALSHA', sha(INCR), 1, KEYS[0]], ['SET', KEYS[1], 'v'], ['EXEC'],
        ['MGET', KEYS[0], KEYS[1]]],
}


def comparable(reply):
    """FUNCTION LIST names the functions of a library in the order of Redis's table, which is
    not that of TomoKV's (by name). Everything else is compared as it comes."""
    if not isinstance(reply, list): return reply
    out = [comparable(item) for item in reply]
    for i in range(1, len(out)):
        if out[i - 1] == b'functions' and isinstance(out[i], list): out[i] = sorted(out[i], key=repr)
    return out


def clean(c):
    for args in (['FLUSHALL'], ['SCRIPT', 'FLUSH'], ['FUNCTION', 'FLUSH']):
        assert c.cmd(*args) == b'OK', args


def sequence(server, steps):
    replies, dump = [], None
    with server.client() as c, server.client() as other:
        clean(other)
        for args in steps:
            if args == ['EXEC*']:
                assert other.cmd('SET', KEYS[7], 'changed') == b'OK'
                args = ['EXEC']
            reply = c.cmd(*[dump if a == '<dump>' else a for a in args])
            if args == ['FUNCTION', 'DUMP']:
                dump, reply = reply, 'a dump'  # each server has its own format
            replies.append(comparable(reply))
    return replies


def compare(run, label, server, reference):
    for name, steps in CASES.items():
        try:
            got = sequence(server, steps)
        except Exception as exc:
            got = [repr(exc)]
        if run.oracle:
            reference[name] = got
            continue
        expected = reference.get(name)
        same = got == expected
        for step, a, b in zip(steps, got, expected or []):
            if a != b:
                print('  ', label, name, 'at', ' '.join(str(x)[:30] for x in step)[:80], ': candidate', str(a)[:150],
                      '; Redis', str(b)[:150], flush=True)
        run.check(f'{label}: {name}', same, True)
    return server.process.poll() is None


def versions(server, worker, rounds, failures):
    """One connection replaces its own library and calls it in the same EXEC, again and again."""
    name = f'ver{worker}'
    try:
        with server.client() as c:
            c.sock.settimeout(20)
            for version in range(1, rounds + 1):
                source = (f"#!lua name={name}\nredis.register_function('{name}_get', function(keys, args) "
                          f"redis.call('set', keys[1], {version}) return {version} end)\n")
                for args in (['MULTI'], ['FUNCTION', 'LOAD', 'REPLACE', source], ['FCALL', f'{name}_get', 1, f'eso:v{worker}'],
                             ['GET', f'eso:v{worker}']):
                    c.cmd(*args)
                reply = c.cmd('EXEC')
                if reply != [name.encode(), version, str(version).encode()]:
                    failures.append((worker, version, reply))
                    return
    except Exception as exc:
        failures.append((worker, repr(exc)))


def logged(run, label, extra):
    """With the append-only file on, the registry change of a FUNCTION child is logged from the
    owner that runs it. After a restart the library is there, and so is what its function wrote."""
    directory = run.path / (label + '-aof-data')
    directory.mkdir()
    extra = extra + ['--appendonly', 'yes', '--appendfsync', 'always']
    with Server(run, label + '-aof', '1s', extra=extra, directory=directory) as server, server.client() as c:
        steps = [['MULTI'], ['FUNCTION', 'LOAD', LIB], ['FCALL', 'lib_inc', 1, KEYS[0]], ['FUNCTION', 'LOAD', OTHER],
                 ['FUNCTION', 'DELETE', 'other'], ['EXEC']]
        run.check(f'{label}: log on: EXEC loads a library and calls it', [c.cmd(*args) for args in steps][-1],
                  [b'lib', 1, b'other', b'OK'])
    with Server(run, label + '-aof-again', '1s', extra=extra, directory=directory) as server, server.client() as c:
        run.check(f'{label}: log on: after a restart the library and its write are there',
                  [c.cmd('FCALL', 'lib_inc', 1, KEYS[0]), c.cmd('FCALL', 'lib_say', 0), c.cmd('FCALL', 'other_say', 0)],
                  [2, b'one', {'error': 'ERR Function not found'}])


def probe(run, label, extra, reference):
    with Server(run, label, '1s', extra=extra) as server:
        if not compare(run, label, server, reference) or run.oracle: return
        with server.client() as c:
            clean(c)
        failures = []
        threads = [threading.Thread(target=versions, args=(server, w, 40, failures)) for w in range(6)]
        for t in threads: t.start()
        for t in threads: t.join(120)
        run.check(f'{label}: six connections, each call returns the version its EXEC loaded',
                  failures or [t.is_alive() for t in threads if t.is_alive()], [])
        run.check(f'{label}: the server runs', server.process.poll(), None)
    logged(run, label, extra)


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
        legs = [None] if oracle else itertools.chain(
            itertools.product(('uring', 'epoll'), (0, 1), (1, 16), (0,)), [('uring', 0, 16, 1), ('epoll', 1, 16, 1)])
        for leg in legs:
            if oracle:
                label, extra = 'redis', []
            else:
                engine, strict, databases, read_local = leg
                args.databases = databases
                label = f'{engine}-strict{strict}-db{databases}-rl{read_local}'
                extra = ['--net-io', engine, '--strict-order', str(strict), '--read-local', str(read_local)]
            try:
                probe(run, label, extra, reference)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed every case', False, True)
        failures += run.finish()
    print(f'exec_script_order: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
