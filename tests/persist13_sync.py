#!/usr/bin/env python3
"""A slow sync stops no worker, with the epoll engine either (PERSIST.3).

With --net-io epoll, which is also what a container without io_uring gets, the log and the dump are written
with system calls. The syncs ran on the worker that writes the file, and while one was under way that worker
served nobody: with a device that takes 12 s, 80 replies in 96 s. Now one thread of the process makes the
syncs of this engine and reports their end as a ring would.

  Every sync takes 0.4 s here (persist13_slowsync.c). Under everysec and under always, during a BGSAVE and a
  BGREWRITEAOF, PING and reads are answered at once on every worker, the writer's included.
  rewrite  its cut used to make four syncs with all owners stopped, on every engine. None is left there: the
           arm uring has the engine whose own syncs go by its ring, and the ones of the rewrite are as slow.
  writes   a device of 10 MB/s, where a write takes as long as its bytes (persist13_slowdisk.c). The log's writer
           and a save sat in their writes with their workers. When a write has taken long another thread makes the
           next ones: PING and the reads of workers that log nothing go on, on every worker, and the log and the
           dump come out whole.
  create   a device that takes 0.5 s to create a file or rename a manifest. Only the
           connections of the worker that makes the save wait for it (the first here; for a rewrite the last, who
           writes the log). PING on the others, reads of keys of these two and MSETs over all workers go on.
  always   no write is acknowledged before a sync that began after it has ended; a kill -9 loses none.
  failure  a failed sync closes the log as before: later writes get MISCONF, and a repair opens it again."""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import sys
import threading
import time
import traceback

import _lib
from persist13_lib import Load, Run, Server, restart_holds

SYNC = .4


class Probe(threading.Thread):
    """PING, or a read, again and again, on one worker."""

    def __init__(self, conn, key):
        super().__init__(daemon=True)
        self.conn, self.key, self.stop, self.slowest, self.count = conn, key, False, 0, 0

    def run(self):
        while not self.stop:
            at = time.monotonic()
            if self.key is None: assert self.conn.cmd('PING') == b'PONG'
            else: assert self.conn.cmd('GET', self.key) == b'old'
            self.slowest = max(self.slowest, time.monotonic() - at)
            self.count += 1
            time.sleep(.002)


class Writer(threading.Thread):
    def __init__(self, conn, keys):
        super().__init__(daemon=True)
        self.conn, self.keys, self.stop, self.done, self.last = conn, keys, False, [], {}

    def run(self):
        i = 0
        while not self.stop:
            key = self.keys[i % len(self.keys)]
            at = time.monotonic()
            reply = self.conn.cmd('SET', key, 'v%d' % i)
            assert reply == b'OK', reply
            self.done.append(time.monotonic() - at)
            self.last[key] = b'v%d' % i
            i += 1


def shim(run):
    path = run.path / 'slowsync.so'
    if not path.exists():
        subprocess.run(['cc', '-O1', '-shared', '-fPIC', '-o', path, Path(__file__).with_name('persist13_slowsync.c')], check=True)
    return {'LD_PRELOAD': str(path), 'PERSIST13_SYNC_MS': str(int(SYNC * 1000)), 'PERSIST13_SYNC_FAIL': str(run.path / 'fail')}


