#!/usr/bin/env python3
"""Commands that stop the whole server for a moment, from all workers at once, beside mixed load: everybody is answered.

  admin_storm.py HOST PORT [SECONDS] [PART...]        (a server with --enable-debug-command yes)

SAVE, BGSAVE, BGREWRITEAOF, CONFIG SET, SWAPDB, FLUSHALL, DEBUG RELOAD, FUNCTION, CLIENT TRACKING, CLIENT PAUSE
and moves of shards each wait for the other workers in their own way. A worker that waits in one of them can be
what another one waits for. Such a circle ends at a limit of five or ten seconds, or never. So the test looks
at the longest wait for a reply. It says nothing about the answers: that is the work of tests/history.
"""
import collections
import os
import random
import sys
import threading
import time

from _lib import Conn, RespError, encode

HOST, PORT = sys.argv[1], int(sys.argv[2])
SECONDS = float(sys.argv[3]) if len(sys.argv) > 3 else 8
LIMIT = 4.5  # the shortest limit of a wait inside the server is 5 s
LIBRARY = "#!lua name=lib{0}\nredis.register_function('f{0}', function(k, a) return redis.call('SET', k[1], a[1]) end)"
SCRIPT = "redis.call('SET', KEYS[1], 1); redis.call('PUBLISH', 'c1', 'x'); return redis.call('GET', KEYS[2])"
PARTS = {  # the first words of the commands that take part
    'saves': ('SAVE', 'BGSAVE', 'BGREWRITEAOF', 'CONFIG'),
    'tracking': ('CLIENT', 'SWAPDB'),
    'all': None,
}


def admin(r):
    k = r.randrange(24)
    return r.choice([
        ('BGSAVE',), ('BGSAVE', 'SCHEDULE'), ('SAVE',), ('SAVE',), ('BGREWRITEAOF',), ('BGREWRITEAOF',),
        ('CONFIG', 'SET', 'appendonly', r.choice(['yes', 'no'])), ('CONFIG', 'SET', 'appendonly', r.choice(['yes', 'no'])),
        ('CONFIG', 'SET', 'appendfsync', r.choice(['always', 'everysec', 'no'])), ('CONFIG', 'SET', 'save', r.choice(['', '1 1'])),
        ('CONFIG', 'SET', 'maxmemory', r.choice(['0', '1gb'])), ('CONFIG', 'RESETSTAT'),
        ('CONFIG', 'SET', 'notify-keyspace-events', r.choice(['', 'KEA'])),
        ('CLIENT', 'TRACKING', 'ON'), ('CLIENT', 'TRACKING', 'ON'), ('CLIENT', 'TRACKING', 'OFF'), ('CLIENT', 'TRACKING', 'OFF'),
        ('CLIENT', 'PAUSE', '3', r.choice(['WRITE', 'ALL'])), ('CLIENT', 'UNPAUSE'), ('CLIENT', 'LIST'),
        ('CLIENT', 'KILL', 'ID', str(r.randrange(40, 4000))),
        ('SWAPDB', '0', '1'), ('SWAPDB', '0', '1'), ('FLUSHDB',), ('FLUSHALL',), ('FLUSHALL', 'ASYNC'), ('DEBUG', 'RELOAD'),
        ('DEBUG', 'HANDOFF', str(r.randrange(16)), str(r.randrange(4))), ('DEBUG', 'SLEEP', '0.002'),
        ('FUNCTION', 'LOAD', 'REPLACE', LIBRARY.format(r.randrange(3))), ('FUNCTION', 'DELETE', f'lib{r.randrange(3)}'),
        ('FUNCTION', 'FLUSH'), ('SCRIPT', 'FLUSH'), ('SCRIPT', 'LOAD', f'return {k}'),
        ('KEYS', '*'), ('SCAN', '0', 'COUNT', '1000'), ('DBSIZE',), ('RANDOMKEY',), ('INFO',), ('MEMORY', 'STATS'),
        ('ACL', 'SETUSER', 'u', 'on', 'nopass', '~*', '+@all'), ('SLOWLOG', 'GET'), ('LATENCY', 'RESET'), ('WAITAOF', '0', '0', '5'),
    ])


