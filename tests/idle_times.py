#!/usr/bin/env python3
"""A server without work sleeps, and each time that it honours wakes it (docs/design/sleep-and-wakeup.md, "Times").

Every sleep used to end after 50 ms at the latest, and the cron woke every worker ten times a second. So a
time that nobody had written down was honoured all the same. Now a sleep has no other end than a message, a
completion or a time of this list. Two parts, each on a server that has just worked:
- rest: when the cron has gone round once more, no thread wakes any more, neither without clients nor with
  idle ones;
- times: for each of them the server is left alone. What has to happen is seen at a socket, in the server's
  log or in its directory, never with a command, because that would wake it."""
import argparse
import os
from pathlib import Path
import re
import socket
import statistics
import sys
import threading
import time
import traceback

from authfix import Run, Server
from versions_kept import frame, stat


def wakes(pid):
    """Per thread, how often it has gone to sleep, and how long it has run (ticks of 10 ms): one that never
    sleeps has not come to rest either. The kernel's own helpers of io_uring (iou-wrk) are not ours."""
    out = {}
    for tid in os.listdir(f'/proc/{pid}/task'):
        try:
            text = Path(f'/proc/{pid}/task/{tid}/status').read_text()
            ran = Path(f'/proc/{pid}/task/{tid}/stat').read_text().rpartition(')')[2].split()[11:13]
        except OSError:
            continue
        if not text.startswith('Name:\tiou-'):
            out[tid] = int(re.search(r'\nvoluntary_ctxt_switches:\s+(\d+)', text)[1]) + sum(map(int, ran))
    return out


def woken(pid, seconds):
    before = wakes(pid)
    time.sleep(seconds)
    after = wakes(pid)
    return sum(after[t] - before.get(t, 0) for t in after)


def settle(pid, limit=20):
    """Seconds until no thread has woken for a whole second, or None."""
    begin = time.monotonic()
    while time.monotonic() - begin < limit:
        if not woken(pid, 1):
            return round(time.monotonic() - begin, 1)
    return None


def work(server):
    """Some of everything: versions, scripts, transactions, streams, a queue, large replies."""
    with server.client() as c:
        c.sock.settimeout(30)
        for i in range(50):
            c.cmd('MSET', *sum(([f'w{i}:{k}', 'v' * 200] for k in range(8)), []))
            c.cmd('MGET', *(f'w{i}:{k}' for k in range(8)))
        for _ in range(20):
            for command in (('MULTI',), ('INCR', 'n1'), ('INCR', 'n2'), ('EXEC',)):
                c.cmd(*command)
            c.cmd('EVAL', "redis.call('SET',KEYS[1],1); return redis.call('SET',KEYS[2],1)", 2, 'e1', 'e2')
            c.cmd('LPUSH', 'list', 'a')
            c.cmd('BLMOVE', 'list', 'other', 'LEFT', 'RIGHT', 1)
        c.cmd('SET', 'big', 'b' * 300000)
        for _ in range(5):
            c.cmd('GET', 'big')
        c.cmd('UNLINK', 'big', 'list', 'other', *(f'w{i}:{k}' for i in range(50) for k in range(8)))


