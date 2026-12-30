#!/usr/bin/env python3
"""What the persist13_* rows share: one pinned server with a directory of its own, connections on
a chosen worker, keys of a chosen owner, a worker kept busy by a script, and the checks' ledger.

The log has one writer, the last worker. A script that loops on a key of that worker keeps the
writer away from the file without any fault in the storage: everything the rows observe is how
the other workers and their clients fare meanwhile. No row measures speed."""
import atexit
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import threading
import time

import _lib
from _lib import Conn, RespError

LEGS = {
    'uring': [],
    'strict': ['--strict-order', '1'],
    'epoll': ['--net-io', 'epoll'],
    'db1': ['--databases', '1'],
    'readlocal': ['--read-local', '1'],
}


def clean(value):
    if isinstance(value, bytes):
        return value.decode(errors='backslashreplace')
    if isinstance(value, RespError):
        return 'ERR ' + str(value)
    if isinstance(value, dict):
        return {str(k): clean(v) for k, v in value.items()}
    if isinstance(value, (tuple, list, set)):
        return [clean(v) for v in value]
    return value


def listeners(port):
    return subprocess.check_output(['ss', '-ltnH', 'sport', '=', ':' + str(port)], text=True).strip()


class Run:
    """`memory`: the data lie in memory, if there is room. For rows that ask how fast the log goes on and not what
    the disk of this machine does: in a gate many others use it too."""

    def __init__(self, args, memory=False):
        self.args = args
        self.binary = Path(args.binary).resolve()
        self.path = args.output
        self.checks = []
        self.memory = None
        if memory and os.access('/dev/shm', os.W_OK) and shutil.disk_usage('/dev/shm').free > 8 << 30:
            for left in Path('/dev/shm').glob('persist13-*'):  # by a row that was killed
                if not Path('/proc', left.name.split('-')[1]).exists(): shutil.rmtree(left, True)
            self.memory = Path('/dev/shm/persist13-%d' % os.getpid())
            self.memory.mkdir()
            atexit.register(shutil.rmtree, self.memory, True)

    def data(self, label):
        if not self.memory: return self.path / label / 'data'
        for other in self.memory.iterdir():  # one case at a time
            if other.name != label: shutil.rmtree(other)
        return self.memory / label

    def check(self, label, actual, expected=True):
        passed = expected(actual) if callable(expected) else actual == expected
        self.checks.append(dict(label=label, passed=bool(passed), actual=clean(actual)))
        print('PASS' if passed else 'FAIL', label, '' if passed else repr(clean(actual)), flush=True)
        return passed

    def finish(self, name):
        result = dict(binary=str(self.binary),
                      sha256=hashlib.file_digest(self.binary.open('rb'), 'sha256').hexdigest(),
                      checks=self.checks)
        (self.path / 'results.json').write_text(json.dumps(result, indent=2) + '\n')
        failures = sum(not c['passed'] for c in self.checks)
        print(f'{name}: {failures} failed checks of {len(self.checks)}', flush=True)
        return failures


class Server:
    """One server process. A directory given by the caller is kept, so that a second Server can
    restart from the first one's files."""

    def __init__(self, run, label, extra=(), env=None, directory=None, binary=None, boot=30.0,
                 refusal=False):
        self.run, self.label, self.port = run, label, run.args.port
        self.path = run.path / label
        self.path.mkdir(parents=True, exist_ok=True)
        self.directory = Path(directory) if directory else run.data(label)
        self.directory.mkdir(exist_ok=True)
        self.binary = Path(binary).resolve() if binary else run.binary
        self.args = ['taskset', '-c', run.args.cores, str(self.binary), '--bind', '127.0.0.1',
                     '--port', str(self.port), '--dir', str(self.directory), '--protected-mode', 'no',
                     '--save', '', '--enable-debug-command', 'yes'] + [str(a) for a in extra]
        self.env = dict(os.environ, LC_ALL='C', **(env or {}))
        self.boot, self.exit, self.process = boot, None, None
        self.refusal, self.booted = refusal, False  # refusal: a boot that ends by itself is a result

    def __enter__(self):
        assert not listeners(self.port), ('occupied port', self.port)
        self.log_path = self.path / ('server.%d.log' % len(list(self.path.glob('server.*.log'))))
        self.log = self.log_path.open('wb')
        self.process = subprocess.Popen(self.args, stdout=self.log, stderr=subprocess.STDOUT,
                                        env=self.env, cwd=self.directory)
        deadline = time.monotonic() + self.boot
        while time.monotonic() < deadline and self.process.poll() is None:
            try:
                c = Conn('127.0.0.1', self.port, timeout=2.0)
                reply = c.cmd('PING')
                c.close()
                if reply == b'PONG':
                    self.booted = True
                    return self
            except (OSError, EOFError, TimeoutError):
                pass
            time.sleep(.02)
        if self.refusal and self.process.poll() is not None:
            self.exit = self.process.returncode
            return self
        self.__exit__(None, None, None)
        raise AssertionError('server did not boot: ' + self.text()[-2000:])

    def stop(self, sig=signal.SIGTERM, wait=60.0):
        if self.process.poll() is None:
            self.process.send_signal(sig)
            try:
                self.process.wait(timeout=wait)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=10)
                self.exit = 'hung'
        if self.exit is None:
            self.exit = self.process.returncode
        deadline = time.monotonic() + 5
        while listeners(self.port) and time.monotonic() < deadline:
            time.sleep(.02)
        return self.exit

    def __exit__(self, *_):
        self.stop()
        self.log.close()
        assert not listeners(self.port), ('port still open', self.port)

    def alive(self):
        return self.process.poll() is None

    def text(self):
        if not self.log.closed: self.log.flush()
        return self.log_path.read_text(errors='replace')

    def conn(self, timeout=30.0):
        return Conn('127.0.0.1', self.port, timeout=timeout)

    def on(self, tid, timeout=30.0, count=1):
        """Connections that worker `tid` serves."""
        return _lib.landed(lambda: self.conn(timeout), lambda c: c.cmd('DEBUG', 'IO-THREAD'), tid, count)

    def owners(self, prefix='k', candidates=4000):
        """{owner: {shard: [keys]}} for keys named prefix:N."""
        keys = ['%s:%d' % (prefix, i) for i in range(candidates)]
        c = self.conn()
        table = {}
        for key, (sid, owner) in zip(keys, _lib.shards_of(c, keys)):
            table.setdefault(owner, {}).setdefault(sid, []).append(key)
        c.close()
        return table

    def cpu_ticks(self):
        """{kernel thread id: user + system ticks} of the server's threads."""
        ticks = {}
        base = '/proc/%d/task' % self.process.pid
        for tid in os.listdir(base):
            try:
                fields = open('%s/%s/stat' % (base, tid)).read().rsplit(')', 1)[1].split()
                ticks[int(tid)] = int(fields[11]) + int(fields[12])
            except (OSError, IndexError, ValueError):
                pass
        return ticks

    def rss(self):
        try:
            for line in open('/proc/%d/status' % self.process.pid):
                if line.startswith('VmRSS:'):
                    return int(line.split()[1]) * 1024
        except OSError:
            pass
        return 0


