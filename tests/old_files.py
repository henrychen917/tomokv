#!/usr/bin/env python3
"""Files that an older release has written load: a save, a log, a rewritten log and a log after kill -9.

tests/fixtures/files-1.2.1.tar.gz holds the four folders and what the server that wrote them answered: every type,
expiry times of keys and fields, a stream with a group and pending entries, a function, two databases.
Written with --write IMAGE FILE by the release itself; every later version reads it here, and reads its own files after it."""
import argparse
import io
import json
from pathlib import Path
import random
import shutil
import signal
import subprocess
import sys
import tarfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _lib import Conn

LOG = ['--save', '', '--appendonly', 'yes']
KINDS = dict(save=(['--save', ''], 'SAVE'), log=(LOG, 'TERM'), rewritten=(LOG, 'REWRITE'),
             killed=(LOG + ['--appendfsync', 'always'], 'KILL'))
FAR = 4102444800000  # the year 2100, in milliseconds


class Server:
    def __init__(self, args, folder, options):
        self.log = folder / 'server.log'
        self.process = subprocess.Popen(
            ['env', 'LC_ALL=C', 'taskset', '-c', args.cores, str(Path(args.binary).resolve()), '--port', str(args.port), '--bind',
             '127.0.0.1', '--dir', str(folder), *options], stdout=self.log.open('ab'), stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline and self.process.poll() is None:
            try:
                self.conn = Conn('127.0.0.1', args.port, timeout=60)
                if self('PING') == b'PONG': return
            except OSError: pass
            time.sleep(.05)
        self.process.kill()
        raise AssertionError('the server did not start: ' + self.log.read_text(errors='replace')[-800:])

    def __call__(self, *words):
        self.conn.send(*words)
        return self.conn.read()

    def end(self, how=signal.SIGTERM):
        self.process.send_signal(how)
        self.process.wait(timeout=60)


def fill(call, seed, count):
    rng = random.Random(seed)
    for db in ('0', '3'):
        call('SELECT', db)
        for i in range(count):
            key, few, value = f'{rng.randrange(600)}', f'{rng.randrange(20)}', 'v' * rng.choice((3, 40, 200, 3000)) + str(i)
            step = rng.randrange(17)
            if step < 3: call('SET', 's' + key, value)
            elif step == 3: call('SET', 's' + key, str(i))
            elif step == 4: call('HSET', 'h' + few, 'f' + key, value)
            elif step == 5: call('RPUSH', 'l' + few, value)
            elif step == 6: call('SADD', 'e' + few, value, str(i))
            elif step == 7: call('ZADD', 'z' + few, str(i / 7), value)
            elif step == 8: call('XADD', 'x' + few[0], '*', 'a', value)
            elif step == 9: call('PEXPIREAT', 's' + key, str(FAR + i))
            elif step == 10: call('MSET', 's' + key, value, 'm' + key, value, 'n' + key, str(i))
            elif step == 11:
                for words in (('MULTI',), ('SET', 's' + key, 'x'), ('RPUSH', 'q' + few, value), ('EXEC',)): call(*words)
            elif step == 12: call('DEL', 's' + key, 'm' + key)
            elif step == 13: call('HPEXPIREAT', 'h' + few, str(FAR + i), 'FIELDS', '1', 'f' + key)
            elif step == 14: call('PFADD', 'p' + few, value)
            elif step == 15: call('COPY', 's' + key, 'c' + key, 'REPLACE')
            elif step == 16: call('EVAL', "redis.call('SET', KEYS[1], ARGV[1]); redis.call('LPOP', KEYS[2])", '2', 'v' + key, 'l' + few, value)
        call('XGROUP', 'CREATE', 'x1', 'group', '0', 'MKSTREAM')
        call('XREADGROUP', 'GROUP', 'group', 'me', 'COUNT', '5', 'STREAMS', 'x1', '>')
    call('SELECT', '0')
    call('FUNCTION', 'LOAD', 'REPLACE', "#!lua name=lib\nredis.register_function('seven', function(k, a) return 7 end)")


def content(call):
    """What the server holds, without the order of members of sets and fields, which means nothing."""
    text = lambda value: value.hex() if isinstance(value, bytes) else value
    found = {}
    for db in ('0', '3'):
        call('SELECT', db)
        cursor = b'0'
        while True:
            cursor, keys = call('SCAN', cursor, 'COUNT', '1000')
            for key in keys:
                kind = call('TYPE', key).decode()
                if kind == 'set': value = sorted(map(text, call('SMEMBERS', key)))
                elif kind == 'hash':
                    flat = call('HGETALL', key)
                    names = sorted(flat[::2])
                    value = [sorted(zip(map(text, flat[::2]), map(text, flat[1::2]))),
                             call('HPEXPIRETIME', key, 'FIELDS', str(len(names)), *names)]
                elif kind == 'stream':
                    value = [text(call('DUMP', key))]
                    if key == b'x1': value.append(call('XPENDING', key, 'group', '-', '+', '10') and call('XLEN', key))
                else: value = text(call('DUMP', key))
                found[db + ' ' + key.decode()] = [kind, call('PEXPIRETIME', key), value]
            if cursor == b'0': break
    call('SELECT', '0')
    found['function'] = call('FCALL', 'seven', '0')
    return json.loads(json.dumps(found))


def write(args):
    with tarfile.open(args.write[1], 'w:gz') as out:
        args.binary = args.write[0]
        for kind, (options, end) in KINDS.items():
            folder = Path(args.output) / kind
            folder.mkdir(parents=True)
            server = Server(args, folder, options)
            fill(server, 1, 700)
            if end == 'REWRITE':
                server('BGREWRITEAOF')
                time.sleep(1)
                fill(server, 2, 200)
            held = content(server)
            if end == 'SAVE': server('SAVE')
            server.end(signal.SIGKILL if end == 'KILL' else signal.SIGTERM)
            server.log.unlink()
            for path in sorted(folder.rglob('*')):
                if path.is_file(): out.add(path, f'{kind}/{path.relative_to(folder)}')
            text = json.dumps(held).encode()
            row = tarfile.TarInfo(f'{kind}.json')
            row.size = len(text)
            out.addfile(row, io.BytesIO(text))


def differ(what, expected, held):
    wrong = [key for key in sorted(set(expected) | set(held)) if expected.get(key) != held.get(key)]
    print(f'{"FAIL" if wrong else "ok  "} {what}: {len(expected)} keys, {len(wrong)} differ', flush=True)
    for key in wrong[:3]: print(f'     {key}: {str(expected.get(key))[:160]} | {str(held.get(key))[:160]}')
    return bool(wrong)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary')
    parser.add_argument('--write', nargs=2, metavar=('IMAGE', 'FILE'))
    parser.add_argument('--files', default=str(Path(__file__).resolve().parent / 'fixtures' / 'files-1.2.1.tar.gz'))
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--output', required=True)
    args = parser.parse_args()
    shutil.rmtree(args.output, ignore_errors=True)
    Path(args.output).mkdir(parents=True)
    if args.write: return write(args)
    with tarfile.open(args.files) as files: files.extractall(args.output, filter='data')
    failed = False
    for kind, (options, _) in KINDS.items():
        folder = Path(args.output) / kind
        expected = json.loads((Path(args.output) / f'{kind}.json').read_text())
        server = Server(args, folder, options)
        failed |= differ(f'{kind}, as it was written', expected, content(server))
        fill(server, 3, 200)
        held = content(server)
        if kind == 'save': server('SAVE')
        server.end()
        server = Server(args, folder, options)
        failed |= differ(f'{kind}, continued and loaded again', held, content(server))
        server.end(signal.SIGKILL)
    return failed


if __name__ == '__main__': raise SystemExit(main() or 0)
