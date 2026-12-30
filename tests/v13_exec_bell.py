"""EXEC over several owners, on workers that may sleep while they hold a part of it.

usage: v13_exec_bell.py BINARY PORT DIRECTORY [uring|epoll [EXECS]]

A worker with nothing else to do sleeps while its part waits (src/core/step_wait.h). Every step of the
transaction must then reach its owners by the bell alone. If one is not rung, the EXEC waits for the
next timer, and park_wakes_missing says so.
"""
import random
import socket
import subprocess
import sys
import time

binary, port, directory = sys.argv[1], int(sys.argv[2]), sys.argv[3]
engine = sys.argv[4] if len(sys.argv) > 4 else 'uring'
turns = int(sys.argv[5]) if len(sys.argv) > 5 else 2000
server = subprocess.Popen([binary, '--port', str(port), '--dir', directory, '--save', '', '--net-io', engine,
                           '--enable-debug-command', 'yes'], stdout=subprocess.DEVNULL)


def connect():
    for _ in range(200):
        try:
            return socket.create_connection(('127.0.0.1', port))
        except OSError:
            time.sleep(.05)
    raise SystemExit('FAIL no server')


def encode(*words):
    return b'*%d\r\n' % len(words) + b''.join(b'$%d\r\n%s\r\n' % (len(w), w.encode()) for w in words)


def reply(stream):
    line = stream.readline()
    if line[:1] == b'$':
        return stream.read(int(line[1:]) + 2)[:-2]
    if line[:1] == b'*':
        return [reply(stream) for _ in range(int(line[1:]))]
    return line[:-2]


def counts():
    client.sendall(encode('INFO', 'everything'))
    rows = dict(row.split(':', 1) for row in reply(stream).decode(errors='replace').split('\r\n') if ':' in row)
    return [int(rows[name]) for name in ('park_wakes_missing', 'park_work_unannounced')]


try:
    client = connect()
    stream = client.makefile('rb')
    draw, took = random.Random(1), []
    before = counts()
    for turn in range(turns):
        writes = [encode('SET', 'k%d' % draw.randrange(100000), str(turn)) for _ in range(6)]
        started = time.monotonic()
        client.sendall(encode('MULTI') + b''.join(writes) + encode('EXEC'))
        answers = [reply(stream) for _ in range(8)]
        took.append((time.monotonic() - started) * 1000)
        assert answers[-1] == [b'+OK'] * 6, answers[-1]
        time.sleep(.0005)
    missing, unannounced = (b - a for a, b in zip(before, counts()))
    took.sort()
    print(f'{engine}: {turns} EXEC, median {took[turns // 2]:.2f} ms, 99% {took[turns * 99 // 100]:.2f} ms, longest {took[-1]:.2f} ms, '
          f'missing wakes {missing}, unannounced work {unannounced}')
    if missing or unannounced:
        raise SystemExit('FAIL an owner was not told that the transaction moved on')
    print('PASS')
finally:
    server.terminate()
    server.wait()
