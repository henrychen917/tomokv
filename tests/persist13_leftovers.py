#!/usr/bin/env python3
"""A killed save, rewrite or manifest leaves nothing behind for good (PERSIST.14).

A dump and a base are written under a temporary name, <name>.tmp.<pid>.<n>. When the process died, the file
stayed, as large as the data, and nothing ever removed it; in the append-only directory it moved into a new
quarantine directory at each such boot. Now a boot that has loaded everything removes what is unfinished
and what belongs to nobody any more. It keeps, and names, what could be worth something.

  killed    kill -9 during BGSAVE and during BGREWRITEAOF: the next boot has the data and no file too many.
  names     of a set of files placed by hand only those go that a dead process of this server was writing.
  history   an older generation goes; a newer one that the manifest does not know is kept aside, byte by
            byte, and its size is told at every boot; an increment without a record goes."""
import argparse
import fcntl
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import time
import traceback

import _lib
from persist13_lib import LEGS, LOOP, Run, Server


def files(directory):
    return sorted(str(f.relative_to(directory)) for f in Path(directory).rglob('*') if f.is_file())


def fill(c, tag):
    for at in range(0, 20000, 1000):
        c.raw(b''.join(_lib.encode('SET', 'k:%d' % i, tag + 'v' * 900) for i in range(at, at + 1000)))
        assert all(c.read() == b'OK' for _ in range(1000))


def killed(run, leg, extra, log):
    label = '%s-killed-%s' % (leg, 'rewrite' if log else 'save')
    args = ['--appendonly', 'yes' if log else 'no', '--appendfsync', 'no', '--auto-aof-rewrite-percentage', '0',
            '--key-lb', '0', '--client-lb', '0', '--busy-reply-threshold', '600000'] + extra
    with Server(run, label, args) as server:
        table = server.owners()
        writer = max(table)
        key = next(iter(table[writer].values()))[0]
        c, watch, busy = server.conn(60), server.on(min(table), 60), server.on(writer, 600)
        fill(c, 'a')
        if not log: assert c.cmd('SAVE') == b'OK'
        fill(c, 'b')
        # The writer goes away while its file is open. The kill comes then.
        script = _lib.encode('EVAL', LOOP, 1, key, 3_000_000_000)
        temporary = lambda: [f for f in files(server.directory) if '.tmp.' in f]
        if log: assert b'started' in c.cmd('BGREWRITEAOF')
        else: busy.raw(_lib.encode('BGSAVE') + script)
        deadline = time.monotonic() + 30
        while not temporary() and time.monotonic() < deadline: pass
        if log: busy.raw(script)
        time.sleep(.05)
        left = temporary()
        server.stop(sig=signal.SIGKILL)
        c.close(); watch.close(); busy.close()
        # (A rewrite can have two: the base, and the manifest that names both increments.)
        run.check(label + ': the kill leaves an unfinished file', (len(left), temporary() == left), lambda x: 1 <= x[0] <= 1 + log and x[1])
        directory = server.directory
    with Server(run, label, args) as server:
        c = server.conn(60)
        run.check(label + ': the next boot has the data', (c.cmd('DBSIZE'), c.cmd('GET', 'k:7')),
                  (20000, (b'b' if log else b'a') + b'v' * 900))
        run.check(label + ': and no unfinished file', [f for f in files(directory) if '.tmp.' in f or 'quarantine' in f], [])
        run.check(label + ': and says so', server.text().count('removed %d unfinished file(s)' % len(left)), 1)
        if log:
            c.cmd('BGREWRITEAOF')
            _lib.wait_until(lambda: _lib.info(c, 'persistence')['aof_rewrite_in_progress'] == '0' and
                            _lib.info(c, 'persistence')['aof_rewrites'] != '0', 60)
        else:
            assert c.cmd('SAVE') == b'OK'
        c.close()
        run.check(label + ': clean stop', server.stop(), 0)
        run.check(label + ': one generation is left', len([f for f in files(directory)
                  if f.endswith('.tomo')]), 2 if log else 1)


