#!/usr/bin/env python3
"""Manifest card, live half: which files a restart finds, and what may be promised before that.

  python3 tests/v13_manifest_live.py --binary build/tomokv --cores 0-7 --port 20000 --output DIR

E.A01  One directory call around the manifest fails while the log rotates, while a rewrite ends, or in
       BGREWRITEAOF with AOF off. A copy of the directory is the crash image. It is started once with
       every manifest that may survive the crash.
E.A09  CONFIG SET appendonly yes with a base that cannot be written, or a paused rewrite: replies under
       always, WAITAOF, both ways to stop, SWAPDB, and a restart from the files of each step.
E.A10  The same failing base: attempts, staged files, diagnostics, and a BGREWRITEAOF that recovers.

Both orderings, both network engines. Owned processes and directories, no load.
"""
import argparse
import atexit
import os
from pathlib import Path
import random
import resource
import shutil
import signal
import socket
import subprocess
import time

from _lib import Conn, RespError, info, wait_until
from v13_writer_live import Server, armed, check, failures

BASE = random.Random(13).randbytes(300000)
ROOT = Path(__file__).resolve().parent.parent
LOG = ['--appendonly', 'yes', '--appendfsync', 'everysec']
COMMON = ['--enable-debug-command', 'yes', '--databases', '2']
count = 0


def start(args, directory, label, strict, engine, extra, shim=False):
    def closed():
        with socket.socket() as probe:
            return probe.connect_ex(('127.0.0.1', args.port)) != 0

    wait_until(closed, 10)  # the ring of a killed server keeps its listener for a moment
    preload = {'LD_PRELOAD': str(args.shim), 'V13_FAULT': str(directory / 'fault')} if shim else {}
    (directory / 'fault').mkdir(exist_ok=True)
    os.environ.update(preload)
    try:
        server = Server(args, directory, label, strict, engine, COMMON + extra)
    finally:
        for name in preload:
            del os.environ[name]
    atexit.register(lambda: server.process.poll() is None and server.process.kill())
    return server


def peer(server):
    return Conn('127.0.0.1', server.args.port, timeout=30)


def status(server):
    return info(server.conn, 'persistence')


def idle(row):
    return row['aof_rewrite_in_progress'] == '0' and row['aof_rewrite_scheduled'] == '0'


def durable(server):
    armed(server.conn.must('WAITAOF', '1', '0', '10000') == [1, 0], 'durable prefix')


def values(conn, database=0):
    if database:
        conn.must('SELECT', database)
    keys = sorted(conn.must('KEYS', '*'))
    out = {k.decode(): conn.must('GET', k) for k in keys}
    if database:
        conn.must('SELECT', 0)
    return out


def reload(args, image, manifest, strict, engine, databases=(0,)):
    """Start on a copy of the crash image, with this manifest in place. None: it did not start."""
    global count
    count += 1
    directory = args.output / f'reload-{count}'
    shutil.copytree(image, directory)
    path = directory / 'appendonlydir/appendonly.aof.manifest'
    if manifest is None:
        path.unlink(missing_ok=True)
    elif manifest != 'visible':
        path.write_bytes(manifest)
    try:
        # The server whose files these are is still running.
        server = start(argparse.Namespace(**{**vars(args), 'port': args.port + 1}), directory,
                       'reload', strict, engine, LOG)
    except (EOFError, OSError, RuntimeError, AssertionError) as error:
        print(f'  no start: {type(error).__name__}, '
              f'{(directory / "reload.log").read_text(errors="replace").strip().splitlines()[-1:]}')
        return None
    found = [values(server.conn, database) for database in databases]
    server.stop()
    shutil.rmtree(directory)
    return found[0] if len(found) == 1 else found


def crash_image(args, directory):
    global count
    count += 1
    image = args.output / f'image-{count}'
    # A stopped writer keeps rewriting its debug files.
    shutil.copytree(directory, image, ignore=shutil.ignore_patterns('debug-*'))
    return image


def referenced(directory):
    text = (directory / 'appendonly.aof.manifest').read_text()
    return sorted(line.split()[1] for line in text.splitlines() if line.startswith('file '))


def on_disk(directory):
    return sorted(p.name for p in directory.iterdir() if '.base.' in p.name or '.incr.' in p.name)


