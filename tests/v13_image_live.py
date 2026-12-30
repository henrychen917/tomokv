#!/usr/bin/env python3
"""DEBUG RELOAD and LOADAOF beside live clients (L.D04, C.C20): two loaders, two writers, a reader,
a WATCH, tracked reads and a blocked pop. --key-load-delay keeps each owner's install window open.

A load may only be seen whole. Every acknowledged increment must survive it: each writer has its
counters to itself, so its next increment returns exactly one more.
"""
import argparse
import contextlib
import json
from pathlib import Path
import subprocess
import sys
import threading
import time

from _lib import Conn, RespError, encode, wait_port_bindable, wait_ready


@contextlib.contextmanager
def server(args, databases, engine, strict, aof):
    root = Path(args.output) / f'db{databases}-{engine}-{"strict" if strict else "default"}-{aof}'
    root.mkdir(parents=True, exist_ok=True)
    wait_port_bindable(args.port)
    flags = ['--bind', '127.0.0.1', '--port', args.port, '--dir', root.resolve(), '--save', '',
             '--enable-debug-command', 'yes', '--shards', 16, '--net-io', engine,
             '--databases', databases, '--strict-order', int(strict), '--key-load-delay', 20,
             '--appendonly', 'yes' if aof else 'no', '--appendfsync', 'always']
    with (root / 'server.log').open('w') as log:
        process = subprocess.Popen(['taskset', '-c', args.cores, args.binary, *map(str, flags)],
                                   stdout=log, stderr=subprocess.STDOUT)
    try:
        yield wait_ready('127.0.0.1', args.port, process=process, timeout=60)
    finally:
        process.terminate()
        process.wait(30)


def storm(args, seconds, command):
    connect = lambda: Conn('127.0.0.1', args.port, timeout=30)
    stop, counts = threading.Event(), dict(loads=0, load_errors=0, writes=0, reads=0, torn=0,
                                           regressed=0, lost=0)
    lock, errors = threading.Lock(), []

    def guarded(body):
        def run():
            c = connect()
            try:
                while not stop.is_set():
                    body(c)
            except Exception as error:
                errors.append(repr(error))
                stop.set()
            finally:
                c.close()
        return run

    def load(c):
        reply = c.cmd('DEBUG', command)
        with lock:
            counts['load_errors' if isinstance(reply, RespError) else 'loads'] += 1

    expected, seen, solo = [0], [0], [0]

    def count(c):
        # A plain write does not wait for the capture's cut, unlike the group below.
        reply = c.must('INCR', 'solo')
        solo[0] += 1
        counts['writes'] += 1
        if reply != solo[0]:
            counts['lost'] += 1
            solo[0] = reply

    def write(c):
        c.raw(encode('MULTI') + encode('INCR', 'pair:a') + encode('INCR', 'pair:b') + encode('EXEC'))
        reply = [c.read() for _ in range(4)][3]
        expected[0] += 1
        counts['writes'] += 1
        if reply != [expected[0]] * 2:
            counts['lost'] += 1
            expected[0] = max(reply)

    def read(c):
        a, b = c.must('MGET', 'pair:a', 'pair:b')
        counts['reads'] += 1
        counts['torn'] += a != b
        if a is not None:
            counts['regressed'] += int(a) < seen[0]
            seen[0] = int(a)

    threads = [threading.Thread(target=guarded(body))
               for body in (load, load, write, count, read)]
    for thread in threads:
        thread.start()
    stop.wait(seconds)
    stop.set()
    for thread in threads:
        thread.join()
    counts['errors'] = errors
    return counts


def flushes(c):
    """Whole-cache invalidations on a connection. They come by mailbox, so one may follow the next
    reply, as after FLUSHALL. The second PING is sent when any of them has long arrived."""
    count = 0
    for wait in (0, .2):
        time.sleep(wait)
        c.send('PING')
        while (frame := c.read()) != b'PONG':
            assert frame == [b'invalidate', None], frame
            count += 1
    return count


def single(args, c, command):
    """Effects on other connections, one load at a time."""
    result = {}
    other = Conn('127.0.0.1', args.port, timeout=30)
    c.must('SET', 'watched', 1)
    other.must('WATCH', 'watched')
    c.must('DEBUG', command)
    other.raw(encode('MULTI') + encode('PING') + encode('EXEC'))
    result['watch_aborted'] = [other.read() for _ in range(3)][2] is None
    other.must('HELLO', 3)
    other.must('CLIENT', 'TRACKING', 'ON')
    other.must('GET', 'watched')
    c.must('DEBUG', command)
    result['tracking_flushed_once'] = flushes(other) == 1
    other.must('GET', 'watched')
    if command == 'RELOAD':
        # A refused load keeps the image and the tracked read.
        name = c.must('CONFIG', 'GET', 'dir')[1].decode() + '/dump.tomo'
        image = Path(name).read_bytes()
        Path(name).write_bytes(image[:-1])
        result['refused'] = isinstance(c.cmd('DEBUG', 'RELOAD', 'NOSAVE'), RespError)
        result['refused_keeps_tracking'] = flushes(other) == 0
        result['refused_keeps_image'] = c.must('GET', 'watched') == b'1'
        Path(name).write_bytes(image)
    other.must('CLIENT', 'TRACKING', 'OFF')
    popped = 0
    for i in range(20):
        other.send('BLPOP', 'queue', 5)
        while int(dict(line.split(':', 1) for line in
                       c.must('INFO', 'clients').decode().split('\r\n') if ':' in line)
                  ['blocked_clients']) == 0:
            time.sleep(.001)
        c.raw(encode('RPUSH', 'queue', i) + encode('DEBUG', command))
        assert c.read() == 1 and c.read() == b'OK'
        popped += other.read() == [b'queue', str(i).encode()]
    result['popped'] = popped == 20
    other.close()
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--cores', default='12-19')
    p.add_argument('--port', type=int, default=20120)
    p.add_argument('--output', required=True)
    p.add_argument('--seconds', type=float, default=3)
    p.add_argument('--databases', type=int, nargs='+', default=[16, 1])
    p.add_argument('--engines', nargs='+', default=['uring', 'epoll'])
    p.add_argument('--strict', type=int, nargs='+', default=[0, 1])
    args = p.parse_args()
    failures = 0
    for databases in args.databases:
        for engine in args.engines:
            for strict in args.strict:
                for command in ('RELOAD', 'LOADAOF'):
                    with server(args, databases, engine, strict, command == 'LOADAOF') as c:
                        for begin in range(0, 4000, 500):
                            c.raw(b''.join(encode('SET', f'fill:{i}', 'v' * 64)
                                           for i in range(begin, begin + 500)))
                            assert all(c.read() == b'OK' for _ in range(500))
                        c.must('MSET', 'pair:a', 0, 'pair:b', 0)
                        result = storm(args, args.seconds, command)
                        result.update(single(args, c, command))
                        c.close()
                    good = (all(result[k] for k in ('loads', 'writes', 'reads')) and
                            not any(result[k] for k in ('load_errors', 'torn', 'regressed', 'lost',
                                                        'errors')) and
                            all(v for v in result.values() if isinstance(v, bool)))
                    failures += not good
                    print('PASS' if good else 'FAIL', f'db{databases}', engine,
                          'strict' if strict else 'default', command, json.dumps(result), flush=True)
    return int(failures != 0)


if __name__ == '__main__':
    sys.exit(main())