def load(r):
    k, l = (lambda: f'k{r.randrange(24)}'), (lambda: f'l{r.randrange(6)}')
    v = lambda: 'v' * r.choice((1, 1, 1, 300, 3000, 9000, 70000))  # each size is stored, sent or received in a way of its own

    def one():
        return r.choice([
            ('GET', k()), ('SET', k(), v()), ('MGET', k(), k(), k()), ('MSET', k(), '1', k(), v(), k(), '3'), ('DEL', k(), k()),
            ('SET', k(), v(), 'PX', '3'), ('SET', k(), v(), 'GET'), ('GETEX', k(), 'PX', '3'), ('GETDEL', k()), ('APPEND', k(), v()),
            ('INCR', 'n' + k()), ('RENAME', k(), k()), ('COPY', k(), k(), 'REPLACE'), ('PEXPIRE', k(), '3'), ('SETRANGE', k(), '100000', 'x'),
            ('LPUSH', l(), 'a', 'b'), ('RPOP', l()), ('LMPOP', '2', l(), l(), 'LEFT'), ('LMOVE', l(), l(), 'LEFT', 'RIGHT'), ('LRANGE', l(), '0', '-1'),
            ('BLPOP', l(), l(), '0.004'), ('BLMOVE', l(), l(), 'LEFT', 'LEFT', '0.004'), ('SORT', l(), 'BY', 'k*', 'GET', 'k*', 'ALPHA'),
            ('XADD', f'x{r.randrange(3)}', '*', 'f', 'v'), ('XREAD', 'BLOCK', '2', 'STREAMS', 'x0', 'x1', '$', '$'),
            ('SADD', f's{r.randrange(3)}', k()), ('SUNIONSTORE', 's0', 's1', 's2'), ('PFADD', 'p' + k(), 'x'), ('PFCOUNT', 'p' + k(), 'p' + k()),
            ('EVAL', SCRIPT, '2', k(), k()), ('FCALL', f'f{r.randrange(3)}', '1', k(), 'z'), ('PUBLISH', f'c{r.randrange(8)}', 'm'),
            ('KEYS', 'k1*'), ('UNLINK', l()), ('OBJECT', 'ENCODING', k())])

    batch = []
    while len(batch) < 24:
        if r.random() < .3:
            batch += [('WATCH', k(), k())] * (r.random() < .3) + [('MULTI',)] + [one() for _ in range(r.randrange(1, 5))]
            batch += [('PUBLISH', f'c{c}', 'x') for c in range(r.choice([0, 0, 8]))] + [r.choice([('EXEC',), ('EXEC',), ('DISCARD',)])]
        else:
            batch.append(one())
    return batch


def storm(part, seed):
    stop, failed, counts, longest = threading.Event(), [], collections.Counter(), [0, '']

    def connect():
        return Conn(HOST, PORT, timeout=20)

    def work(kind, number):
        r, batch, conn = random.Random(f'{part} {kind} {number} {seed}'), [], None
        while not stop.is_set():
            if kind == 'admin':
                batch = [admin(r)]
                if PARTS[part] and batch[0][0] not in PARTS[part]:
                    continue
            else:
                batch = load(r)
            try:
                conn = conn or connect()
                conn.raw(b''.join(encode(*c) for c in batch))
                for c in batch:
                    asked = time.monotonic()
                    reply = conn.read()
                    waited = time.monotonic() - asked
                    counts['errors' if isinstance(reply, RespError) else 'replies'] += 1
                    if waited > longest[0]:
                        longest[:] = [waited, f'{kind} {number}: ' + ' '.join(c)[:80]]
            except TimeoutError:
                failed.append(f'{kind} {number} had no reply for 20 s, one of: ' + ' | '.join(' '.join(c)[:40] for c in batch)[:300])
                stop.set()
            except (OSError, EOFError):  # CLIENT KILL
                conn = None

    def listen():
        conn = None
        while not stop.is_set():
            try:
                if conn is None:
                    conn = connect()
                    conn.raw(encode('SUBSCRIBE', *(f'c{i}' for i in range(8))) + encode('PSUBSCRIBE', '__key*'))
                conn.read()
            except (OSError, EOFError):
                conn = None

    workers = [threading.Thread(target=work, args=(kind, n), daemon=True) for kind in ('admin', 'load') for n in range(8)]
    listeners = [threading.Thread(target=listen, daemon=True) for _ in range(2)]
    for t in workers + listeners:
        t.start()
    stop.wait(SECONDS)
    stop.set()
    for t in workers:
        t.join(25)
    print(f'{part}: {counts["replies"]:,} replies, {counts["errors"]:,} errors, longest wait {longest[0]:.2f} s ({longest[1]})')
    if longest[0] > LIMIT and not failed:
        failed.append(f'a reply after {longest[0]:.1f} s: {longest[1]}')
    for text in failed:
        print('FAIL', part, text)
    if not failed:
        calm = Conn(HOST, PORT, timeout=20)
        for words in ('appendonly no', 'appendfsync everysec', 'maxmemory 0'):
            until = time.monotonic() + 20
            while isinstance(reply := calm.cmd('CONFIG', 'SET', *words.split()), RespError):
                if 'Try again' not in str(reply) or time.monotonic() > until:
                    raise reply
                time.sleep(.05)  # the last save of the storm still runs
        calm.must('CONFIG', 'SET', 'save', '', 'notify-keyspace-events', '')
    return bool(failed)


def main():
    parts = sys.argv[4:] or list(PARTS)
    return any(storm(part, 1) for part in parts)  # the first failure can leave a server that answers nobody


if __name__ == '__main__':
    sys.stdout.reconfigure(line_buffering=True)
    code = main()
    sys.stdout.flush()
    os._exit(code)  # the listeners are still reading
