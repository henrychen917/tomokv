#!/usr/bin/env python3
"""A command over several keys inside EXEC, while a save is under way: every key counts once, every event comes once.

  python3 tests/exec_beside_save.py --binary build/tomokv --cores 0-3 --port 20000 [--seconds 2] [-- server options]

Without server options it goes through the modes.

Each key of such a command asks the save whether its old value is in the file yet. The picture of a long value
takes several passes of the worker, so the second key can refuse after the first one has been written. The
command goes on at that key later. Begun again from the first one, DEL found its own work and answered too low
a number, and MSET sent its events twice (also in 1.2.1).
"""
import argparse
import collections
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time

from _lib import Conn, encode, info_int, owner_buckets, shard_of, wait_until

MODES = [[], ['--strict-order', '1'], ['--read-local', '1'], ['--reorder', '1'], ['--net-io', 'epoll'], ['--databases', '1']]
LONG = b'v' * 72000


def run(a, options, port):
    directory = tempfile.mkdtemp(prefix='exec-save-')
    log = open(os.path.join(directory, 'log'), 'w')
    server = subprocess.Popen(['taskset', '-c', a.cores, os.path.abspath(a.binary), '--port', str(port), '--bind', '127.0.0.1', '--save', '', '--dir', directory,
                               '--notify-keyspace-events', 'Eg$', '--enable-debug-command', 'yes', '--key-lb', '0', *options], stdout=log, stderr=log)

    def up():
        try:
            return Conn('127.0.0.1', port, timeout=20)
        except OSError:
            return None

    wrong = collections.Counter()
    rounds = saves = 0
    try:
        conn = wait_until(up, 20)
        # Four keys on two shards of one worker: both parts of a command are done by one worker, one after the other.
        for owned in owner_buckets(conn, 'k', want_owners=1, per_owner=60).values():
            shards = collections.defaultdict(list)
            for key in owned:
                shards[shard_of(conn, key)].append(key)
        first, second = [keys[:2] for keys in shards.values() if len(keys) > 1][:2]
        keys = [first[0], second[0], first[1], second[1]]
        events, came = up(), collections.Counter()
        events.must('SUBSCRIBE', '__keyevent@0__:set', '__keyevent@0__:del')
        events.read()

        def listen():
            try:
                while True:
                    _, channel, key = events.read()
                    came[channel.decode().split(':')[1], key.decode()] += 1
            except (OSError, EOFError):
                pass  # the server has ended
        threading.Thread(target=listen, daemon=True).start()
        mset = [x for key in keys for x in (key, LONG)]
        end = time.monotonic() + a.seconds
        while time.monotonic() < end:
            # A key goes into the file as it was when the save began, so its picture is due when it changes.
            for command, answer in (('MSET', *mset), b'OK'), (('DEL', *keys), 4):
                conn.must('MSET', *mset)
                batch = [('BGSAVE',), ('MULTI',), command, ('EXEC',)]
                conn.sock.sendall(b''.join(encode(*words) for words in batch))
                replies = [conn.read() for _ in batch]
                saves += replies[0] == b'Background saving started'
                if replies[-1] != [answer]:
                    wrong[f'{command[0]} of four keys answered {replies[-1]}'] += 1
                wait_until(lambda: info_int(conn, 'persistence', 'rdb_bgsave_in_progress') == 0, 20, .001)
            rounds += 1
        wait_until(lambda: sum(came.values()) >= 16 * rounds, 5)
        time.sleep(.2)  # more than that must not come
        for event, times in ('set', 3 * rounds), ('del', rounds):
            for key in keys:
                if came[event, key] != times:
                    wrong[f'{event}: {came[event, key]} events instead of {times} for {key}'] += 1
    finally:
        server.terminate()
        server.wait(20)
    good = rounds > 10 and saves > rounds and not wrong
    print(f'{"ok" if good else "FAIL"}: {" ".join(options) or "default"}: {rounds} rounds, {saves} saves; {dict(wrong) or "all replies and events right"}', flush=True)
    if good:
        shutil.rmtree(directory)
    return good


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--cores', default='0-3')
    parser.add_argument('--port', type=int, default=20000)
    parser.add_argument('--seconds', type=float, default=2)
    parser.add_argument('options', nargs='*')
    a = parser.parse_args()
    results = [run(a, options, a.port + i % 3) for i, options in enumerate([a.options] if a.options else MODES)]
    sys.exit(0 if all(results) else 1)


if __name__ == '__main__':
    main()