def directory_fault(args, strict, engine, stage, fault):
    name = f'strict={strict} {engine}: E.A01 {stage}, {fault} fails'
    directory = args.output / f'fault-{strict}-{engine}-{stage}-{fault}'
    directory.mkdir(parents=True)
    logs = directory / 'appendonlydir'
    manifest = logs / 'appendonly.aof.manifest'
    marker = logs / 'debug-aof-rewrite-stage'
    offline = stage == 'offline'
    server = start(args, directory, 'write', strict, engine, [] if offline else LOG, shim=True)
    rewrite = lambda: server.conn.cmd('BGREWRITEAOF')

    def finished():
        return wait_until(lambda: idle(status(server)), 10)

    want = {f'k{i}': b'first' for i in range(20)}
    for key, value in want.items():
        server.conn.must('SET', key, value)
    rewrite()
    armed(finished() and status(server)['aof_last_bgrewrite_status'] == 'ok', 'first generation')
    first = dict(want)
    for i in range(10):
        want[f'k{i}'] = b'second'
        server.conn.must('SET', f'k{i}', b'second')
    server.conn.must('DEL', 'k19')
    del want['k19']
    if not offline:
        durable(server)
        armed(server.conn.must('DEBUG', 'AOF-REWRITE-PAUSE',
                               'before-mark' if stage == 'mark' else 'before-manifest') == b'OK', 'pause')
    before = manifest.read_bytes()
    if offline:
        # The snapshot opens the directory itself before the manifest does.
        (directory / 'fault' / fault).write_text('1' if fault == 'open' else '0')
    server.conn.send('BGREWRITEAOF')
    if not offline:
        # The stopped writer may serve this connection too: its reply comes after the marker.
        armed(wait_until(marker.exists, 10), 'rewrite stopped at its stage')
        before = manifest.read_bytes()
        (directory / 'fault' / fault).write_text('0')
        marker.unlink()
    server.conn.read()
    fired = directory / 'fault' / (fault + '.fired')
    armed(wait_until(fired.exists, 10), 'fault fired')
    armed(finished(), 'attempt over')
    uncertain = fault == 'sync'
    closed = uncertain and stage == 'mark'
    if not offline:
        reply = server.conn.cmd('SET', 'late', 'late')
        if closed:
            check(isinstance(reply, RespError) and b'MISCONF' in reply.message,
                  f'{name}: the log is closed ({reply!r})')
        if reply == b'OK':
            want['late'] = b'late'
            durable(server)
    image = crash_image(args, directory)
    plans = [('visible', want if not offline or manifest.read_bytes() != before else first)]
    if uncertain and before != manifest.read_bytes():
        plans.append((before, first if offline else want))
    got = [reload(args, image, plan, strict, engine) for plan, _ in plans]
    check(all(found == expected for found, (_, expected) in zip(got, plans)),
          f'{name}: every plan that may survive reloads '
          f'({", ".join("ok" if f == e else "no start" if f is None else "wrong data" for f, (_, e) in zip(got, plans))})')
    if not closed:
        rewrite()
        armed(finished(), 'later rewrite')
        check(status(server)['aof_last_bgrewrite_status'] == 'ok' and referenced(logs) == on_disk(logs),
              f'{name}: a later rewrite leaves its own files only {on_disk(logs)}')
    server.stop()


def silent(conn, seconds=.7):
    """No reply yet. The bytes stay unread."""
    conn.sock.settimeout(seconds)
    try:
        conn.sock.recv(1, socket.MSG_PEEK)
        return False
    except (TimeoutError, socket.timeout):
        return True
    finally:
        conn.sock.settimeout(30)