def names(run, leg, extra):
    label = leg + '-names'
    args = ['--appendonly', 'yes', '--appendfsync', 'no'] + extra
    with Server(run, label, args) as server:
        c = server.conn(60)
        c.cmd('SET', 'k', 'v')
        c.close()
        run.check(label + ': first stop', server.stop(), 0)
        directory = server.directory
    gone = subprocess.Popen(['true'])
    gone.wait()
    dead, mine, log = gone.pid, os.getpid(), directory / 'appendonlydir'
    goes = [directory / ('dump.tomo.tmp.%d.1' % dead), directory / ('dump.tomo.tmp.%d.77' % dead),
            log / ('appendonly.aof.2.base.tomo.tmp.%d.1' % dead), log / ('appendonly.aof.manifest.tmp.%d.3' % dead)]
    stays = [directory / ('dump.tomo.tmp.%d.1' % mine), directory / 'dump.tomo.tmp.backup', directory / ('dump.tomo.tmp.%d' % dead),
             directory / ('dump.tomo.tmp.%d.1.old' % dead), directory / ('other.tomo.tmp.%d.1' % dead), directory / ('dump.tomo.old.tmp.%d.1' % dead),
             directory / ('dump.tomo.tmp.%d.5' % dead), log / ('other.aof.1.base.tomo.tmp.%d.1' % dead)]
    for f in goes + stays: f.write_bytes(b'x' * 1000)
    # Another machine, or another container, writes this one: nobody here has its number, but it is held.
    held = open(directory / ('dump.tomo.tmp.%d.5' % dead), 'r+b')
    fcntl.flock(held, fcntl.LOCK_EX)
    with Server(run, label, args) as server:
        run.check(label + ': files of dead processes go', [f.name for f in goes if f.exists()], [])
        run.check(label + ': files of live ones, and of nobody we know, stay', [f.name for f in stays if not f.exists()], [])
        c = server.conn(60)
        run.check(label + ': the data', c.cmd('GET', 'k'), b'v')
        c.close()
        server.stop()
    held.close()


def history(run, leg, extra):
    label = leg + '-history'
    args = ['--appendonly', 'yes', '--appendfsync', 'no', '--auto-aof-rewrite-percentage', '0'] + extra
    with Server(run, label, args) as server:
        c = server.conn(60)
        log = server.directory / 'appendonlydir'
        kept = {}
        for generation in range(3):
            c.cmd('SET', 'k', 'generation%d' % generation)
            c.cmd('SET', 'only:%d' % generation, 'x')
            _lib.wait_until(lambda: int(_lib.info(c, 'persistence')['aof_current_size']) > 80, 10)
            time.sleep(.1)
            kept[generation] = {f.name: f.read_bytes() for f in log.iterdir() if f.is_file()}
            if generation < 2:
                before = _lib.info(c, 'persistence')['aof_rewrites']
                c.cmd('BGREWRITEAOF')
                _lib.wait_until(lambda: _lib.info(c, 'persistence')['aof_rewrite_in_progress'] == '0' and
                                _lib.info(c, 'persistence')['aof_rewrites'] != before, 60)
        c.close()
        run.check(label + ': first stop', server.stop(), 0)
    # The process died after its newest manifest and before it had deleted the files of the older ones.
    now = {f.name: f.read_bytes() for f in log.iterdir() if f.is_file()}
    older = {n: b for n, b in list(kept[0].items()) + list(kept[1].items()) if n not in now}
    for name, data in older.items(): (log / name).write_bytes(data)
    header = b''.join(b for n, b in now.items() if n.endswith('.incr.tomo'))[:80]
    for number, data in (('9', header), ('10', header[:33]), ('11', b'')): (log / ('appendonly.aof.%s.incr.tomo' % number)).write_bytes(data)
    with Server(run, label, args) as server:
        c = server.conn(60)
        run.check(label + ': older generations and empty increments go (%d files)' % len(older),
                  (len(older) >= 2, files(log)), (True, sorted(now)))
        run.check(label + ': the data', (c.cmd('GET', 'k'), c.cmd('DBSIZE')), (b'generation2', 4))
        c.close()
        server.stop()
    # Somebody puts an old manifest back, with its files. The newer ones have the newest data. And a file
    # that is no log at all is somebody's as well, however short it is.
    (log / 'appendonly.aof.99.incr.tomo').write_bytes(b'my notes')
    now = {f.name: f.read_bytes() for f in log.iterdir() if f.is_file()}
    for f in list(log.iterdir()): f.unlink()
    for name, data in kept[1].items(): (log / name).write_bytes(data)
    newer = {n: b for n, b in now.items() if n not in kept[1] and n.endswith('.tomo')}
    for name, data in newer.items(): (log / name).write_bytes(data)
    for boot in (1, 2):
        with Server(run, label, args) as server:
            c = server.conn(60)
            run.check(label + ': boot %d with the older manifest has its data' % boot, c.cmd('GET', 'k'), b'generation1')
            aside = {f.name: f.read_bytes() for f in log.glob('quarantine.*/*')}
            run.check(label + ': boot %d keeps the newer files aside, whole' % boot, (len(newer) >= 3, aside == newer), (True, True))
            said = 'AOF quarantine: %d file(s), %d bytes' % (len(newer), sum(map(len, newer.values())))
            run.check(label + ': boot %d says how much that is' % boot, said in server.text(), True)
            c.close()
            server.stop()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--legs', default='uring,strict,epoll')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    for leg in args.legs.split(','):
        for case in (lambda *a: killed(*a, False), lambda *a: killed(*a, True), names, history):
            try:
                case(run, leg, LEGS[leg])
            except Exception:
                traceback.print_exc()
                run.check(leg + ': completed', False, True)
    return bool(run.finish('persist13_leftovers'))


if __name__ == '__main__':
    sys.exit(main())
