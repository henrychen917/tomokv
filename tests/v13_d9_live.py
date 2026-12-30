#!/usr/bin/env python3
"""D9 on a live server: a crash one client command can cause, and the refusals a save caused.

  evict  A server at its memory limit holds a few large values per shard. One MSET brings enough
         small keys to fill most of each shard's table, and its admissions evict. Before D9 the
         emptied table halved under the pass and the install aborted the process.
  save   A client keeps adding keys while BGSAVE captures. Before D9 a shard refused them with
         "ERR keyspace insert failed" once its post-cut table was full, and for good if the save
         ended in that state.

Boots the image itself, one server per case, and stops it by its PID.
Usage: v13_d9_live.py IMAGE PORT DIRECTORY [case ...]
Exits 0 when every case passes. negative-control: the base image fails both.
"""
import os
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

SHARDS = 16


def encode(*args):
    out = [b'*%d\r\n' % len(args)]
    for a in args:
        a = a if isinstance(a, bytes) else str(a).encode()
        out.append(b'$%d\r\n%s\r\n' % (len(a), a))
    return b''.join(out)


class Client:
    def __init__(self, port):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=60)
        self.file = self.sock.makefile('rb')

    def reply(self):
        line = self.file.readline()
        if not line:
            raise ConnectionError('the server closed the connection')
        kind, rest = line[:1], line[1:-2]
        if kind == b'$':
            return None if rest == b'-1' else self.file.read(int(rest) + 2)[:-2]
        if kind == b'*':
            return [self.reply() for _ in range(int(rest))]
        return int(rest) if kind == b':' else kind + rest

    def call(self, *args):
        self.sock.sendall(encode(*args))
        return self.reply()

    def pipeline(self, commands):
        self.sock.sendall(b''.join(encode(*c) for c in commands))
        return [self.reply() for _ in commands]

    def info(self, field):
        text = self.call('INFO')
        return next(line.split(b':', 1)[1] for line in text.split(b'\r\n')
                    if line.startswith(field.encode() + b':'))


class Server:
    def __init__(self, image, port, directory, *flags):
        self.log = open(directory / 'server.log', 'wb')
        self.process = subprocess.Popen(
            [image, '--port', str(port), '--bind', '127.0.0.1', '--shards', str(SHARDS),
             '--databases', '1', '--save', '', '--appendonly', 'no', '--dir', str(directory), *flags],
            stdout=self.log, stderr=subprocess.STDOUT, env=dict(os.environ, LC_ALL='C'))
        for _ in range(300):
            try:
                self.client = Client(port)
                if self.client.call('PING') == b'+PONG':
                    return
            except OSError:
                time.sleep(0.1)
        self.stop()
        raise SystemExit('the server did not become ready')

    def died(self):
        """The signal that ended the server, or None while it runs."""
        try:
            return -self.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            return None

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=60)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self.log.close()


def evict(boot):
    # Twenty 16 KiB values fill a shard's budget and leave it a small table. About 560 keys of
    # 330 bytes per shard need a 1,024-slot one and three quarters of the bytes, so the pass
    # evicts enough to finish that growth and then see a sparse table. Few values in many slots:
    # with the default samples, or with only one or two left, a victim search often finds none
    # and refuses the command first (not D9's subject).
    server = boot('--maxmemory', str(SHARDS * 330_000), '--maxmemory-policy', 'allkeys-random',
                  '--maxmemory-samples', '64')
    try:
        c = server.client
        c.pipeline([('SET', f'large:{i}', b'x' * 16384) for i in range(SHARDS * 60)])
        keys = [f'small:{i}' for i in range(SHARDS * 560)]
        value = b'v' * 330
        evicted = int(c.info('evicted_keys'))
        try:
            answer = c.call('MSET', *(a for k in keys for a in (k, value)))
        except ConnectionError:
            return False, f'MSET of {len(keys)} keys ended the server with signal {server.died()}'
        gone = int(c.info('evicted_keys')) - evicted
        missing = sum(v != value for v in c.call('MGET', *keys))
        ok = answer == b'+OK' and gone > 0 and not missing
        return ok, f'MSET of {len(keys)} keys: {answer.decode()}, {gone} evictions, {missing} keys missing'
    finally:
        server.stop()


def save(boot):
    server = boot()
    try:
        c = server.client
        for i in range(300):  # enough bytes to keep the capture busy
            c.call('SET', f'large:{i}', os.urandom(1 << 20))
        assert c.call('BGSAVE').startswith(b'+Background')
        added, refused, during = 0, [], 0
        while added < 400_000:
            answers = c.pipeline([('SET', f'new:{added + i}', 'v') for i in range(2000)])
            refused += [a for a in answers if a != b'+OK']
            added += len(answers)
            if int(c.info('rdb_bgsave_in_progress')):
                during = added
            elif added > 4 * during:
                break
        size = c.call('DBSIZE')
        status = c.info('rdb_last_bgsave_status')
        crossed = during >= SHARDS * 1100
        ok = crossed and not refused and size == 300 + added and status == b'ok'
        detail = f'{during} keys during the save, {added} in all, {len(refused)} refused'
        if refused:
            detail += f' ({refused[0].decode()})'
        if not crossed:
            detail += '; too few to cross the post-cut table'
        return ok, f'{detail}, DBSIZE {size}, save {status.decode()}'
    finally:
        server.stop()


def main():
    image, port, directory = sys.argv[1], int(sys.argv[2]), Path(sys.argv[3])
    cases = {'evict': evict, 'save': save}
    failed = 0
    for name in sys.argv[4:] or cases:
        for local in ('0', '1'):
            place = directory / f'{name}-{local}'
            place.mkdir(parents=True, exist_ok=True)
            try:
                ok, detail = cases[name](
                    lambda *flags: Server(image, port, place, '--read-local', local, *flags))
            finally:
                shutil.rmtree(place, ignore_errors=True)
            failed += not ok
            print('PASS' if ok else 'FAIL', name, f'read-local={local}:', detail, flush=True)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