def enabling(args, strict, engine, old_plan):
    name = f'strict={strict} {engine} {"old files" if old_plan else "no files"}'
    directory = args.output / f'enable-{strict}-{engine}-{int(old_plan)}'
    directory.mkdir(parents=True)
    logs = directory / 'appendonlydir'
    marker = logs / 'debug-aof-rewrite-stage'
    server = start(args, directory, 'write', strict, engine, LOG if old_plan else [], shim=True)
    conn = server.conn
    # Without older files an interrupted enable leaves an increment that no manifest names. Such a
    # directory does not boot: reload() returns None.
    old = None
    if old_plan:
        conn.must('SET', 'gone', 'old')
        conn.must('BGREWRITEAOF')
        armed(wait_until(lambda: idle(status(server)), 10), 'first generation')
        conn.must('SET', 'kept', 'old')
        durable(server)
        old = [{'gone': b'old', 'kept': b'old'}, {}]
        conn.must('CONFIG', 'SET', 'appendonly', 'no')
        conn.must('DEL', 'gone')
    conn.must('SET', 'kept', 'new')
    conn.must('SET', 'base', BASE)
    conn.must('SWAPDB', '0', '1')
    conn.must('SET', 'zero', '0')
    # The base has 300,000 bytes. No file may grow past 200,000: every attempt fails after the cut.
    resource.prlimit(server.process.pid, resource.RLIMIT_FSIZE, (200000, resource.RLIM_INFINITY))
    conn.must('CONFIG', 'SET', 'appendfsync', 'always')
    earlier = int(status(server)['aof_rewrites'])
    armed(conn.must('CONFIG', 'SET', 'appendonly', 'yes') == b'OK', 'live enable')
    armed(wait_until(lambda: int(status(server)['aof_rewrite_failures']) >= 3, 20), 'failing base')

    held, group, wait, swap = (peer(server) for _ in range(4))
    held.send('SET', 'held', 'held')
    group.send('MSET', *[part for i in range(32) for part in (f'g{i}', str(i))])
    quiet = all([silent(held), silent(group)])
    check(quiet, f'{name}: E.A09 no success under always before a restart would find it')
    check(conn.must('GET', 'held') == b'held' and conn.must('MGET', 'g0', 'g31') == [b'0', b'31'],
          f'{name}: adjacent control, reads are served meanwhile')
    check(conn.must('WAITAOF', '1', '0', '50') == [0, 0],
          f'{name}: E.A09 WAITAOF credits nothing, a client without own writes included')
    time.sleep(1.5)
    attempts = int(status(server)['aof_rewrites']) - earlier
    plan = referenced(logs) if (logs / 'appendonly.aof.manifest').exists() else []
    staged = [p for p in on_disk(logs) if p not in plan]
    text = (directory / 'write.log').read_text(errors='replace')
    print(f'  attempts {attempts}, staged files {len(staged)}, '
          f'diagnostics {text.count("AOF rewrite")}')
    check(attempts == 3 and len(staged) == 1,
          f'{name}: E.A10 three attempts, then the backoff, one staged increment')
    check(text.count('3 times in a row (snapshot file write failed)') == 1 == text.count('in a row'),
          f'{name}: E.A10 one diagnostic for the backoff, with the reason')

    replies = [conn.cmd('CONFIG', 'SET', 'appendonly', 'no')] if quiet else []
    for option in ('NOSAVE', 'SAVE'):
        try:
            replies.append(conn.cmd('SHUTDOWN', option))
        except (EOFError, ConnectionResetError):
            server.process.wait(20)
            check(False, f'{name}: E.A09 SHUTDOWN {option} is refused (exit {server.process.returncode})')
            image = crash_image(args, directory)
            found = reload(args, image, 'visible', strict, engine, (0, 1))
            print(f'  after that stop a restart finds {sum(map(len, found)) if found else found} keys')
            return
    os.kill(server.process.pid, signal.SIGTERM)
    time.sleep(.5)
    check(all(isinstance(r, RespError) for r in replies) and server.process.poll() is None,
          f'{name}: E.A09 SHUTDOWN, SIGTERM and turning AOF off are refused')

    wait.send('WAITAOF', '1', '0', '0')
    swap.send('SWAPDB', '0', '1')
    armed(silent(wait, .3) and silent(swap, .3), 'both still wait')
    found = reload(args, crash_image(args, directory), 'visible', strict, engine, (0, 1))
    check(found == old, f'{name}: cut during the backoff, a restart finds the old files, or refuses')

    # Let the base through. One attempt stops before its manifest and then fails, the next one
    # stops after it. Both are asked for: BGREWRITEAOF does not wait for the backoff.
    resource.prlimit(server.process.pid, resource.RLIMIT_FSIZE,
                     (resource.RLIM_INFINITY, resource.RLIM_INFINITY))
    for stage in ('before-manifest', 'after-manifest'):
        control = peer(server)
        armed(control.must('DEBUG', 'AOF-REWRITE-PAUSE', stage) == b'OK', 'pause')
        control.send('BGREWRITEAOF')
        armed(wait_until(marker.exists, 10), 'rewrite stopped at its stage')
        image = crash_image(args, directory)
        if stage == 'before-manifest':
            (directory / 'fault/rename').write_text('0')
            want = old
        else:
            # Nobody has swapped yet: base, kept and the database map of the time before.
            want = [{'zero': b'0', 'held': b'held', **{f'g{i}': str(i).encode() for i in range(32)}},
                    {'kept': b'new', 'base': BASE}]
        found = reload(args, image, 'visible', strict, engine, (0, 1))
        check(found == want, f'{name}: cut {stage}, a restart finds the '
              f'{("old" if old else "no usable") if want is old else "new"} files')
        marker.unlink()
        control.read()
        control.close()
        if stage == 'before-manifest':
            armed(wait_until((directory / 'fault/rename.fired').exists, 10), 'manifest refused')
            check(silent(held) and silent(wait, .1), f'{name}: a refused manifest releases nothing')
    check([held.read(), group.read(), wait.read(), swap.read()] == [b'OK', b'OK', [1, 0], b'OK'],
          f'{name}: E.A09 all four waiters answer once the initial rewrite is durable')
    armed(wait_until(lambda: idle(status(server)), 10), 'idle')
    durable(server)
    check(referenced(logs) == on_disk(logs), f'{name}: only the files of the manifest are left')
    check(server.stop() == 0, f'{name}: a stop is accepted again')
    found = reload(args, crash_image(args, directory), 'visible', strict, engine, (0, 1))
    check(found == want[::-1], f'{name}: everything reloads, the last SWAPDB included')