def silent_clients(server):
    """One of each kind that can be silent for hours."""
    kinds = {
        'subscriber': [('SUBSCRIBE', 'ch')], 'pattern': [('PSUBSCRIBE', 'p*')], 'monitor': [('MONITOR',)],
        'blocked': [('BLPOP', 'never1', 'never2', 0)], 'stream': [('XREAD', 'BLOCK', 0, 'STREAMS', 'never3', '$')],
        'transaction': [('WATCH', 'n1'), ('MULTI',), ('SET', 'q', 1)], 'resp3': [('HELLO', 3)],
        'tracking': [('HELLO', 3), ('CLIENT', 'TRACKING', 'ON'), ('GET', 'q')],
        'broadcast': [('HELLO', 3), ('CLIENT', 'TRACKING', 'ON', 'BCAST')], 'wait': [('SET', 'q', 1), ('WAIT', 1, 0)],
        'transaction with a script': [('MULTI',), ('EVAL', "return redis.call('get', 'q')", 1, 'q')],
        'no replies': [('CLIENT', 'REPLY', 'OFF'), ('SET', 'q', 2)],
        'half a command': [], 'name': [('CLIENT', 'SETNAME', 'x')], 'other database': [('SELECT', 0)],
    }
    keep = {}
    for name, commands in kinds.items():
        c = server.client().__enter__()
        c.sock.sendall(b''.join(frame(*command) for command in commands))
        if not commands:
            c.sock.sendall(b'*3\r\n$3\r\nSET\r\n$4\r\nhalf\r\n$100000\r\n' + b'h' * 50000)
        if name == 'monitor':  # it shows a queued command only if it began before the command was queued
            assert c.sock.recv(5, socket.MSG_WAITALL) == b'+OK\r\n'
        keep[name] = c
    time.sleep(.2)
    return keep


def queued_record(silent):
    """MONITOR shows a queued command when its EXEC ends, also when everybody was asleep: seconds until then."""
    seen = silent['monitor'].sock
    seen.settimeout(.2)
    try:
        while seen.recv(1 << 16):
            pass
    except TimeoutError:
        pass
    seen.settimeout(5)
    begin, text = time.monotonic(), b''
    silent['transaction'].sock.sendall(frame('EXEC'))
    while b'"SET" "q" "1"' not in text:
        text += seen.recv(1 << 16)
    return time.monotonic() - begin


def rest(run, label, server):
    pid = server.process.pid
    work(server)
    took = settle(pid)
    run.check(f'{label} rest: after some work the server falls asleep (s)', took, lambda s: s is not None and s < 10)
    run.check(f'{label} rest: then no thread wakes, without clients', woken(pid, 3), 0)
    idle = [server.client().__enter__() for _ in range(100)]
    try:
        for c in idle:
            c.cmd('PING')
        work(server)
        took = settle(pid)
        run.check(f'{label} rest: the same with 100 idle clients (s)', took, lambda s: s is not None and s < 12)
        run.check(f'{label} rest: then no thread wakes, with 100 idle clients', woken(pid, 3), 0)
        begin = time.monotonic()
        run.check(f'{label} rest: a command is answered at once', [c.cmd('PING') for c in idle[:20]], [b'PONG'] * 20)
        run.check(f'{label} rest: also from asleep (ms per command)', round((time.monotonic() - begin) * 50, 2), lambda v: v < 5)
        silent = silent_clients(server)
        idle += silent.values()
        took = settle(pid)
        run.check(f'{label} rest: the same with silent clients of every kind (s)', took, lambda s: s is not None and s < 12)
        run.check(f'{label} rest: then no thread wakes, with silent clients of every kind', woken(pid, 3), 0)
        run.check(f'{label} rest: the record of a queued command reaches MONITOR with its EXEC (s)', queued_record(silent),
                  lambda s: s < .2)
    finally:
        for c in idle:
            c.__exit__(None, None, None)


def full(run, label, server):
    """Under a memory limit, with a dataset that has reached it. The owners ask each other for turns, to give
    room back and to evict. When the writes end, that ends as well."""
    with server.client() as c:
        for i in range(0, 60000, 500):
            c.sock.sendall(b''.join(frame('SET', f'm{i + k}', 'v' * 1000) for k in range(500)))
            for _ in range(500):
                c.read()
        run.check(f'{label} full: keys were evicted', stat(c, 'evicted_keys')[0], lambda n: n > 1000)
        took = settle(server.process.pid)
        run.check(f'{label} full: the server falls asleep (s)', took, lambda s: s is not None and s < 12)
        run.check(f'{label} full: then no thread wakes', woken(server.process.pid, 3), 0)
        run.check(f'{label} full: and it still takes writes', c.cmd('SET', 'one more', 'v' * 1000), b'OK')


