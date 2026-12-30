#!/usr/bin/env python3
"""The append-only file goes on and off as fast as it can beside writers: docs/CORRECTNESS.md.

  logswitch.py PORT SECONDS

Every write has to be accepted, and the server has to stay: with appendfsync always it ends itself when a sync fails. It once closed the first
file of a log that had just been switched on while a sync of it was still under way."""
import pathlib
import random
import sys
import threading
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
from _lib import Conn  # noqa: E402

PORT, SECONDS = int(sys.argv[1]), float(sys.argv[2])
wrong, switched, written = [], 0, 0
end = time.monotonic() + SECONDS


def guarded(work):
    def run(*arguments):
        try:
            work(*arguments)
        except Exception as problem:  # the server is gone
            wrong.append(repr(problem))
    return run


@guarded
def writer(number):
    global written
    rng, c = random.Random(number), Conn('127.0.0.1', PORT)
    while time.monotonic() < end and not wrong:
        commands = [('SET', f'k{rng.randrange(500)}', 'v' * rng.choice((1, 100, 5000))) if rng.random() > .05 else ('MSET', f'a{number}', 1, f'b{rng.randrange(99)}', 2)
                    for _ in range(rng.choice((1, 1, 6)))]
        for command in commands:
            c.send(*command)
        for command in commands:
            if (answer := c.read()) != b'OK':
                wrong.append(f'{command[0]}: {answer}')
        written += len(commands)
        time.sleep(rng.random() / 2000)


@guarded
def switch():
    global switched
    rng, c = random.Random(9), Conn('127.0.0.1', PORT)
    while time.monotonic() < end and not wrong:
        c.cmd('CONFIG', 'SET', 'appendfsync', rng.choice(('always', 'everysec')))  # both are refused while the rewrite of the last time is under way
        switched += c.cmd('CONFIG', 'SET', 'appendonly', 'yes') == b'OK'
        time.sleep(rng.choice((0, 0, .0001, .0003, .001, .003, .02)))
        c.cmd('CONFIG', 'SET', 'appendonly', 'no')


threads = [threading.Thread(target=writer, args=(n,)) for n in range(4)] + [threading.Thread(target=switch)]
for t in threads:
    t.start()
for t in threads:
    t.join()
print(f'FAIL after {switched} times on: {wrong[0]}' if wrong else f'ok: {switched} times on, {written} writes')
sys.exit(bool(wrong))
