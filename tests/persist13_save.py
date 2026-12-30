#!/usr/bin/env python3
"""A write during a save does not wait for the file writer (PERSIST.5).

A save shows the data of one moment. The first write to a key that the capture has not reached yet has to
put the key's old value aside first. It used to go into the one frame of its shard that the file writer
takes next, and the write waited until the writer had taken it: 7 s behind a slowed dump, more than 200 s
in a larger run. Now the old value joins its shard's line of frames in memory, and the write goes on.
The line is charged to the save's budget of memory. Only when that is used up do the owners take no new
command until the writer has taken frames: the same rule, line and wake as for the log.

The file writer of BGSAVE is the worker that took the command. A script that follows BGSAVE on the same
connection keeps that worker away from the file, right after the cut and without any fault in the device.

  writes   500 commands of every kind on keys that are not saved yet, among them one with a value of 5 MB:
           each is answered at once. The dump holds the data of the cut, value by value.
  rewrite  the same while BGREWRITEAOF writes its base (the writer is the last worker), with the log on.
  budget   a machine with 48 MB of free memory, a third of it for the save: writers go on until it is used up and are held then, PING on their worker
           is not, nobody burns a core, and when the writer is back all go on. The dump is whole."""
import argparse
from pathlib import Path
import sys
import threading
import time
import traceback

import _lib
from persist13_lib import LEGS, LOOP, Run, Server

BIG = 5 << 20
SIZE = 400  # bytes of a value: an owner's 20,000 keys are more than its channel to the writer can hold


def fill(server, table, per_owner):
    """A string per key; {key: value}."""
    c = server.conn(60)
    want = {}
    for owner, shards in table.items():
        keys = [k for keys in shards.values() for k in keys][:per_owner]
        for at in range(0, len(keys), 1000):
            part = keys[at:at + 1000]
            c.raw(b''.join(_lib.encode('SET', k, k.ljust(SIZE, '.')) for k in part))
            assert all(c.read() == b'OK' for _ in part)
        want.update({k: k.ljust(SIZE, '.').encode() for k in keys})
    c.close()
    return want


def away(server, key, seconds):
    """How many rounds of the loop take about `seconds` on the worker of `key`."""
    c = server.conn(600)
    probe = 20_000_000
    begin = time.monotonic()
    assert c.cmd('EVAL', LOOP, 1, key, probe) == probe
    c.close()
    return int(probe / (time.monotonic() - begin) * seconds)


class Save:
    """A save whose file writer goes away at once. BGSAVE makes its cut before it returns, so that the
    command and the script go in one piece (both replies leave together, after the script). A rewrite is
    begun by the last worker between two commands: the script follows as soon as INFO, asked on another
    worker, says that it runs."""

    def __init__(self, server, worker, key, seconds, log, watch):
        rounds = away(server, key, seconds)
        self.conn, self.ended = server.on(worker, 600), None
        script = _lib.encode('EVAL', LOOP, 1, key, rounds)
        if log:
            c = server.on(min(server.table), 60)
            assert b'started' in c.cmd('BGREWRITEAOF')
            c.close()
        else:
            self.conn.raw(_lib.encode('BGSAVE') + script)
        field = 'aof_rewrite_in_progress' if log else 'rdb_bgsave_in_progress'
        deadline = time.monotonic() + 30
        while _lib.info(watch, 'persistence')[field] != '1':
            assert time.monotonic() < deadline, 'the save was not seen'
        if log: self.conn.raw(script)
        self.replies = 1 if log else 2
        self.begin = time.monotonic()
        self.thread = threading.Thread(target=self._wait, daemon=True)
        self.thread.start()
        time.sleep(.05)

    def _wait(self):
        for _ in range(self.replies): self.conn.read()
        self.ended = time.monotonic()

    def join(self):
        self.thread.join(600)
        self.conn.close()
        return self.ended - self.begin


def settled(server, field, before):
    c = server.conn(60)
    deadline = time.monotonic() + 120
    while time.monotonic() < deadline:
        p = _lib.info(c, 'persistence')
        if p['rdb_bgsave_in_progress'] == '0' and p['aof_rewrite_in_progress'] == '0' and field(p) != before:
            c.close()
            return p
        time.sleep(.05)
    raise AssertionError('the save did not end')