class Waits:
    """Things that have to happen at their time, all on the same sleeping server."""
    def __init__(self, server):
        self.server, self.results, self.threads = server, {}, []

    def add(self, name, due, fn):
        def body():
            try:
                self.results[name] = fn()
            except Exception as error:
                self.results[name] = repr(error)
        thread = threading.Thread(target=body)
        thread.start()
        self.threads.append((name, due, thread))

    def blocking(self, name, due, *command, nil=True):
        c = self.server.client().__enter__()
        c.sock.settimeout(due + 6)
        def fn():
            begin = time.monotonic()
            reply = c.cmd(*command)
            took = time.monotonic() - begin
            c.__exit__(None, None, None)
            return took if not nil or reply is None else (took, reply)
        self.add(name, due, fn)


def times(run, label, server, late):
    in_time = lambda due: lambda took: isinstance(took, float) and due - .002 <= took <= due + late
    with server.client() as c, server.client() as events:
        c.cmd('CONFIG', 'SET', 'notify-keyspace-events', 'Exh')
        events.sock.settimeout(12)
        events.cmd('SUBSCRIBE', '__keyevent@0__:expired', '__keyevent@0__:hexpired')
        events.read()
        settle(server.process.pid)
        waits = Waits(server)
        begin = time.monotonic()
        c.cmd('HSET', 'fields', 'a', 1, 'b', 2)
        c.cmd('SET', 'soon', 1, 'PX', 1700)
        c.cmd('SET', 'later', 1, 'PX', 4300)
        c.cmd('HPEXPIRE', 'fields', 2600, 'FIELDS', 1, 'a')
        seen = {}
        def listen():
            while len(seen) < 3:
                key = events.read()[2]
                seen[key] = time.monotonic() - begin
            return seen
        waits.add('events', 0, listen)
        waits.blocking('BLPOP', 1.3, 'BLPOP', 'none1', 'none2', 1.3)
        waits.blocking('BLMOVE', 2.1, 'BLMOVE', 'none3', 'none4', 'LEFT', 'LEFT', 2.1)
        waits.blocking('XREAD', 1.9, 'XREAD', 'BLOCK', 1900, 'STREAMS', 'none5', '$')
        waits.blocking('WAIT', 1.4, 'WAIT', 1, 1400, nil=False)
        for name, due, thread in waits.threads:
            thread.join(20)
            if name != 'events':
                run.check(f'{label} times: {name} with a timeout of {due} s', waits.results.get(name), in_time(due))
        for key, due in ((b'soon', 1.7), (b'fields', 2.6), (b'later', 4.3)):
            run.check(f'{label} times: {key.decode()} expires after {due} s, with a notice', seen.get(key), in_time(due))
        # The pause of all clients, and a command that came during it.
        with server.client() as held:
            begin = time.monotonic()
            c.cmd('CLIENT', 'PAUSE', 1600, 'ALL')
            held.cmd('PING')
            run.check(f'{label} times: a command during CLIENT PAUSE of 1.6 s', time.monotonic() - begin, in_time(1.6))
        c.cmd('CONFIG', 'SET', 'notify-keyspace-events', '')


def kept_keys(run, label, server):
    """In strict order a script over several shards keeps their keys until its record is cleared away, which nobody announces.
    Keys whose time comes meanwhile go at their time all the same, and not with the next beat."""
    script = "for _, key in ipairs(KEYS) do redis.call('GET', key) end"
    late = []
    with server.client() as c, server.client() as events:
        c.cmd('CONFIG', 'SET', 'notify-keyspace-events', 'Ex')
        events.sock.settimeout(5)
        events.cmd('SUBSCRIBE', '__keyevent@0__:expired')
        for turn in range(40):
            keys = [f'kept:{turn}:{i}' for i in range(4)]
            for key in keys:
                c.cmd('SET', key, 1, 'PX', 30)
            begin = time.monotonic()
            c.cmd('EVAL', script, len(keys), *keys)
            for _ in keys:
                events.read()
            late.append(time.monotonic() - begin - .03)
        c.cmd('CONFIG', 'SET', 'notify-keyspace-events', '')
    run.check(f'{label} times: keys that a script has just read expire at their time (median, s late)', statistics.median(late), lambda s: s < .015)


