#!/usr/bin/env python3
"""Work that transactions and scripts did although no command asked for it, one case per repair.

ring    an EXEC wakes its owners when something changed for them, not at every visit
gate    a connection that once used MULTI reads like one that never did
flags   what a library declares about its functions holds on every worker at once
spread  scripts and functions without a key run on the worker of their connection
spares  the blocks that transactions keep for reuse go back once nobody uses them
place   an EXEC of one owner edits its values where they are; replies and effects are Redis's
once    a string that grows is written once, into its final block

Counters, memory and user instructions are compared, never times. `place` also sends every sequence to Redis 7.4."""
import argparse
from pathlib import Path
import signal
import subprocess
import sys
import threading
import time
import traceback

from authfix import Run, Server


def info(c, section='everything'):
    text = c.cmd('INFO', section).decode(errors='replace')
    return dict(line.split(':', 1) for line in text.split('\r\n') if ':' in line)


def delta(c, field, work):
    before = int(info(c).get(field, 0))
    work()
    return int(info(c).get(field, 0)) - before


def execute(c, *commands):
    c.cmd('MULTI')
    for args in commands:
        reply = c.cmd(*args)
        assert reply == b'QUEUED', (args, reply)
    return c.cmd('EXEC')


def ring(run, label, server, extra):
    with server.client() as c:
        rounds = 50
        commands = [('INCR', f'ring:{i}') for i in range(64)]
        skips = delta(c, 'exec_wave_bell_skips', lambda: [execute(c, *commands) for _ in range(rounds)])
        run.check(f'{label}: {skips} suppressed wakes in {rounds} EXECs of 64 commands; at most one per command',
                  skips <= rounds * 64, True)


def instructions(server, work, units):
    """User instructions of the server for one unit of work, the least of three runs."""
    best = None
    for _ in range(3):
        perf = subprocess.Popen(['perf', 'stat', '-x,', '-e', 'instructions:u', '-p', str(server.process.pid)],
                                stderr=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True)
        time.sleep(.3)
        work()
        perf.send_signal(signal.SIGINT)
        text = perf.communicate(timeout=20)[1]
        count = [int(line.split(',')[0]) for line in text.splitlines() if 'instructions' in line and line[0].isdigit()]
        assert count, ('perf counts nothing', text)
        best = min(count + ([best] if best else []))
    return best / units


def gate(run, label, server, extra):
    rounds, width = 400, 16
    for name, frame, answer in (('GET', b'*2\r\n$3\r\nGET\r\n$4\r\ngate\r\n', b'$1\r\nv\r\n'),
                                ('SET', b'*3\r\n$3\r\nSET\r\n$4\r\ngate\r\n$1\r\nv\r\n', b'+OK\r\n')):
        cost = []
        for used in (False, True):
            conns = [server.client() for _ in range(8)]
            conns[0].cmd('SET', 'gate', 'v')
            if used:
                for c in conns:
                    execute(c, ('PING',)); c.cmd('WATCH', 'gate'); c.cmd('UNWATCH'); c.cmd('MULTI'); c.cmd('DISCARD')
            def work():
                for _ in range(rounds):
                    for c in conns: c.sock.sendall(frame * width)
                    for c in conns: assert len(c.file.read(len(answer) * width)) == len(answer) * width
            cost.append(instructions(server, work, rounds * width * len(conns)))
            for c in conns: c.__exit__()
        run.check(f'{label}: {name} on a new connection {cost[0]:.0f} instructions, on one that used MULTI and WATCH {cost[1]:.0f}',
                  cost[1] < cost[0] * 1.08, True)


