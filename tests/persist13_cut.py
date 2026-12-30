#!/usr/bin/env python3
"""A crash at any step of a rewrite of the log loses nothing (PERSIST.3, the cut of BGREWRITEAOF).

The cut used to sync the old increment, the header of the new one, the manifest and the directory with all owners
stopped. Now it only drains the writes. The next increment is made and synced before the stop; the old one is
synced and the manifest that names both gets its name behind it, while everybody works, and no record goes into
the new increment before that manifest is on the device. (How long clients wait meanwhile: persist13_sync.py.)

  steps    SETs and MSETs over all shards without a pause, appendfsync always, and a BGREWRITEAOF. persist13_cut.c
           copies the append-only directory at every call that syncs a file or changes a name. Each copy is what
           a process crash leaves there. With the syscall engine, whose log syncs go through these calls too, each
           state is also built that a power loss can leave: files only as long as at their last sync, and names as
           of any moment since the directory was synced. A server boots from every one of them. It has each write
           that was acknowledged before that step, every connection's writes up to one of them and no other, and
           each MSET whole.
  failure  every sync of a rewrite fails once (EIO). The log goes on, or closes and is replaced, and takes writes
           again; the next rewrite succeeds; a restart has every acknowledged write."""
import argparse
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import threading
import time
import traceback

import _lib
from persist13_lib import Run, Server

KEYS = 40


class Writes(threading.Thread):
    """One connection. Write i goes to key i % KEYS, or to all keys of a group."""

    def __init__(self, conn, name, keys, group):
        super().__init__(daemon=True)
        self.conn, self.name, self.group, self.stop, self.acked, self.errors = conn, name, group, False, [], []
        self.keys = ['%s:%s' % (name, k) for k in keys]

    def run(self):
        while not self.stop:
            i = len(self.acked)
            value = '%d:%s' % (i, 'x' * 60)
            words = ['MSET'] + [w for k in self.keys for w in (k, value)] if self.group else ['SET', self.keys[i % len(self.keys)], value]
            reply = self.conn.cmd(*words)
            if reply == b'OK':
                self.acked.append(time.monotonic())
            else:
                self.errors.append(str(reply)[:90])
                time.sleep(.02)

    def verdict(self, get, before):
        """None, or what is wrong with the state that `get` reads after a crash at the time `before`."""
        got = [get(k) for k in self.keys]
        last = [int(g.split(b':')[0]) if g else None for g in got]
        must = sum(1 for t in self.acked if t < before)
        if self.group:
            if len(set(last)) != 1:
                return 'a group is torn: %s' % sorted({x for x in last if x is not None})[:4]
            return None if not must or last[0] is not None and last[0] >= must - 1 else 'acknowledged up to %d, found %s' % (must - 1, last[0])
        top = max((x for x in last if x is not None), default=-1)
        if top < must - 1:
            return 'acknowledged up to %d, found %d' % (must - 1, top)
        n = len(self.keys)
        want = [top - (top - k) % n if top >= k else None for k in range(n)]
        return None if last == want else 'not all writes up to %d are there' % top


def shim(run, home, directory):
    path = run.path / 'cut.so'
    if not path.exists():
        subprocess.run(['cc', '-O1', '-shared', '-fPIC', '-o', path, Path(__file__).with_name('persist13_cut.c')], check=True)
    home.mkdir()
    return {'LD_PRELOAD': str(path), 'PERSIST13_CUT': str(home), 'PERSIST13_CUT_DIR': str(directory / 'appendonlydir')}


def writers(server, table):
    keys = [keys[0] for shards in table.values() for keys in shards.values()]
    return [Writes(server.conn(60), 'set', keys[:KEYS], False), Writes(server.conn(60), 'mset', keys[::3], True)]


def rewrite(c, wait=60):
    done = _lib.info(c, 'persistence')['aof_rewrites']
    c.cmd('BGREWRITEAOF')
    _lib.wait_until(lambda: (lambda p: p['aof_rewrites'] != done and p['aof_rewrite_in_progress'] == '0' and
                             p['aof_rewrite_scheduled'] == '0')(_lib.info(c, 'persistence')), wait)
    return _lib.info(c, 'persistence')['aof_last_bgrewrite_status']


