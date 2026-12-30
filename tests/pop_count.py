#!/usr/bin/env python3
"""No element is lost, and none is popped twice, while consumers wait at several keys and shards change hands.

Producers give every element a number of its own: single pushes, transactions and scripts that fill two keys, elements and whole lists
that move on to another key. Consumers take with every command that pops from several keys. Beside them shards go to other workers,
saves run and waiting clients are sent away (CLIENT UNBLOCK). At the end the consumers empty the keys, and the numbers are compared.
Then pipelines of pushes and of pops that wait at most 1 ms: every command has to be answered.

  pop_count.py --binary build/tomokv [--port 28250] [--cores 0-3] [--seconds 5] [--modes default,strict,epoll,one-db,log,readlocal-reorder]
"""
import argparse
import collections
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

MODES = {
    'default': [], 'strict': ['--strict-order', '1'], 'epoll': ['--net-io', 'epoll'], 'one-db': ['--databases', '1'],
    'log': ['--appendonly', 'yes'], 'readlocal-reorder': ['--read-local', '1', '--reorder', '1'],
    'strict-epoll': ['--strict-order', '1', '--net-io', 'epoll', '--databases', '1'],
}
LISTS = ['pc:l%d' % i for i in range(5)]
ZSETS = ['pc:z%d' % i for i in range(5)]
PUSH2 = "redis.call('RPUSH', KEYS[1], ARGV[1]); redis.call('RPUSH', KEYS[2], ARGV[2]); return 1"
ZADD2 = "redis.call('ZADD', KEYS[1], ARGV[1], ARGV[1]); redis.call('ZADD', KEYS[2], ARGV[2], ARGV[2]); return 1"


class Conn:
    def __init__(self, port):
        self.s = socket.create_connection(('127.0.0.1', port))
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.s.settimeout(30)
        self.f = self.s.makefile('rb')

    def send(self, *commands):
        self.s.sendall(b''.join(b'*%d\r\n' % len(c) + b''.join(b'$%d\r\n%s\r\n' % (len(x), x) for x in (str(v).encode() for v in c))
                                for c in commands))

    def ask(self, *commands):
        """Sends them together. The last reply, or the error among them."""
        self.send(*commands)
        out = [self.reply() for _ in commands]
        for r in out:
            if isinstance(r, Exception):
                return r
        return out[-1]

    def reply(self):
        line = self.f.readline()
        if not line:
            raise ConnectionError('the server has closed the connection')
        kind, rest = line[:1], line[1:-2]
        if kind == b'+':
            return rest.decode()
        if kind == b'-':
            return RuntimeError(rest.decode())
        if kind == b':':
            return int(rest)
        n = int(rest)
        if n < 0:
            return None
        if kind == b'$':
            return self.f.read(n + 2)[:-2].decode()
        return [self.reply() for _ in range(n)]


def taken(reply):
    """The elements in the reply of any of these commands."""
    if reply is None:
        return []
    key, rest = reply[0], reply[1:]
    if len(rest) == 2:             # BZPOPMIN: key, member, score
        return [rest[0]]
    if isinstance(rest[0], str):   # BLPOP: key, element
        return [rest[0]]
    return [x[0] if isinstance(x, list) else x for x in rest[0]]