def flags(run, label, server, extra):
    """Each worker remembers what a function declares. A library loaded again must end that at once."""
    conns = {}
    kept = [server.client() for _ in range(64)]
    for x in kept: conns.setdefault(x.cmd('DEBUG', 'IO-THREAD'), x)
    wrong = []
    for i in range(40):
        reads = i % 2 == 0
        declared = ", flags={'no-writes'}" if reads else ''
        kept[0].cmd('FUNCTION', 'LOAD', 'REPLACE', "#!lua name=flags\nredis.register_function{function_name='flags_one', "
                    f"callback=function() return {i} end{declared}}}")
        for worker, x in conns.items():
            reply = x.cmd('FCALL_RO', 'flags_one', 0), x.cmd('FCALL', 'flags_one', 0)
            if reply[1] != i or (reply[0] == i) != reads: wrong.append((i, worker, reply))
    kept[0].cmd('FUNCTION', 'FLUSH')
    wrong += [r for x in conns.values() if (r := x.cmd('FCALL', 'flags_one', 0)) != {'error': 'ERR Function not found'}]
    run.check(f'{label}: flags of a function on {len(conns)} workers over 40 loads', (len(conns) > 1, wrong[:3]), (True, []))
    for x in kept: x.__exit__()


def thread_ops(c):
    rows = [line.split() for line in c.cmd('DEBUG', 'LBSIGNALS').decode().splitlines()]
    out = {}
    for f in rows:
        if f and f[0] == 'thread': out[int(f[1])] = int(f[6])
    return out