def commands(keys, want):
    """(what, command, the check of its reply), each on a key of its own. All of them change it."""
    out = []
    for i, key in enumerate(keys):
        kind = i % 8
        if kind == 0: out.append(('SET', ('SET', key, 'new'), b'OK'))
        elif kind == 1: out.append(('DEL', ('DEL', key), 1))
        elif kind == 2: out.append(('APPEND', ('APPEND', key, 'x'), SIZE + 1))
        elif kind == 3: out.append(('EXPIRE', ('EXPIRE', key, '1000'), 1))
        elif kind == 4: out.append(('GETSET', ('GETSET', key, 'new'), want[key]))
        elif kind == 5: out.append(('MSET', ('MSET', key, 'new', keys[i - 1], 'again'), b'OK'))
        elif kind == 6: out.append(('SETRANGE', ('SETRANGE', key, '0', 'zz'), SIZE))
        else: out.append(('EVAL', ('EVAL', "return redis.call('SET', KEYS[1], 'new')", '1', key), b'OK'))
    return out


def check_dump(run, label, server_factory, want, big, table_key, list_key):
    with server_factory() as again:
        c = again.conn(60)
        keys = list(want)
        wrong = []
        for at in range(0, len(keys), 1000):
            part = keys[at:at + 1000]
            c.raw(b''.join(_lib.encode('GET', k) for k in part))
            wrong += [k for k in part if c.read() != want[k]]
        size = c.cmd('DBSIZE')
        whole = c.cmd('GET', big) == b'B' * BIG
        fields, elements = c.cmd('HGETALL', table_key), c.cmd('LRANGE', list_key, '0', '-1')
        c.close()
        run.check(label + ': the file holds the data of the cut (%d keys)' % len(want),
                  (wrong[:5], size, whole), ([], len(want) + 3, True))
        run.check(label + ': also the hash and the list', 
                  (len(fields), set(fields[1::2]), len(elements), again.stop()), (400, {b'v'}, 200, 0))


def arm(run, leg, extra, kind, pause):
    label = '%s-%s' % (leg, kind)
    log = kind == 'rewrite'
    args = ['--appendonly', 'yes' if log else 'no', '--key-lb', '0', '--client-lb', '0',
            '--appendfsync', 'everysec', '--auto-aof-rewrite-percentage', '0',
            '--busy-reply-threshold', '600000'] + extra
    env = {'TOMO_STORAGE_ROOM': str(48 << 20)} if kind == 'budget' else None
    with Server(run, label, args, env=env, boot=60) as server:
        table = server.table = server.owners(candidates=160000)
        writer = max(table)
        want = fill(server, table, 30000)
        others = sorted(o for o in table if o != writer)
        c = server.conn(60)
        big, table_key, list_key = next(
            names for names in (['%s:%d' % (n, i) for n in ('big', 'hash', 'list')] for i in range(1000))
            if writer not in [owner for _, owner in _lib.shards_of(c, names)])
        assert c.cmd('SET', big, b'B' * BIG) == b'OK'
        assert c.cmd('HSET', table_key, *(x for i in range(200) for x in ('f%d' % i, 'v'))) == 200
        assert c.cmd('RPUSH', list_key, *('e%d' % i for i in range(200))) == 200
        field = (lambda p: p['aof_rewrites']) if log else (lambda p: p['rdb_saves'])
        before = field(_lib.info(c, 'persistence'))
        # Keys at the end of what was filled first are not special: the scan follows the hash. Take many.
        keys = [k for owner in others for k in [k for keys in table[owner].values() for k in keys][:30000][::60]]
        work = commands(keys[:500], want)
        probe = server.on(others[0], 60)
        ping = server.on(others[0], 60)
        key = [k for keys in table[writer].values() for k in keys][0]
        # A connection that lands on the busy worker hears nothing: open all of them before.
        load = {o: server.on(o, 600) for o in others} if kind == 'budget' else {}
        save = Save(server, writer, key, pause, log, ping)
        if kind == 'budget':
            budget(run, label, server, load,
                   {o: [k for keys in table[o].values() for k in keys][:30000] for o in others}, save, ping)
        else:
            slowest, bad = (0, None), []
            begin = time.monotonic()
            for what, command, reply in [('SET 5 MB value', ('SET', big, 'small'), b'OK'),
                                         ('HSET', ('HSET', table_key, 'f0', 'new'), 0),
                                         ('RPUSH', ('RPUSH', list_key, 'new'), 201)] + work:
                at = time.monotonic()
                got = probe.cmd(*command)
                took = time.monotonic() - at
                slowest = max(slowest, (took, what))
                if got != reply: bad.append((what, repr(got)[:60]))
            spent = time.monotonic() - begin
            busy = save.ended is None
            held = save.join()
            print('%s: writer t%d away %.2f s; %d writes in %.3f s, slowest %.4f s (%s)' % (
                label, writer, held, len(work) + 3, spent, slowest[0], slowest[1]), flush=True)
            run.check(label + ': the file writer was away the whole time', busy, True)
            run.check(label + ': replies', bad[:3], [])
            run.check(label + ': no write waits for the file writer', slowest, lambda s: s[0] < .2)
        p = settled(server, field, before)
        run.check(label + ': the save succeeded',
                  p['aof_last_bgrewrite_status' if log else 'rdb_last_bgsave_status'], 'ok')
        for conn in (c, probe, ping, *load.values()): conn.close()
        if log:
            # What came after the cut is in the increment; a restart has the newest values.
            now = server.conn(60)
            newest = {k: now.cmd('GET', k) for k in keys[:500]}
            now.close()
        run.check(label + ': clean stop', server.stop(), 0)
    if log:
        with Server(run, label, args, env=env, boot=60) as again:
            c = again.conn(60)
            wrong = [k for k in newest if c.cmd('GET', k) != newest[k]]
            run.check(label + ': base and increment give the newest values', (wrong[:3], c.cmd('GET', big)), ([], b'small'))
            c.close()
    else:
        check_dump(run, label, lambda: Server(run, label, args, env=env, boot=60), want, big,
                   table_key, list_key)