def power_losses(home, steps, at):
    """The states that a power loss can leave at the begin of step `at`: {file: (copy to take it from, length)}."""
    synced, names_from, names = {}, [], None
    for number, _, call, name, more in steps:
        if number >= at:
            break
        if call in ('fdatasync', 'fsync'):
            if name == '.':
                names, names_from = '%d.after' % number, []
            else:
                synced[name] = max(synced.get(name, 0), int(more))
        else:
            names_from.append('%d.after' % number)
            if call == 'rename' and name in synced:
                synced[more] = synced[name]
    now = home / ('%d.before' % at)
    for copy in ([names] if names else []) + names_from:
        state = {}
        for path in (home / copy).iterdir():
            grows = path.name.endswith('.tomo')  # an increment or a base keeps its name; a manifest is replaced
            source = now / path.name if grows and (now / path.name).exists() else path
            length = synced.get(path.name) if grows else None
            # A file that was never synced since the recording began may be empty, and may be whole.
            state[path.name] = (source, source.stat().st_size if length is None and not grows else length or 0)
        yield copy, state


def steps(run, leg, extra, power):
    label = 'steps-' + leg
    data = run.path / label / 'data'
    home = run.path / label / 'cut'
    data.mkdir(parents=True)
    args = ['--appendonly', 'yes', '--appendfsync', 'always', '--auto-aof-rewrite-percentage', '0', '--key-lb', '0', '--client-lb', '0'] + extra
    with Server(run, label, args, env=shim(run, home, data), directory=data) as server:
        table = server.owners(candidates=1000)
        c = server.conn(60)
        load = writers(server, table)
        for w in load: w.start()
        time.sleep(.3)
        (home / 'on').touch()
        time.sleep(.15)
        ok = rewrite(c)
        time.sleep(.15)
        (home / 'on').unlink()
        time.sleep(.1)
        for w in load: w.stop = True
        for w in load: w.join(30)
        c.close()
        server.stop(sig=signal.SIGKILL)
    log = [line.split() for line in (home / 'steps').read_text().splitlines()]
    log = [(int(n), float(t), call, name, more) for n, t, call, name, more in log]
    listed = sorted(p.name for p in (data / 'appendonlydir').iterdir())
    # The log's own syncs of the increment in use are no steps of the rewrite.
    mine = [s for s in log if not (s[2] == 'fdatasync' and s[3].endswith('.incr.tomo'))]
    first = next(i for i, s in enumerate(log) if s in mine)
    turn = next(i for i, s in enumerate(log) if s[2] == 'rename' and s[4].endswith('.manifest'))
    # Of those between the begin and the turn some will do.
    between = [s for i, s in enumerate(log) if first < i <= turn and s not in mine]
    chosen = sorted(mine + between[::max(1, len(between) // 8)])
    print('%s: %d steps, of the rewrite: %s' % (label, len(log), ' | '.join('%s %s' % (s[2], (s[3] if s[2] != 'rename' else s[4]).replace('appendonly.aof.', '')) for s in mine)[:900]), flush=True)
    run.check(label + ': the rewrite was successful, no write was refused', (ok, [e for w in load for e in w.errors][:2]), ('ok', []))
    run.check(label + ': one base and one increment are left', [n.split('.')[-2] for n in listed if n.endswith('.tomo')], ['base', 'incr'])
    # Each state once, and with the latest moment at which it can be all that there is.
    cases = {}

    def case(what, at, state):
        kind = tuple(sorted((name, length, '' if name.endswith('.tomo') else source.read_text()) for name, (source, length) in state.items()))
        if kind not in cases or cases[kind][1] < at:
            cases[kind] = (what, at, state)

    for s in chosen:
        copy = home / ('%d.before' % s[0])
        case('crash before %d %s %s' % (s[0], s[2], s[3]), s[1], {p.name: (p, p.stat().st_size) for p in copy.iterdir()})
        for names, state in power_losses(home, log, s[0]) if power else ():
            case('power loss at %d %s %s, names of %s' % (s[0], s[2], s[3], names), s[1], state)
    wrong = []
    for i, (what, at, state) in enumerate(cases.values()):
        boot = run.path / label / ('boot.%d' % i)
        target = boot / 'appendonlydir'
        target.mkdir(parents=True)
        for name, (source, length) in state.items(): (target / name).write_bytes(source.read_bytes()[:length])
        verdict = None
        try:
            with Server(run, '%s/boot.%d.log' % (label, i), args, directory=boot) as server:
                c = server.conn(60)
                found = [w.verdict(lambda key: c.cmd('GET', key), at) for w in load]
                # It goes on from there: a write, and a second restart for one state in ten.
                found.append(None if c.cmd('SET', 'again', '1') == b'OK' else 'no write after the boot')
                verdict = [f for f in found if f]
                c.close()
                server.stop(sig=signal.SIGKILL)
            if not verdict and i % 10 == 0:
                with Server(run, '%s/boot.%d.log' % (label, i), args, directory=boot) as server:
                    c = server.conn(60)
                    verdict = [f for f in [w.verdict(lambda key: c.cmd('GET', key), at) for w in load] +
                               [None if c.cmd('GET', 'again') == b'1' else 'the write after the boot is lost'] if f]
                    c.close()
                    server.stop(sig=signal.SIGKILL)
        except AssertionError as error:
            verdict = [str(error)[-400:]]
        if verdict:
            wrong.append((what, verdict))
        shutil.rmtree(boot, ignore_errors=True)
    lost = sum(what.startswith('power') for what, _, _ in cases.values())
    print('%s: %d writes; booted from %d states, %d of them after a power loss' % (
        label, sum(len(w.acked) for w in load), len(cases), lost), flush=True)
    run.check(label + ': every state boots, with all that was acknowledged and no torn group', wrong[:4], [])
    shutil.rmtree(home)


def failure(run, leg, extra):
    label = 'failure-' + leg
    data = run.path / label / 'data'
    home = run.path / label / 'cut'
    data.mkdir(parents=True)
    args = ['--appendonly', 'yes', '--appendfsync', 'everysec', '--auto-aof-rewrite-percentage', '0'] + extra
    rounds, failed = 0, []
    with Server(run, label, args, env=shim(run, home, data), directory=data) as server:
        table = server.owners(candidates=1000)
        c = server.conn(60)
        load = writers(server, table)
        for w in load: w.start()
        time.sleep(.2)
        count = lambda: len((home / 'steps').read_text().splitlines()) if (home / 'steps').exists() else 0
        for n in range(1, 40):
            (home / 'on').touch()
            before = count()
            (home / 'fail').write_text(str(before + n))
            first = rewrite(c)
            (home / 'on').unlink()
            taken = (home / 'steps').read_text().splitlines()[before:]
            hit = taken[n - 1].split() if len(taken) >= n else None
            if hit is None:
                break
            rounds += 1
            if hit[2] not in ('fsync', 'fdatasync'):
                continue
            acked = sum(len(w.acked) for w in load)
            _lib.wait_until(lambda: sum(len(w.acked) for w in load) > acked + 20, 30)
            again = rewrite(c)
            _lib.wait_until(lambda: _lib.info(c, 'persistence')['aof_last_write_status'] == 'ok', 30)
            failed.append((hit[2], hit[3], first, again))
        for w in load: w.stop = True
        for w in load: w.join(60)
        print('%s: %d steps tried, syncs that failed: %s; %d writes, %d refused' % (label, rounds, failed, sum(len(w.acked) for w in load), sum(len(w.errors) for w in load)), flush=True)
        run.check(label + ': every sync of a rewrite failed once, and the rewrite after it succeeded',
                  (len(failed), sorted({f[3] for f in failed})), lambda x: x[0] >= 5 and x[1] == ['ok'])
        run.check(label + ': writes were refused only while the log was closed', sorted({e.split()[0] for w in load for e in w.errors}),
                  lambda e: set(e) <= ({'MISCONF', 'UNCERTAIN'} if leg == 'strict' else {'MISCONF'}))
        c.close()
        time.sleep(2.2)
        server.stop(sig=signal.SIGKILL)
    with Server(run, label, args, directory=data) as server:
        c = server.conn(60)
        run.check(label + ': a restart has every acknowledged write', [w.verdict(lambda key: c.cmd('GET', key), time.monotonic()) for w in load], [None, None])
        c.close()
        server.stop()
    shutil.rmtree(home)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    p.add_argument('--binary', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--arms', default='steps,failure')
    args = p.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args)
    epoll, strict = ['--net-io', 'epoll'], ['--strict-order', '1']
    cases = []
    if 'steps' in args.arms:
        cases += [lambda: steps(run, 'epoll', epoll, True), lambda: steps(run, 'epoll-strict', epoll + strict, True), lambda: steps(run, 'uring', [], False)]
    if 'failure' in args.arms:
        cases += [lambda: failure(run, 'epoll', epoll), lambda: failure(run, 'strict', epoll + strict)]
    for case in cases:
        try:
            case()
        except Exception:
            traceback.print_exc()
            run.check('completed', False, True)
    return bool(run.finish('persist13_cut'))


if __name__ == '__main__':
    sys.exit(main())