def spread(run, label, server, extra):
    conns = {}
    kept = []
    with server.client() as c:
        workers = set(thread_ops(c))
        for _ in range(256):
            x = server.client()
            kept.append(x)
            conns.setdefault(x.cmd('DEBUG', 'IO-THREAD'), x)
            if len(conns) == len(workers): break
        library = "#!lua name=spread\nredis.register_function('spread_one', function() return 1 end)"
        c.cmd('FUNCTION', 'LOAD', 'REPLACE', library)
        for name, args in (('EVAL', ('EVAL', 'return 1', 0)), ('FCALL', ('FCALL', 'spread_one', 0)),
                           ('FCALL in EXEC', None)):
            time.sleep(.2)
            before = thread_ops(c)
            for x in conns.values():
                for _ in range(200):
                    reply = x.cmd(*args) if args else execute(x, ('FCALL', 'spread_one', 0))
                    assert reply in (1, [1]), reply
            time.sleep(.2)
            after = thread_ops(c)
            work = [after[t] - before[t] for t in after]
            run.check(f'{label}: keyless {name} from {len(conns)} workers, work of each: {work}',
                      len(conns) > 1 and max(work) * len(work) < 1.5 * sum(work), True)
        # One connection: what it sent before is seen by what it sends next.
        x = next(iter(conns.values()))
        text = [('SET', 'spread:k', 0)]
        for i in range(1, 40):
            text += [('EVAL', "return redis.call('incr', KEYS[1])", 1, 'spread:k'),
                     ('EVAL', "return redis.call('get', 'spread:k')", 0)]
        def frame(args):
            args = [str(a).encode() for a in args]
            return b'*%d\r\n' % len(args) + b''.join(b'$%d\r\n%s\r\n' % (len(a), a) for a in args)
        x.sock.sendall(b''.join(map(frame, text)))
        replies = [x.read() for _ in text]
        ordered = all(isinstance(r, dict) or r == str(i // 2 + 1).encode()
                      for i, r in enumerate(replies[1:]) if i % 2)
        run.check(f'{label}: keyless scripts keep their place in a pipeline', ordered, True)
    for x in kept: x.__exit__()


def spares(run, label, server, extra):
    with server.client() as c:
        c.sock.settimeout(20)
        payload = b''.join((b'*1\r\n$5\r\nMULTI\r\n', b'*3\r\n$3\r\nSET\r\n$8\r\nspares:k\r\n$100\r\n' + b'x' * 100 + b'\r\n',
                            b'*3\r\n$3\r\nSET\r\n$8\r\nspares:j\r\n$100\r\n' + b'y' * 100 + b'\r\n',
                            b'*1\r\n$4\r\nEXEC\r\n')) * 100
        c.cmd('SET', 'spares:k', 'x' * 100); c.cmd('SET', 'spares:j', 'y' * 100)
        start, peak = int(info(c)['used_memory']), 0
        for _ in range(300):
            c.sock.sendall(payload)
            for _ in range(400): c.read()
        peak = int(info(c)['used_memory'])
        deadline = time.monotonic() + 10
        while (now := int(info(c)['used_memory'])) > start + 65536 and time.monotonic() < deadline: time.sleep(.25)
        run.check(f'{label}: used_memory {start} before, {peak} after 30000 EXECs, {now} at rest', now <= start + 65536, True)


BIG = 1 << 20
CASES = {
    'strings': [('SETBIT', 'K', 7, 1), ('SETBIT', 'K', 9, 1), ('GET', 'K'), ('SETRANGE', 'K', 30, 'tail'), ('APPEND', 'K', 'x'),
                ('STRLEN', 'K'), ('GET', 'K'), ('GETSET', 'K', '41'), ('INCR', 'K'), ('INCRBYFLOAT', 'K', '0.5'), ('GET', 'K'),
                ('GETDEL', 'K'), ('GET', 'K')],
    'a large string, read between its changes': [('SETRANGE', 'K', BIG, 'end'), ('GET', 'K'), ('SETBIT', 'K', 0, 1), ('GET', 'K'),
                                                 ('SETRANGE', 'K', 100, 'mid'), ('GET', 'K'), ('BITCOUNT', 'K')],
    'hash': [('HSET', 'K', 'a', 1, 'b', 2), ('HINCRBY', 'K', 'a', 5), ('HDEL', 'K', 'b'), ('HGETALL', 'K'), ('HSETNX', 'K', 'a', 9),
             ('HPEXPIRE', 'K', 100000, 'FIELDS', 1, 'a'), ('HDEL', 'K', 'a'), ('EXISTS', 'K')],
    'list': [('RPUSH', 'K', 'a', 'b', 'c'), ('LPOP', 'K'), ('LINSERT', 'K', 'BEFORE', 'c', 'x'), ('LRANGE', 'K', 0, -1),
             ('LTRIM', 'K', 1, 1), ('RPOP', 'K'), ('RPUSH', 'K', 'again'), ('LLEN', 'K')],
    'set': [('SADD', 'K', 1, 2, 3), ('SADD', 'K', 'x'), ('SREM', 'K', 2), ('SCARD', 'K'), ('SISMEMBER', 'K', 'x')],
    'sorted set': [('ZADD', 'K', 1, 'a', 2, 'b'), ('ZINCRBY', 'K', 5, 'a'), ('ZRANGE', 'K', 0, -1, 'WITHSCORES'), ('ZPOPMIN', 'K'),
                   ('ZREM', 'K', 'a'), ('EXISTS', 'K')],
    'stream': [('XADD', 'K', '1-1', 'f', 'v'), ('XADD', 'K', '1-2', 'f', 'w'), ('XTRIM', 'K', 'MAXLEN', 1), ('XRANGE', 'K', '-', '+')],
    'errors in the middle change nothing else': [('RPUSH', 'K', 'a'), ('INCR', 'K'), ('HSET', 'K', 'f', 1), ('RPUSH', 'K', 'b'),
                                                 ('LRANGE', 'K', 0, -1)],
    'expiry': [('SET', 'K', 'v', 'PX', 100000), ('PERSIST', 'K'), ('TTL', 'K'), ('PEXPIRE', 'K', 100000), ('APPEND', 'K', 'w'),
               ('GET', 'K'), ('PEXPIRE', 'K', -1), ('GET', 'K'), ('SETBIT', 'K', 3, 1)],
    'delete and make again': [('SET', 'K', 'v'), ('DEL', 'K'), ('SADD', 'K', 'm'), ('TYPE', 'K'), ('UNLINK', 'K'), ('HSET', 'K', 'f', 'v'),
                              ('TYPE', 'K')],
}


def place(run, label, server, extra, reference):
    with server.client() as c, server.client() as other, server.client() as events:
        got = {}
        c.cmd('CONFIG', 'SET', 'notify-keyspace-events', 'KEA')
        events.cmd('PSUBSCRIBE', '__keyspace@0__:place:*')
        for name, commands in CASES.items():
            for i in range(3):  # a key that is not there, the same key again, the key under WATCH
                key = f'place:{len(got) // 3}'
                if i == 2: got[name, 'watch'] = c.cmd('WATCH', key)
                got[name, i] = execute(c, *[[key if a == 'K' else a for a in args] for args in commands])
        # A failed WATCH, a waiter that the EXEC wakes, and a script beside it.
        c.cmd('SET', 'place:w', 'v'); c.cmd('WATCH', 'place:w'); other.cmd('APPEND', 'place:w', 'x')
        got['failed watch'] = execute(c, ('APPEND', 'place:w', 'lost'), ('APPEND', 'place:w', 'lost')), c.cmd('GET', 'place:w')
        other.cmd('WATCH', 'place:w'); execute(c, ('APPEND', 'place:w', '1'), ('APPEND', 'place:w', '2'))
        got['watched by another'] = execute(other, ('GET', 'place:w')), c.cmd('GET', 'place:w')
        waiter = []
        with server.client() as blocked:
            t = threading.Thread(target=lambda: waiter.append(blocked.cmd('BLPOP', 'place:b', 2)))
            t.start(); time.sleep(.2)
            got['push for a waiter'] = execute(c, ('RPUSH', 'place:b', 'a'), ('RPUSH', 'place:b', 'b'), ('LLEN', 'place:b'))
            t.join(5)
            got['the waiter'] = waiter, c.cmd('LRANGE', 'place:b', 0, -1)
        # A client that caches the key hears of the change once; every command counts for SAVE.
        with server.client() as tracker, server.client() as invalid:
            tracker.cmd('CLIENT', 'TRACKING', 'ON', 'REDIRECT', invalid.cmd('CLIENT', 'ID'))
            invalid.cmd('SUBSCRIBE', '__redis__:invalidate')
            c.cmd('CONFIG', 'SET', 'save', '3600 1000000')  # changes are counted for a schedule
            c.cmd('SET', 'place:t', 'v'); tracker.cmd('GET', 'place:t')
            changes = delta(c, 'rdb_changes_since_last_save',
                            lambda: execute(c, ('APPEND', 'place:t', 1), ('APPEND', 'place:t', 2), ('SETBIT', 'place:t', 1, 1)))
            got['tracking'] = invalid.read()[2], changes, tracker.cmd('GET', 'place:t')
        c.cmd('PUBLISH', '__keyspace@0__:place:done', 'done')
        seen = []
        while not seen or seen[-1][1] != b'done':
            row = events.read(); seen.append((row[2], row[3]))
        for name in sorted({row[0] for row in seen}):  # keys of different owners have no common order
            got['events of', name] = [row[1] for row in seen if row[0] == name]
            # Two connections changed these keys, and their events can come in either order.
            if name[-2:] in (b':b', b':w'): got['events of', name].sort()
    if run.oracle:
        reference.update(got)
        return
    for name in reference:
        if got[name] != reference[name]: print('  ', label, name, str(got[name])[:600], '; Redis', str(reference[name])[:600])
        run.check(f'{label}: {name}', got[name] == reference[name], True)
    beside(run, label, server)
    with server.client() as c:
        c.cmd('SETRANGE', 'place:large', 1 << 22, 'x')
        work = lambda: [execute(c, ('SETBIT', 'place:large', i, 1), ('SETBIT', 'place:large', i + 8, 1)) for i in range(100)]
        count = delta(c, 'exec_in_place', work)
        plain = '--strict-order 1' not in ' '.join(extra) and '--read-local 1' not in ' '.join(extra)
        run.check(f'{label}: EXECs that edited a large string in place', count, 100 if plain else 0)


def beside(run, label, server):
    """Four writers of whole units beside readers of every kind: no half, no loss."""
    stop, wrong, done = threading.Event(), [], []
    def guard(work):
        def body():
            try:
                with server.client() as c:
                    c.sock.settimeout(20)
                    work(c)
            except Exception as exc: wrong.append(repr(exc))
        return body
    def writer(c):
        for i in range(400):
            execute(c, ('HINCRBY', 'in:h', 'a', 1), ('HINCRBY', 'in:h', 'b', 1))
            if i % 4 == 0: c.cmd('EVAL', "redis.call('hincrby',KEYS[1],'a',1) redis.call('hincrby',KEYS[1],'b',1) redis.call('incr',KEYS[2])",
                                 2, 'in:h', 'in:n')
        done.append(1)
    def same(pair):
        if pair[0] != pair[1]: wrong.append(pair)
    def fields(c):
        while not stop.is_set(): same(c.cmd('HMGET', 'in:h', 'a', 'b'))
    def script(c):
        while not stop.is_set(): same(c.cmd('EVAL', "return redis.call('hmget',KEYS[1],'a','b')", 2, 'in:h', 'in:other'))
    def across(c):
        while not stop.is_set():
            r = execute(c, ('HGET', 'in:h', 'a'), ('GET', 'in:other'), ('GET', 'in:n'), ('HGET', 'in:h', 'b'))
            same((r[0], r[3]))
    writers = [threading.Thread(target=guard(writer)) for _ in range(4)]
    readers = [threading.Thread(target=guard(f)) for f in (fields, script, across, across)]
    for t in writers + readers: t.start()
    for t in writers: t.join(60)
    stop.set()
    for t in readers: t.join(20)
    with server.client() as c:
        run.check(f'{label}: units beside readers and scripts', (wrong[:3], c.cmd('HMGET', 'in:h', 'a', 'b'), c.cmd('GET', 'in:n')),
                  ([], [b'2000', b'2000'], b'400'))


def once(run, label, server, extra):
    size = 96 << 20
    def peak():
        text = Path(f'/proc/{server.process.pid}/status').read_text()
        return int(text.split('VmHWM:')[1].split()[0]) * 1024
    with server.client() as c:
        c.sock.settimeout(20)
        for name, args in (('SETBIT', (size * 8 - 1, 1)), ('SETRANGE', (size - 1, 'x')), ('BITFIELD', ('SET', 'u8', size * 8 - 8, 7))):
            Path(f'/proc/{server.process.pid}/clear_refs').write_text('5')
            before = peak()
            c.cmd(name, 'once:k', *args)
            grown = (peak() - before) / size
            run.check(f'{label}: {name} makes a string of 96 MB with {grown:.2f} times its size', grown < 1.5, True)
            run.check(f'{label}: {name} wrote it whole',
                      (c.cmd('STRLEN', 'once:k'), c.cmd('GETRANGE', 'once:k', 0, 9), len(c.cmd('GETRANGE', 'once:k', -3, -1).strip(b'\0'))),
                      (size, b'\0' * 10, 1))
            c.cmd('DEL', 'once:k')
            time.sleep(1.5)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--case', required=True, choices=('ring', 'gate', 'flags', 'spread', 'spares', 'place', 'once'))
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    failures, reference = 0, {}
    work = globals()[args.case]
    binaries = [(args.oracle, True)] if args.case == 'place' else []
    for binary, oracle in binaries + [(args.binary, False)]:
        run = Run(args, binary, oracle)
        # engine, strict, databases, read-local
        legs = [None] if oracle else [('uring', 0, 16, 0), ('uring', 1, 16, 0), ('epoll', 0, 1, 0), ('uring', 0, 16, 1)]
        for leg in legs:
            if oracle: label, extra = 'redis', []
            else:
                engine, strict, databases, read_local = leg
                args.databases = databases
                label = f'{engine}-strict{strict}-db{databases}-rl{read_local}'
                extra = ['--net-io', engine, '--strict-order', str(strict), '--read-local', str(read_local),
                         '--enable-debug-command', 'yes']
            try:
                with Server(run, label, '1s', extra=extra) as server:
                    work(run, label, server, extra, *([reference] if args.case == 'place' else []))
                    run.check(f'{label}: the server runs', server.process.poll(), None)
            except Exception:
                traceback.print_exc()
                run.check(label + ': completed the case', False, True)
        failures += run.finish()
    print(f'v13_txncost {args.case}: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