def arm(run, policy, strict, engine='epoll'):
    label = '%s-%s%s' % ('strict' if strict else 'default', policy, '' if engine == 'epoll' else '-' + engine)
    args = (['--net-io', 'epoll'] if engine == 'epoll' else []) + [
        '--appendonly', 'yes', '--appendfsync', policy, '--key-lb', '0', '--client-lb', '0',
        '--strict-order', '1' if strict else '0', '--auto-aof-rewrite-percentage', '0']
    with Server(run, label, args, env=shim(run), boot=90) as server:
        table = server.owners(prefix='r')
        writer = max(table)
        c = server.conn(60)
        for shards in table.values():
            for keys in shards.values(): assert c.cmd('SET', keys[0], 'old') == b'OK'
        # What the probes read is safe before they begin: a read of a value waits for its sync under always.
        time.sleep(SYNC * 2.5)
        # Under always a read shows data of its worker, and everybody's write goes to the same log: only the
        # worker that writes the file has no writers.
        probes = [Probe(server.on(o, 60), next(iter(table[o].values()))[0]) for o in table if policy != 'always' or o == writer]
        pings = [Probe(server.on(o, 60), None) for o in table]
        writers = [Writer(server.on(o, 60), [k for keys in table[o].values() for k in keys[1:4]]) for o in table if o != writer]
        slowest = {}

        def phase(name, seconds):
            for p in probes: p.slowest = 0
            time.sleep(seconds)
            slowest[name] = round(max(p.slowest for p in probes), 3)

        for t in probes + pings + writers: t.start()
        phase('writes', SYNC * 4)
        started = c.cmd('BGSAVE')
        phase('save', SYNC * 4)
        # Three of them: the cut falls anywhere in the cycle of the log's own syncs.
        rewrites = int(_lib.info(c, 'persistence')['aof_rewrites'])
        slowest['rewrite'] = 0
        for i in range(3):
            again = c.cmd('BGREWRITEAOF')
            for p in probes: p.slowest = 0
            _lib.wait_until(lambda: (lambda p: int(p['aof_rewrites']) > rewrites + i and p['aof_rewrite_in_progress'] == '0')(
                _lib.info(c, 'persistence')), 60)
            slowest['rewrite'] = max([slowest['rewrite']] + [round(p.slowest, 3) for p in probes])
            time.sleep(SYNC * (1 + i / 3))
        for t in writers + probes + pings: t.stop = True
        for t in writers + probes + pings: t.join(60)
        p = _lib.info(c, 'persistence')
        ping = round(max(p.slowest for p in pings), 3)
        print('%s: slowest PING %s s, GET in each phase %s s, %d rounds; %d writes, median %.2f s' % (
            label, ping, slowest, sum(x.count for x in probes + pings), sum(len(w.done) for w in writers),
            sorted(x for w in writers for x in w.done)[sum(len(w.done) for w in writers) // 2]), flush=True)
        run.check(label + ': the save and the rewrite ran', (started[:10], again[:10], p['rdb_saves'], p['rdb_last_bgsave_status'],
                  int(p['aof_rewrites']) - rewrites, p['aof_last_bgrewrite_status']), (b'Background', b'Background', '1', 'ok', 3, 'ok'))
        if strict and policy == 'everysec':
            # A read of a worker that logs waits here until that is written, by the rule of this engine, and nothing
            # is written while the log turns to its next increment: a sync of the old one, and one of the manifest.
            run.check(label + ': a read waits for the turn of the log at most', slowest.pop('rewrite'), lambda s: s < SYNC * 2.5)
        run.check(label + ': no PING and no read waits for a sync', (ping, slowest), lambda s: max(s[0], *s[1].values()) < SYNC / 4)
        # (With the ring the log writes to the disk of this machine, and that can be busy for a moment.)
        run.check(label + ': the log kept up', (p['aof_holds_memory'], p['aof_holds_late']), ('0', '0') if engine == 'epoll' else lambda n: n[0] == '0')
        if policy == 'always' and engine == 'epoll':
            # The kernel had every write at once. Only a sync that begins after it can have saved it.
            run.check(label + ': no write is acknowledged without a whole sync',
                      round(min(x for w in writers for x in w.done), 3), lambda s: s >= SYNC * .98)
        for t in writers + probes + pings: t.conn.close()
        c.close()
        server.stop(sig=signal.SIGKILL)
    with Server(run, label, args, boot=60) as server:
        c = server.conn(60)
        wrong = [(k, v, c.cmd('GET', k)) for w in writers for k, v in w.last.items()]
        run.check(label + ': a kill loses nothing acknowledged (%d keys)' % len(wrong),
                  [x for x in wrong if x[1] != x[2]][:3], [])
        c.close()
        run.check(label + ': clean stop', server.stop(), 0)


def writes(run):
    label = 'writes'
    path = run.path / 'slowdisk.so'
    subprocess.run(['cc', '-O1', '-shared', '-fPIC', '-o', path, Path(__file__).with_name('persist13_slowdisk.c')], check=True)
    args = ['--net-io', 'epoll', '--appendonly', 'yes', '--appendfsync', 'everysec', '--key-lb', '0', '--client-lb', '0',
            '--auto-aof-rewrite-percentage', '0']
    with Server(run, label, args, env={'LD_PRELOAD': str(path), 'PERSIST13_RATE': '10e6'}, boot=90) as server:
        table = server.owners(prefix='r')
        writer, saver = max(table), min(table)
        c = server.on(saver, 120)
        for shards in table.values():
            for keys in shards.values(): assert c.cmd('SET', keys[0], 'old') == b'OK'
        for i in range(20): assert c.cmd('SET', 'fill:%d' % i, 'x' * 1000000) == b'OK'  # two seconds of this device
        _lib.wait_until(lambda: _lib.info(c, 'persistence')['aof_last_write_status'] == 'ok' and c.cmd('WAITAOF', 1, 0, 1000)[0] == 1, 60)
        pings = [Probe(server.on(o, 60), None) for o in table]
        reads = [Probe(server.on(o, 60), next(iter(table[o].values()))[0]) for o in (writer, saver)]
        probes = pings + reads
        loads = [Load(server.on(o, 60), {s: k[1:5] for s, k in table[o].items()}, 0, 1, 1000) for o in table if o not in (writer, saver)]
        for t in probes + loads: t.start()
        time.sleep(3)
        for p in probes: p.slowest = 0  # the first slow write shows that the device is slow
        time.sleep(2)
        busy = {o: round(p.slowest, 3) for o, p in zip(table, pings)}
        still = {o: round(p.slowest, 3) for o, p in zip((writer, saver), reads)}
        assert c.cmd('BGSAVE')[:10] == b'Background'
        for p in probes: p.slowest = 0
        _lib.wait_until(lambda: _lib.info(c, 'persistence')['rdb_bgsave_in_progress'] == '0', 120)
        saving = {o: round(p.slowest, 3) for o, p in zip(table, pings)}
        for t in loads: t.stop.set()
        for t in probes: t.stop = True
        for t in loads + probes: t.join(60)
        p = _lib.info(c, 'persistence')
        print('writes: a device of 10 MB/s; slowest PING by worker (writer of the log %d, of the save %d) with writers %s, during a save %s; '
              'reads of the workers that log nothing %s' % (writer, saver, busy, saving, still), flush=True)
        run.check(label + ': no worker sits in a write of the log', busy, lambda s: max(s.values()) < .1)
        run.check(label + ': reads of a worker that logs nothing go on, the writer\'s own too', still, lambda s: max(s.values()) < .1)
        run.check(label + ': no worker sits in a write of the save', saving, lambda s: max(s.values()) < .2)
        run.check(label + ': the log and the save are well', (p['aof_last_write_status'], p['rdb_last_bgsave_status'], [e for t in loads for e in t.errors][:2]), ('ok', 'ok', []))
        for t in probes + loads: t.conn.close()
        c.close()
        run.check(label + ': clean stop', server.stop(), 0)
    restart_holds(lambda: Server(run, label, args, boot=60), loads, run, label)
    # The dump alone: the directory without its log.
    dump = run.path / 'dump'
    dump.mkdir(exist_ok=True)
    (server.directory / 'dump.tomo').rename(dump / 'dump.tomo')
    with Server(run, label + '-dump', ['--appendonly', 'no'], directory=dump) as server:
        c = server.conn(60)
        run.check(label + ': the dump is whole', (len(c.cmd('GET', 'fill:19') or b''), c.cmd('GET', next(iter(table[writer].values()))[0])), (1000000, b'old'))
        c.close()
        server.stop()


def create(run, engine):
    label = 'create, ' + engine
    path = run.path / 'slowcreate.so'
    if not path.exists():
        subprocess.run(['cc', '-O1', '-shared', '-fPIC', '-o', path, Path(__file__).with_name('persist13_slowdisk.c')], check=True)
    args = ['--net-io', engine, '--appendonly', 'yes', '--key-lb', '0', '--client-lb', '0', '--auto-aof-rewrite-percentage', '0']
    with Server(run, label.replace(', ', '-'), args, env={'LD_PRELOAD': str(path), 'PERSIST13_CREATE_MS': '500'}, boot=90) as server:
        table = server.owners(prefix='r')
        saver, writer = min(table), max(table)
        others = [o for o in table if o not in (saver, writer)]
        c, own = server.on(saver, 60), [next(iter(table[o].values()))[0] for o in (saver, writer)]
        for key in own: assert c.cmd('SET', key, 'old') == b'OK'
        keys = [next(iter(shards.values()))[1] for shards in table.values()]

        class Wide(Probe):  # a write over keys of all workers
            def run(self):
                while not self.stop:
                    at = time.monotonic()
                    assert self.conn.cmd('MSET', *[x for k in keys for x in (k, 'v')]) == b'OK'
                    self.slowest = max(self.slowest, time.monotonic() - at)
                    self.count += 1
                    time.sleep(.002)
        probes = {'PING': [Probe(server.on(o, 60), None) for o in others], 'reads': [Probe(server.on(others[0], 60), k) for k in own],
                  'MSET': [Wide(server.on(o, 60), None) for o in others[:2]]}
        every = [p for group in probes.values() for p in group]
        for p in every: p.start()
        for command, count in (('BGSAVE', 'rdb_saves'), ('BGREWRITEAOF', 'aof_rewrites')):
            time.sleep(.5)
            before = int(_lib.info(c, 'persistence')[count])
            log = len(server.text())
            for p in every: p.slowest = 0
            first = [p.count for p in every]
            at = time.monotonic()
            reply = c.cmd(command)
            # aof_rewrites counts starts. See both manifests, including the one that names the base.
            busy = 'aof_rewrite_in_progress' if command == 'BGREWRITEAOF' else 'rdb_bgsave_in_progress'
            def finished():
                info = _lib.info(c, 'persistence')
                return int(info[count]) > before and info[busy] == '0'
            assert _lib.wait_until(finished, 60), (label, command, 'did not finish')
            took = time.monotonic() - at
            # Count the response to a probe still outstanding at the last rename. A dead probe fails too.
            last = [p.count for p in every]
            run.check('%s: all probes ran during %s' % (label, command), all(b > a for a, b in zip(first, last)), True)
            assert _lib.wait_until(lambda: all(p.count > n for p, n in zip(every, last)), 60), (label, 'probe stopped')
            slowest = {name: round(max(p.slowest for p in group), 3) for name, group in probes.items()}
            calls = [line for line in server.text()[log:].splitlines() if line.startswith('slowdisk ')]
            print('%s: %s took %.2f s, slowest %s, calls %s' % (label, command, took, slowest, calls), flush=True)
            if command == 'BGREWRITEAOF':
                run.check(label + ': delayed the increment and both manifest changes',
                          (sum(x.endswith('.incr.tomo') for x in calls), sum('.manifest.tmp.' in x for x in calls),
                           sum(x.endswith('.manifest') for x in calls)), (1, 2, 2))
            run.check('%s: %s waited for its file' % (label, command), (reply[:10], took), lambda r: r[0] == b'Background' and r[1] >= .5)
            run.check('%s: nobody else waits for it (%s)' % (label, command), slowest, lambda s: max(s.values()) < .15)
        for p in every: p.stop = True
        for p in every: p.join(60)
        for p in every: p.conn.close()
        run.check(label + ': the save and the rewrite are well', [_lib.info(c, 'persistence')[f] for f in ('rdb_last_bgsave_status', 'aof_last_bgrewrite_status')], ['ok', 'ok'])
        # A cancelled creation can win the name after a new enable has picked it. Put a
        # file there during the delayed exclusive open and keep it until the reply.
        assert c.cmd('CONFIG', 'SET', 'appendonly', 'no') == b'OK'
        rewrites = int(_lib.info(c, 'persistence')['aof_rewrites'])
        log = len(server.text())
        c.send('CONFIG', 'SET', 'appendonly', 'yes')
        def creating():
            return next((x.split(' ', 3)[-1] for x in server.text()[log:].splitlines()
                         if x.startswith('slowdisk create ') and x.endswith('.incr.tomo')), None)
        name = _lib.wait_until(creating, 60)
        assert name, (label, 'no live create')
        taken = server.directory / 'appendonlydir' / Path(name).name
        with taken.open('xb') as f: f.write(b'earlier creation')
        enabled = c.read()
        run.check(label + ': live enable claims another name and leaves the first alone',
                  (enabled, taken.read_bytes()), (b'OK', b'earlier creation'))
        taken.unlink()
        if enabled == b'OK':
            def published():
                state = _lib.info(c, 'persistence')
                return (int(state['aof_rewrites']) > rewrites and state['aof_rewrite_in_progress'] == '0'
                        and state['aof_last_bgrewrite_status'] == 'ok')
            assert _lib.wait_until(published, 60), (label, 'enable did not finish')
        c.close()
        run.check(label + ': clean stop', server.stop(), 0)


def failure(run):
    label = 'failure'
    env = shim(run)
    env['PERSIST13_SYNC_MS'] = '50'
    args = ['--net-io', 'epoll', '--appendonly', 'yes', '--appendfsync', 'everysec', '--auto-aof-rewrite-percentage', '0']
    with Server(run, label, args, env=env) as server:
        c = server.conn(60)
        assert c.cmd('SET', 'before', '1') == b'OK'
        Path(env['PERSIST13_SYNC_FAIL']).touch()
        c.cmd('SET', 'k', '1')
        _lib.wait_until(lambda: isinstance(c.cmd('SET', 'k', '2'), _lib.RespError), 20)
        reply = c.cmd('SET', 'k', '2')
        run.check(label + ': a failed sync closes the log', ('MISCONF' in str(reply), 'AOF data-sync failed' in server.text()), (True, True))
        _lib.wait_until(lambda: c.cmd('SET', 'after', '1') == b'OK', 60)
        run.check(label + ': a repair opens it again', c.cmd('SET', 'k', '3'), b'OK')
        c.close()
        time.sleep(1.5)
        server.stop(sig=signal.SIGKILL)
    with Server(run, label, args) as server:
        c = server.conn(60)
        run.check(label + ': the data after a kill', (c.cmd('GET', 'before'), c.cmd('GET', 'after'), c.cmd('GET', 'k')), (b'1', b'1', b'3'))
        c.close()
        server.stop()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    for case in (lambda: arm(run, 'everysec', False), lambda: arm(run, 'always', False), lambda: arm(run, 'always', True),
                 lambda: arm(run, 'everysec', False, 'uring'), lambda: arm(run, 'everysec', True, 'uring'), lambda: writes(run),
                 lambda: create(run, 'epoll'), lambda: create(run, 'uring'), lambda: failure(run)):
        try:
            case()
        except Exception:
            traceback.print_exc()
            run.check('completed', False, True)
    return bool(run.finish('persist13_sync'))


if __name__ == '__main__':
    sys.exit(main())