def budget(run, label, server, load, keys, save, ping):
    """Writers on every other worker, until the budget is used up and beyond."""
    done = [[] for _ in keys]
    stop = threading.Event()

    def write(conn, mine, out):
        for at in range(0, len(mine), 50):
            if stop.is_set(): return
            part = mine[at:at + 50]
            conn.raw(b''.join(_lib.encode('SET', k, 'new') for k in part))
            for _ in part: assert conn.read() == b'OK'
            out.append(time.monotonic())
    threads = [threading.Thread(target=write, args=(load[owner], mine, out), daemon=True)
               for (owner, mine), out in zip(keys.items(), done)]
    for t in threads: t.start()
    time.sleep(1.0)
    ticks = server.cpu_ticks()
    at = time.monotonic()
    pong = ping.cmd('PING')
    took = time.monotonic() - at
    marks = [len(d) for d in done]
    time.sleep(.7)
    after = server.cpu_ticks()
    window = time.monotonic() - at
    spinning = [t for t in after if after[t] - ticks.get(t, 0) > 50 * window]
    stood = marks == [len(d) for d in done]
    busy = save.ended is None
    held = save.join()
    for t in threads: t.join(60)
    print('%s: writer away %.2f s; pipelines of 50 written before the hold %s, stood still %s, PING %.4f s, '
          'threads above half a core %d' % (label, held, marks, stood, took, len(spinning)), flush=True)
    run.check(label + ': the file writer was away through the probes', busy, True)
    run.check(label + ': writes went on until then', sum(marks), lambda n: n > 0)
    run.check(label + ': the writers were held, on every worker', (stood, [t for t in marks if t >= 400]), (True, []))
    run.check(label + ': PING on a worker whose writers wait is answered at once', (pong, took < .2), (b'PONG', True))
    run.check(label + ': at most the busy writer uses more than half a core meanwhile', len(spinning), lambda n: n <= 1)
    run.check(label + ': all of them went on and ended', [t.is_alive() for t in threads], [False] * len(threads))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--pause', type=float, default=2.5)
    p.add_argument('--legs', default=','.join(LEGS))
    p.add_argument('--arms', default='writes,rewrite,budget')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    for leg in args.legs.split(','):
        for kind in args.arms.split(','):
            # Both IO engines are enough for the log. With the strict engine every logged write waits for
            # the writer anyway, that is its reply rule (persist13_gate).
            if kind == 'rewrite' and leg not in ('uring', 'epoll'):
                continue
            try:
                arm(run, leg, LEGS[leg], kind, args.pause)
            except Exception:
                traceback.print_exc()
                run.check('%s-%s: completed' % (leg, kind), False, True)
    return bool(run.finish('persist13_save'))


if __name__ == '__main__':
    sys.exit(main())