class Run:
    def __init__(self, port, seconds, seed):
        self.port, self.end, self.seed = port, time.time() + seconds, seed
        self.lock = threading.Lock()
        self.next, self.pushed, self.popped, self.kinds, self.errors = 0, 0, collections.Counter(), collections.Counter(), []
        self.producing = True

    def numbers(self, n):
        with self.lock:
            first = self.next
            self.next += n
        return list(range(first, first + n))

    def fail(self, text):
        with self.lock:
            self.errors.append(text)

    def guard(self, work, i):
        try:
            work(Conn(self.port), random.Random(self.seed * 1000 + i))
        except Exception as e:
            self.fail('%s: %r' % (work.__name__, e))

    def producer(self, c, rng):
        while time.time() < self.end and not self.errors:
            a, b = rng.sample(LISTS, 2)
            y, z = rng.sample(ZSETS, 2)
            what = rng.randrange(8)
            if what < 2:
                n = self.numbers(rng.choice((1, 1, 2, 5)))
                r = c.ask(('RPUSH', a, *n))
            elif what == 2:
                n = self.numbers(2)
                r = c.ask(('MULTI',), ('RPUSH', a, n[0]), ('RPUSH', b, n[1]), ('EXEC',))
            elif what == 3:
                n = self.numbers(2)
                r = c.ask(('EVAL', PUSH2, 2, a, b, *n))
            elif what == 4:
                n = self.numbers(1)
                r = c.ask(('ZADD', y, n[0], n[0]))
            elif what == 5:
                n = self.numbers(2)
                r = c.ask(('EVAL', ZADD2, 2, y, z, *n))
            elif what == 6:
                n = self.numbers(2)
                r = c.ask(('MULTI',), ('ZADD', y, n[0], n[0]), ('ZADD', z, n[1], n[1]), ('EXEC',))
            else:
                n = []
                r = c.ask(('LMOVE', a, b, 'LEFT', 'RIGHT') if rng.random() < .5 else ('RENAMENX', a, b))
                if isinstance(r, RuntimeError) and 'no such key' in str(r):
                    r = None
            if isinstance(r, Exception):
                return self.fail('push: %s' % r)
            with self.lock:
                self.pushed += len(n)
            if rng.random() < .3:
                time.sleep(rng.random() * .001)   # the consumers have to wait now and then

    def consumer(self, c, rng):
        nothing = 0
        while nothing < 40 and not self.errors:
            lists = rng.sample(LISTS, rng.randint(2, 4))
            zsets = rng.sample(ZSETS, rng.randint(2, 4))
            wait = round(rng.uniform(.002, .05), 3) if self.producing else .001
            command = rng.choice((
                ('BLPOP', *lists, wait), ('BRPOP', *lists, wait), ('BLMPOP', wait, len(lists), *lists, 'LEFT', 'COUNT', 3),
                ('LMPOP', len(lists), *lists, 'RIGHT', 'COUNT', 2), ('BZPOPMIN', *zsets, wait), ('BZPOPMAX', *zsets, wait),
                ('BZMPOP', wait, len(zsets), *zsets, 'MIN', 'COUNT', 2), ('ZMPOP', len(zsets), *zsets, 'MAX')))
            r = c.ask(command)
            if isinstance(r, Exception):
                return self.fail('%s: %s' % (command[0], r))
            got = taken(r)
            with self.lock:
                self.popped.update(got)
                self.kinds[command[0]] += bool(got)
                self.kinds['nothing'] += not got
            nothing = 0 if got or self.producing else nothing + 1

    def beside(self, c, rng):
        """Moves shards of the keys to other workers, saves, sends waiting clients away."""
        where = [r for r in c.ask(('DEBUG', 'SHARDS', *LISTS, *ZSETS))]
        shards, workers = [r[0] for r in where], 1 + max(r[1] for r in where)
        while time.time() < self.end and not self.errors:
            what = rng.random()
            if what < .8:
                name, r = 'moves of shards', c.ask(('DEBUG', 'HANDOFF', rng.choice(shards), rng.randrange(workers)))
            elif what < .83:
                name, r = 'saves', c.ask(('BGSAVE',))
            else:
                ids = [int(l.split('id=')[1].split()[0]) for l in c.ask(('CLIENT', 'LIST')).split('\n') if ' flags=b' in l]
                name, r = 'unblocked', c.ask(('CLIENT', 'UNBLOCK', rng.choice(ids))) if ids else 0
            with self.lock:
                self.kinds[name] += not isinstance(r, Exception) and r != 0
            time.sleep(.001)

    def pipelines(self, rounds=320):
        """The time of a pop runs out while it is being put down at its keys, or while it runs. (Lane eventorder's program.)"""
        rng = random.Random(self.seed)
        conns = [Conn(self.port) for _ in range(12)]
        for c in conns:
            c.s.settimeout(5)

        def command():
            a, b, c = rng.sample(LISTS, 3)
            return rng.choice((('LPUSH', a, 'x'), ('RPUSH', a, 'x'), ('LPUSH', b, 'x'), ('LPOP', a), ('BLPOP', a, b, c, '0.001'),
                               ('BRPOP', b, a, '0.001'), ('BLMPOP', '0.001', 2, a, b, 'LEFT'), ('DEL', a, b)))
        for _ in range(rounds):
            sent = [[command() for _ in range(6)] for _ in conns]
            for c, batch in zip(conns, sent):
                c.send(*batch)
            for c, batch in zip(conns, sent):
                for one in batch:
                    try:
                        c.reply()
                    except TimeoutError:
                        return self.fail('no reply to %s after %d of a pipeline' % (' '.join(map(str, one)), self.kinds['in pipelines']))
                    self.kinds['in pipelines'] += 1

    def run(self, producers, consumers):
        c = Conn(self.port)
        c.ask(('FLUSHALL',))
        first = [threading.Thread(target=self.guard, args=(self.producer, i)) for i in range(producers)]
        first.append(threading.Thread(target=self.guard, args=(self.beside, 99)))
        rest = [threading.Thread(target=self.guard, args=(self.consumer, 100 + i)) for i in range(consumers)]
        for t in first + rest:
            t.start()
        for t in first:
            t.join()
        self.producing = False
        for t in rest:
            t.join()
        left = [x for k in LISTS for x in c.ask(('LRANGE', k, 0, -1))] + [x for k in ZSETS for x in c.ask(('ZRANGE', k, 0, -1))]
        twice = [x for x, n in self.popped.items() if n > 1]
        lost = self.pushed - len(self.popped) - len(left)
        return left, twice, lost


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, default=28250)
    p.add_argument('--cores', default='0-3')
    p.add_argument('--seconds', type=float, default=5)
    p.add_argument('--seed', type=int, default=1)
    p.add_argument('--modes', default='default,strict,epoll,one-db,log,readlocal-reorder,strict-epoll')
    a = p.parse_args()
    bad = 0
    for mode in a.modes.split(','):
        d = tempfile.mkdtemp(prefix='popcount.')
        server = subprocess.Popen(['taskset', '-c', a.cores, a.binary, '--port', str(a.port), '--bind', '127.0.0.1', '--dir', d, '--save', '',
                                   '--enable-debug-command', 'yes', *MODES[mode]], stdout=open(d + '/log', 'w'), stderr=subprocess.STDOUT)
        try:
            for _ in range(200):
                try:
                    Conn(a.port).ask(('PING',))
                    break
                except OSError:
                    time.sleep(.05)
            run = Run(a.port, a.seconds, a.seed)
            left, twice, lost = run.run(4, 12)
            if not run.errors:
                run.pipelines()
            ok = not (run.errors or left or twice or lost)
            bad += not ok
            print('%s %-18s %7d elements, popped %7d; left %d, twice %d, lost %d; %s%s' % (
                'ok  ' if ok else 'FAIL', mode, run.pushed, len(run.popped), len(left), len(twice), lost,
                ', '.join('%s %d' % x for x in sorted(run.kinds.items())), '; ' + '; '.join(run.errors[:3]) if run.errors else ''), flush=True)
            if server.poll() is not None:
                bad += 1
                print('FAIL %s: the server has ended (%s), see %s/log' % (mode, server.returncode, d))
                continue
        finally:
            server.terminate()
            try:
                server.wait(20)
            except subprocess.TimeoutExpired:
                bad += 1
                print('FAIL %s: the server does not end' % mode)
                server.kill()
                server.wait()
        if not bad:
            shutil.rmtree(d, ignore_errors=True)
    print('PASS' if not bad else 'FAIL')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