LOOP = 'local i = 0 while i < tonumber(ARGV[1]) do i = i + 1 end return i'


class Busy:
    """Keeps one worker inside a script for about `seconds`, on a connection of its own. The loop
    is counted, not timed: a short one first tells how many rounds a second holds here."""

    def __init__(self, server, key, seconds):
        self.conn = server.conn(timeout=seconds * 20 + 120)
        probe = 20_000_000
        begin = time.monotonic()
        assert self.conn.cmd('EVAL', LOOP, 1, key, probe) == probe
        self.rounds = int(probe / (time.monotonic() - begin) * seconds)
        self.key, self.started, self.ended, self.reply = key, None, None, None
        self.thread = threading.Thread(target=self._run, daemon=True)

    def _run(self):
        try:
            self.reply = self.conn.cmd('EVAL', LOOP, 1, self.key, self.rounds)
        except (OSError, EOFError, TimeoutError) as error:
            self.reply = error
        self.ended = time.monotonic()

    def start(self, settle=.15):
        self.started = time.monotonic()
        self.thread.start()
        time.sleep(settle)  # the script is running before the caller's first command
        return self

    def running(self):
        return self.ended is None

    def join(self, timeout=600):
        self.thread.join(timeout)
        self.conn.close()
        return self.ended - self.started if self.ended else None


class Load(threading.Thread):
    """A closed loop on one connection: pipelines of one SET per shard of its worker, every key
    its own. Keeps the time at which each pipeline was answered and the last acknowledged value
    of every key."""

    def __init__(self, conn, shards, slot, slots, size=16):
        super().__init__(daemon=True)
        self.conn, self.shards, self.slot, self.slots = conn, shards, slot, slots
        self.pad = 'v' * size
        self.stop = threading.Event()
        self.done, self.errors, self.acked, self.dead, self.ok = [], [], {}, None, 0

    def run(self):
        sids = sorted(self.shards)
        i = 0
        try:
            while not self.stop.is_set():
                keys = []
                for sid in sids:
                    mine = self.shards[sid][self.slot::self.slots]
                    keys.append(mine[i % len(mine)])
                value = '%d:%d:%s' % (self.slot, i, self.pad)
                self.conn.raw(b''.join(_lib.encode('SET', key, value) for key in keys))
                for key in keys:
                    reply = self.conn.read()
                    if reply == b'OK':
                        self.acked[key] = value
                        self.ok += 1
                    else:
                        self.acked[key] = None  # nobody can say what the log holds for it
                        self.errors.append(str(reply)[:120])
                self.done.append(time.monotonic())
                i += 1
        except (OSError, EOFError, TimeoutError) as error:
            self.dead = repr(error)[:120]

    def gap(self, begin, end):
        """The longest time without an answered pipeline between `begin` and `end`."""
        marks = [begin] + [t for t in self.done if begin <= t <= end] + [end]
        return max(b - a for a, b in zip(marks, marks[1:]))

    def since(self, mark):
        return sum(1 for t in self.done if t >= mark)


def restart_holds(server_factory, loads, run, label):
    """A second boot from the same files has the last acknowledged value of every key."""
    want = {}
    for load in loads:
        want.update(load.acked)
    keys = [k for k, v in want.items() if v is not None]
    with server_factory() as again:
        c = again.conn()
        got = []
        for at in range(0, len(keys), 500):
            part = keys[at:at + 500]
            c.raw(b''.join(_lib.encode('GET', key) for key in part))
            got += [c.read() for _ in part]
        c.close()
    wrong = [(k, clean(g), want[k]) for k, g in zip(keys, got) if g is None or g.decode() != want[k]]
    run.check(label + ': a restart has every acknowledged value (%d keys)' % len(keys), wrong[:5], [])
    return not wrong