def closed_after(sock, limit):
    """Seconds until the server closes the connection."""
    begin = time.monotonic()
    sock.settimeout(limit)
    try:
        while sock.recv(1 << 16):
            pass
    except TimeoutError:
        return None
    except OSError:
        pass
    return time.monotonic() - begin


def client_times(run, label, server):
    log = server.path / 'server.log'
    with server.client() as c:
        # A soft limit of the output: the reader takes nothing, so nothing arrives at the server.
        c.cmd('SET', 'big', 'b' * 1000000)
        c.cmd('CONFIG', 'SET', 'client-output-buffer-limit', 'normal 0 100000 2')
        slow = socket.create_connection(('127.0.0.1', server.port))
        slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        begin = time.monotonic()
        slow.sendall(b'*2\r\n$3\r\nGET\r\n$3\r\nbig\r\n' * 40)
        found = None
        while found is None and time.monotonic() - begin < 9:
            time.sleep(.05)
            if 'overcoming of output buffer limits' in log.read_text(errors='replace'):
                found = time.monotonic() - begin
        run.check(f'{label} times: a reader over a soft limit of 2 s is closed after 2 to 5 s', found,
                  lambda s: s is not None and 1.9 < s < 5)
        slow.close()
        c.cmd('CONFIG', 'SET', 'client-output-buffer-limit', 'normal 0 0 0')
        c.cmd('DEL', 'big')
        # `timeout`: a silent client.
        c.cmd('CONFIG', 'SET', 'timeout', 2)
        took = [closed_after(s, 9) for s in [socket.create_connection(('127.0.0.1', server.port))]]
        run.check(f'{label} times: a silent client is closed by timeout 2 after 2 to 5 s', took[0],
                  lambda s: s is not None and 1.9 < s < 5)
    with server.client() as c:
        c.cmd('CONFIG', 'SET', 'timeout', 0)


def largest_client(run, label, server):
    """maxmemory-clients: the worker of the largest client sleeps when others make the sum too large."""
    with server.client() as c:
        big = server.client().__enter__()
        big.cmd('CLIENT', 'SETNAME', 'largest')
        big.sock.sendall(b'*2\r\n$3\r\nSET\r\n$2000000\r\n' + b'q' * 1500000)  # an unfinished command
        settle(server.process.pid)
        c.cmd('CONFIG', 'SET', 'maxmemory-clients', '1mb')
        took = closed_after(big.sock, 9)
        run.check(f'{label} times: the largest client goes at once when the limit is passed (s)', took, lambda s: s is not None and s < 1)
        c.cmd('CONFIG', 'SET', 'maxmemory-clients', 0)
        big.__exit__(None, None, None)


def schedule(run, label, server):
    """`save 2 1`: one change, and nobody comes any more."""
    with server.client() as c:
        c.cmd('SAVE')
        dump, = Path(server.directory).glob('dump.*')
        settle(server.process.pid)
        before = dump.stat().st_mtime_ns
        c.cmd('CONFIG', 'SET', 'save', '2 1')
        c.cmd('SET', 'changed', 1)
        begin = time.monotonic()
        while dump.stat().st_mtime_ns == before and time.monotonic() - begin < 12:
            time.sleep(.05)
        run.check(f'{label} times: one change is saved 2 to 5 s later', time.monotonic() - begin, lambda s: s < 5)
        c.cmd('CONFIG', 'SET', 'save', '')
        run.check(f'{label} times: and once', wait_same(dump, 2.5), True)