def forced(args, strict, engine):
    """The one way to leave early, and turning AOF off again under everysec."""
    name = f'strict={strict} {engine}'
    directory = args.output / f'forced-{strict}-{engine}'
    directory.mkdir(parents=True)
    server = start(args, directory, 'write', strict, engine, [])
    server.conn.must('SET', 'base', BASE)
    resource.prlimit(server.process.pid, resource.RLIMIT_FSIZE, (200000, resource.RLIM_INFINITY))
    armed(server.conn.must('CONFIG', 'SET', 'appendonly', 'yes') == b'OK', 'live enable')
    armed(wait_until(lambda: int(status(server)['aof_rewrite_failures']) >= 3, 20), 'failing base')
    check(server.conn.cmd('SET', 'k', 'v') == b'OK', f'{name}: everysec replies do not wait')
    check(server.conn.cmd('CONFIG', 'SET', 'appendonly', 'no') == b'OK' and
          not on_disk(directory / 'appendonlydir'),
          f'{name}: AOF can be turned off again and leaves no staged file')
    armed(server.conn.must('CONFIG', 'SET', 'appendonly', 'yes') == b'OK', 'second enable')
    server.conn.send('SHUTDOWN', 'NOSAVE', 'FORCE')
    check(server.process.wait(20) == 0, f'{name}: SHUTDOWN FORCE leaves during the initial rewrite')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--cores', default='0-7')
    parser.add_argument('--port', type=int, default=20000)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--only', choices=['fault', 'enable'])
    parser.add_argument('--strict', type=int, nargs='*', default=[0, 1])
    parser.add_argument('--engine', nargs='*', default=['uring', 'epoll'])
    args = parser.parse_args()
    args.binary = args.binary.resolve()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    args.shim = args.output / 'v13_manifest_preload.so'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O1', '-Wall', '-Werror', '-o', args.shim,
                    ROOT / 'tests/v13_manifest_preload.c'], check=True)
    for strict in args.strict:
        for engine in args.engine:
            if args.only != 'enable':
                for stage in ('mark', 'complete', 'offline'):
                    for fault in ('open', 'rename', 'sync', 'close'):
                        directory_fault(args, strict, engine, stage, fault)
            if args.only != 'fault':
                for old_plan in (False, True):
                    enabling(args, strict, engine, old_plan)
                forced(args, strict, engine)
    print('failures', len(failures))
    raise SystemExit(1 if failures else 0)


if __name__ == '__main__':
    main()