def scheduled_save(run, label, server):
    """BGSAVE SCHEDULE while the log is rewritten. The worker that starts the save later may be asleep."""
    with server.client() as c:
        c.sock.settimeout(60)
        dump, = Path(server.directory).glob('dump.*')
        value = 'v' * 1000
        for i in range(0, 40000, 200):
            c.sock.sendall(b''.join(frame('SET', f'p{k}', value) for k in range(i, i + 200)))
            for _ in range(200):
                c.read()
        settle(server.process.pid)
        before = dump.stat().st_ino
        c.cmd('BGREWRITEAOF')
        asked = c.cmd('BGSAVE', 'SCHEDULE')
        begin = time.monotonic()
        while dump.stat().st_ino == before and time.monotonic() - begin < 20:
            time.sleep(.02)
        run.check(f'{label} times: a save that was asked for during a rewrite follows it (s)', (asked, time.monotonic() - begin),
                  lambda v: b'scheduled' in v[0] and v[1] < 10)
        c.cmd('FLUSHALL')


def registered_again(run, label, server):
    """DEBUG RELOAD brings back an older order of the databases, and a blocked client with it."""
    if server.run.args.databases == 1:
        return
    with server.client() as c, server.client() as blocked:
        c.sock.settimeout(30)
        blocked.sock.settimeout(10)
        for turn in range(5):
            c.cmd('SAVE')
            c.cmd('SWAPDB', 0, 1)
            blocked.sock.sendall(b''.join(b'$%d\r\n%s\r\n' % (len(x), x) if x else b'*4\r\n'
                                          for x in (b'', b'BLPOP', b'again1', b'again2', b'0')))
            time.sleep(.05)
            c.cmd('DEBUG', 'RELOAD', 'NOSAVE')
            time.sleep(.05)
            c.cmd('RPUSH', 'again2', turn)
            begin = time.monotonic()
            try:
                reply = blocked.read()
            except OSError as error:
                reply = repr(error)
            run.check(f'{label} times: a blocked client is served behind DEBUG RELOAD, round {turn + 1}',
                      (reply, time.monotonic() - begin < 1), ([b'again2', b'%d' % turn], True))


def wait_same(path, seconds):
    before = path.stat().st_mtime_ns
    time.sleep(seconds)
    return path.stat().st_mtime_ns == before


def clock_watch(run, label, server):
    """Nobody can set the clock of a test machine. The kernel shows what it will report: a timer of the wall
    clock (0) with an absolute time (1) that is cancelled when the clock is set (2)."""
    found = []
    for fd in Path(f'/proc/{server.process.pid}/fdinfo').iterdir():
        try:
            text = fd.read_text()
        except OSError:  # a connection that has just closed
            continue
        if 'clockid: 0\n' in text:
            found.append(re.search(r'settime flags: (\d+)', text)[1])
    run.check(f'{label} times: somebody hears when the wall clock is set', found, ['03'])


def log_times(run, label, server, late):
    """The log is synced once a second, and WAITAOF hears of it. Its own timeout is a time as well. How long
    the sync takes is up to the disk, so the limits leave it time: without the deadline it would never come."""
    settle(server.process.pid)
    waits = Waits(server)
    with server.client() as c:
        c.sock.settimeout(12)
        c.cmd('SET', 'logged', 1)
        begin = time.monotonic()
        reply = c.cmd('WAITAOF', 1, 0, 0)
        took = time.monotonic() - begin
        run.check(f'{label} times: a write is synced within a second (s), WAITAOF {reply}', took, lambda s: s < 3)
        # It waits for the sync of the next second, and then nobody would sync any more: whoever waits asks
        # for it, and the writer of the log may be asleep.
        with server.client() as other:
            for turn in range(5):
                c.cmd('CONFIG', 'SET', 'appendfsync', 'everysec')
                c.cmd('SET', 'logged', turn)
                c.cmd('WAITAOF', 1, 0, 0)
                c.sock.sendall(frame('SET', 'logged', -turn) + frame('WAITAOF', 1, 0, 5000))
                c.read()
                time.sleep(.05)
                begin = time.monotonic()
                other.cmd('CONFIG', 'SET', 'appendfsync', 'no')
                reply = c.read()
                run.check(f'{label} times: a sync that no policy brings any more comes at once for WAITAOF, round {turn + 1} (s), {reply}',
                          (reply, time.monotonic() - begin < 3), ([1, 0], True))
        c.cmd('CONFIG', 'SET', 'appendfsync', 'everysec')
        begin = time.monotonic()
        reply = c.cmd('WAITAOF', 1, 1, 1200)
        run.check(f'{label} times: WAITAOF with a timeout of 1.2 s (no replica), {reply}', time.monotonic() - begin,
                  lambda s: 1.198 <= s <= 1.2 + late)


def rewrites(run, label, server):
    """A rewrite of the log begins on the log's writer. He is asleep when somebody asks for one, or a save has to end first."""
    log = Path(server.directory) / 'appendonlydir'
    files = lambda: sorted((p.name, p.stat().st_ino) for p in log.iterdir())
    clients = [server.client() for _ in range(4)]  # on several workers
    for turn, c in enumerate(clients):
        settle(server.process.pid)
        before = files()
        if turn == 3:
            c.cmd('BGSAVE')
        reply = c.cmd('BGREWRITEAOF')
        begin = time.monotonic()
        while time.monotonic() - begin < 5:
            try:
                if files() != before:
                    break
            except FileNotFoundError:  # one was renamed between the two calls
                break
            time.sleep(.005)
        run.check(f'{label} times: BGREWRITEAOF at rest{" during a save" * (turn == 3)} begins at once, round {turn + 1} (s), {reply}',
                  time.monotonic() - begin, lambda s: s < 1)
        time.sleep(.5)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--late', type=float, default=.15, help='seconds after its time that something may happen on a busy machine')
    p.add_argument('--legs', default='uring-0-16-0,epoll-0-1-0,uring-1-16-0,epoll-0-16-1',
                   help='engine-strict-databases-readlocal, comma separated')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    # The cron beats until the allocator has given freed pages back (ArenaDecay): ten seconds, one here.
    os.environ['MALLOC_CONF'] = 'dirty_decay_ms:1000'
    run = Run(args, args.binary)
    for leg in args.legs.split(','):
        engine, strict, databases, read_local = leg.split('-')
        args.databases = int(databases)
        label = f'{engine}-strict{strict}-db{databases}-rl{read_local}'
        extra = ['--net-io', engine, '--strict-order', strict, '--read-local', read_local, '--enable-debug-command', 'yes']
        parts = ((label, extra, (rest, lambda *a: times(*a, args.late), kept_keys, client_times, largest_client, schedule, scheduled_save, registered_again, clock_watch)),
                 (label + '-log', extra + ['--appendonly', 'yes', '--appendfsync', 'everysec'],
                  (rest, lambda *a: log_times(*a, args.late), rewrites)),
                 (label + '-full', extra + ['--maxmemory', '48mb', '--maxmemory-policy', 'allkeys-lru'], (full,)))
        for name, options, tests in parts:
            try:
                with Server(run, name, '1s', extra=options) as server:
                    for test in tests:
                        test(run, name, server)
                    with server.client() as c:
                        run.check(f'{name}: no timer found work that nobody had announced',
                                  stat(c, 'park_wakes_missing', 'park_work_unannounced'), [0, 0])
            except Exception:
                traceback.print_exc()
                run.check(name + ': completed', False, True)
    failures = run.finish()
    print(f'idle_times: {failures} failed checks', flush=True)
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
