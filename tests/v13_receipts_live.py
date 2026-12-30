#!/usr/bin/env python3
"""Receipts card, live half: when a finished command may answer, and with what.

  python3 tests/v13_receipts_live.py --binary build/tomokv --cores 0-7 --port 20000 --output DIR

E.A03  A held log write fails. What the log covered stays OK, everything behind it says UNCERTAIN.
E.A08  appendfsync is relaxed while a sync is held: the held reply keeps waiting for it.
C.C19  A reader sees a value whose record is not posted, or joins replies that already wait.
WAITAOF under appendfsync no, and a wait that began before the change.

--cores must name eight CPUs: thread 7 writes the log, every connection here is on another one.
Owned processes and directories, no load. The holds come from tests/v13_manifest_preload.c (syscall
engine) and from the TOMO_AOF_ACK_WINDOW hook, which stops an owner between execution and posting.
"""
import argparse
from collections import defaultdict
import os
from pathlib import Path
import signal
import subprocess
import time

from _lib import RespError, encode, info, landed, shards_of, wait_until
from v13_manifest_live import ROOT, crash_image, idle, peer, reload, silent, start, status
from v13_writer_live import armed, check, failures

WRITER = 7
PLACED = ['--key-lb', '0', '--client-lb', '0', '--appendonly', 'yes']


def on_io(server, wanted=lambda tid: True):
    return on_thread(server, lambda tid: tid != WRITER and wanted(tid))


def on_thread(server, wanted):
    conn = landed(lambda: peer(server), lambda conn: conn.must('DEBUG', 'IO-THREAD'), wanted)
    conn.tid = conn.must('DEBUG', 'IO-THREAD')
    return conn


def owned(conn, prefix):
    """Keys per owner, without the thread that writes the log."""
    names = [f'{prefix}{i}' for i in range(400)]
    keys = defaultdict(list)
    for name, (_, owner) in zip(names, shards_of(conn, names)):
        if owner != WRITER:
            keys[owner].append(name)
    armed(len(keys) > 2 and min(map(len, keys.values())) > 7, 'keys on three owners')
    return [keys[owner] for owner in sorted(keys)], sorted(keys)


def boot(args, name, strict, engine, policy, extra=(), window=None):
    directory = args.output / name
    directory.mkdir(parents=True)
    if window:
        os.environ['TOMO_AOF_ACK_WINDOW'] = str(directory / 'window')
    try:
        server = start(args, directory, 'write', strict, engine,
                       PLACED + ['--appendfsync', policy, '--reorder', args.reorder, *extra], shim=True)
    finally:
        os.environ.pop('TOMO_AOF_ACK_WINDOW', None)
    server.directory = directory
    server.fault = directory / 'fault'
    return server


def uncertain(reply):
    return isinstance(reply, RespError) and reply.message.startswith(b'UNCERTAIN ')


def answered(conn, seconds=5):
    conn.sock.settimeout(seconds)
    try:
        return conn.read()
    except (EOFError, ConnectionResetError):
        return 'connection closed'
    except OSError:  # timed out, now or before
        return 'no reply'


def failure(args, policy):
    """The strict engine holds every write until it is written. This write fails."""
    name = f'strict {policy}'
    server = boot(args, f'failure-{policy}', 1, 'epoll', policy)
    control = on_io(server)
    (one, two, *_), _ = owned(control, 'k')
    trigger, single, mset, exec_, push, script, wait, read, blocked, idle, publish = (on_io(server) for _ in range(11))
    armed(control.must('SET', one[0], 'covered') == b'OK', 'covered write')
    for command in (('MULTI',), ('SET', two[7], 'v'), ('PUBLISH', 'news', 'v')):
        publish.must(*command)
    blocked.send('BLPOP', one[1], 0)
    idle.send('BLPOP', one[7], 0)
    time.sleep(.2)
    (server.fault / 'log-write').write_text('0')
    trigger.send('SET', one[2], 'v')
    armed(wait_until((server.fault / 'log-write.fired').exists, 10), 'log write held')
    single.send('SET', one[3], 'v')
    mset.send('MSET', one[4], 'v', two[4], 'v')
    exec_.raw(b''.join(encode(*c) for c in (('MULTI',), ('SET', one[5], 'v'), ('SET', two[5], 'v'), ('EXEC',))))
    publish.send('EXEC')
    push.send('RPUSH', one[1], 'job')
    script.send('EVAL', "redis.call('SET', KEYS[1], 'v') return 'done'", 1, two[6])
    if policy != 'no':
        wait.raw(encode('SET', one[6], 'v') + encode('WAITAOF', '1', '0', '0'))
    time.sleep(.3)
    read.send('GET', one[3])
    held = [trigger, single, mset, publish, push, blocked, script]
    check(all(silent(c, .2) for c in held), f'{name}: adjacent control, no write answers while held')
    check(silent(read, .2), f'{name}: C.C19 a read of a value nobody has written to the log waits too')
    (server.fault / 'log-write.fail').touch()
    replies = [answered(c) for c in held]
    for _ in range(3):
        answered(exec_)
    replies.append(answered(exec_))
    print('  ' + ' | '.join(str(r)[:44] for r in replies))
    check(all(map(uncertain, replies)), f'{name}: E.A03 every write behind the failure says UNCERTAIN')
    check(answered(read) == b'v', f'{name}: the read reports the value the server holds')
    if policy != 'no':
        got = [answered(wait), answered(wait)]
        check(uncertain(got[0]) and got[1] == [0, 0], f'{name}: a parked WAITAOF is woken and counts nothing ({got[1]!r})')
    check(silent(idle, .3) and b'MISCONF' in getattr(control.cmd('SET', 'late', 'v'), 'message', b''),
          f'{name}: adjacent control, a waiter without data stays, later writes are refused')
    control.send('CONFIG', 'SET', 'appendfsync', 'always')
    reply = answered(control)
    # Not PING: a closed log refuses it, as in Redis.
    alive = isinstance(reply, RespError) and server.process.poll() is None and control.cmd('ECHO', 'up') == b'up'
    check(alive, f'{name}: E.A08 always is refused on a closed log ({reply!r})')
    if alive:
        check(server.stop() == 1, f'{name}: adjacent control, the stop reports the failed log')
    else:
        time.sleep(.5)
        print(f'  process status {server.process.poll()}')
        server.process.kill()
        server.process.wait()
    found = reload(args, crash_image(args, server.directory), 'visible', 1, 'epoll')
    check(found is not None and found.get(one[0]) == b'covered',
          f'{name}: the acknowledged write reloads ({len(found or {})} keys)')


def downgrade(args, strict, policy):
    name = f'strict={strict} always to {policy}'
    server = boot(args, f'downgrade-{strict}-{policy}', strict, 'epoll', 'always')
    write, change = on_io(server), on_io(server)
    (one, *_), _ = owned(change, 'k')
    (server.fault / 'log-sync').write_text('0')
    write.send('SET', one[0], 'v')
    armed(wait_until((server.fault / 'log-sync.fired').exists, 10) and silent(write, .3), 'sync held')
    change.send('CONFIG', 'SET', 'appendfsync', policy)  # the writer's own part waits for the sync
    early = not silent(write, .7)
    (server.fault / 'log-sync.pass').touch()
    check(not early and answered(write) == b'OK' and answered(change) == b'OK',
          f'{name}: E.A08 the reply given under always waits for its sync')
    server.stop()


def waitaof(args, strict, engine):
    name = f'strict={strict} {engine}'
    server = boot(args, f'waitaof-{strict}-{engine}', strict, engine, 'no')
    wanted = b'ERR WAITAOF cannot be used when appendfsync is no: local sync is disabled.'
    server.conn.must('SET', 'k', 'v')

    def refused(*command):
        conn = on_io(server)
        conn.send(*command)
        reply = answered(conn, 1)
        conn.close()
        return getattr(reply, 'message', reply)

    got = [refused('WAITAOF', *a) for a in (('1', '0', '0'), ('1', '0', '100'), ('0', '0', '0'), ('0', '1', '0'))]
    check(got == [wanted] * 4, f'{name}: WAITAOF under no answers at once, timeout zero included ({got[0]!r})')
    got = [refused('WAITAOF', *a) for a in (('2', '0', '0'), ('x', '0', '0'), ('1', '0', '-1'))]
    check(all(b'range' in str(g).encode() or b'integer' in str(g).encode() or b'negative' in str(g).encode()
              for g in got), f'{name}: adjacent control, argument errors come first')
    conn = on_io(server)
    conn.raw(b''.join(encode(*c) for c in (('SET', 'k', 'w'), ('WAITAOF', '1', '0', '0'), ('PING',), ('MULTI',),
                                           ('WAITAOF', '1', '0', '0'), ('EXEC',))))
    got = [answered(conn, .5) for _ in range(6)]
    got = [[getattr(e, 'message', e) for e in g] if isinstance(g, list) else getattr(g, 'message', g) for g in got]
    check(got == [b'OK', wanted, b'PONG', b'OK', b'QUEUED', [wanted]],
          f'{name}: in reply order inside a pipeline, and in MULTI ({got[1]!r}, {got[5]!r})')
    server.conn.must('CONFIG', 'SET', 'appendfsync', 'everysec')
    waiter = on_io(server)
    ident = waiter.must('CLIENT', 'ID')
    parked = lambda: b' flags=b' in server.conn.must('CLIENT', 'LIST', 'ID', ident)
    for _ in range(5):
        waiter.must('SET', 'p', 'u')
        armed(waiter.must('WAITAOF', '1', '0', '0') == [1, 0], 'synced now, so the next sync is a second away')
        waiter.raw(encode('SET', 'p', 'v') + encode('WAITAOF', '1', '0', '0'))
        if wait_until(parked, .5):
            break
        waiter.read(), waiter.read()
    else:
        armed(False, 'WAITAOF parked')
    server.conn.must('CONFIG', 'SET', 'appendfsync', 'no')
    got = [answered(waiter, 3), answered(waiter, 3)]
    check(got == [b'OK', [1, 0]], f'{name}: a wait that began under everysec still gets its sync ({got})')
    server.conn.must('CONFIG', 'SET', 'appendonly', 'no')
    check(b'appendonly is disabled' in str(refused('WAITAOF', '1', '0', '0')).encode(),
          f'{name}: adjacent control, the appendonly error is unchanged')
    server.process.kill()
    server.process.wait()


def visibility(args, strict, engine, policy, local, group):
    """The owner stands between execution and posting. A crash now loses what it has done."""
    name = f'strict={strict} {engine} {policy} read-local={local} {"MSET" if group else "SET"}'
    label = f'visible-{strict}-{engine}-{policy}-{local}-{int(group)}'
    server = boot(args, label, strict, engine, policy, ['--read-local', str(local)], window=True)
    window = lambda suffix: server.directory / f'window.{suffix}'
    control = on_io(server)
    keys, owners = owned(control, 'persistfix:window:')
    key, other, held = keys[0][0], owned(control, 'k')[0][1][0], owners[0]
    window('release').touch()
    old = (key, 'old', other, 'old') if group else (key, 'old')
    armed(control.must('MSET', *old) == b'OK', 'old values')
    if policy != 'no':
        armed(control.must('WAITAOF', '1', '0', '10000') == [1, 0], 'old values durable')
    time.sleep(.1)
    for suffix in ('release', 'entered'):
        window(suffix).unlink(missing_ok=True)
    away = lambda tid: tid != held
    write, get, mget = (on_io(server, away) for _ in range(3))
    if group:
        # Only the first key's owner is stopped. The other one shows the group's value.
        write.send('MSET', key, 'new', other, 'new')
    else:
        write.send('SET', key, 'new')
    armed(wait_until(window('entered').exists, 10), 'owner stopped before posting')
    armed(int(window('entered').read_text().split()[0]) in owners, 'an owner this test placed')
    time.sleep(.2)
    get.send('GET', other if group else key)
    mget.send('MGET', key, other)
    seen = [None if silent(c, .4) else c.read() for c in (get, mget)]
    window('kill').touch()
    armed(server.process.wait(10) == -signal.SIGKILL, 'killed inside the window')
    found = reload(args, crash_image(args, server.directory), 'visible', strict, engine) or {}
    lost = found.get(other if group else key) != b'new'
    armed(lost, 'the crash took the write back')
    check(not any(b'new' in (s if isinstance(s, list) else [s]) for s in seen),
          f'{name}: C.C19 no read shows what a crash takes back ({seen})')


def released(args, strict, engine, policy):
    """The same stop, then released: every reader answers, and what it saw survives a kill."""
    name = f'strict={strict} {engine} {policy}'
    server = boot(args, f'released-{strict}-{engine}-{policy}', strict, engine, policy,
                  ['--read-local', '1'], window=True)
    control = on_io(server)
    keys, owners = owned(control, 'persistfix:window:')
    key = keys[0][0]
    write, get, mget = (on_io(server, lambda tid: tid != owners[0]) for _ in range(3))
    write.send('SET', key, 'new')
    armed(wait_until((server.directory / 'window.entered').exists, 10), 'owner stopped before posting')
    get.send('GET', key)
    mget.send('MGET', key, keys[1][0])
    time.sleep(.2)
    (server.directory / 'window.release').touch()
    got = [answered(get), answered(mget), answered(write)]
    server.process.kill()
    server.process.wait()
    found = reload(args, crash_image(args, server.directory), 'visible', strict, engine) or {}
    check(got == [b'new', [b'new', None], b'OK'] and found.get(key) == b'new',
          f'{name}: C.C19 released readers answer, and what they saw survives ({got})')


def joiner(args, strict):
    name = f'strict={strict} always'
    server = boot(args, f'joiner-{strict}', strict, 'epoll', 'always')
    control = on_io(server)
    (one, two, *_), _ = owned(control, 'k')
    first, second, early = on_io(server), on_io(server), on_io(server)
    late, gone = (on_io(server, lambda tid: tid == early.tid) for _ in range(2))
    count = lambda: int(info(control, 'clients')['connected_clients'])
    clients = 7  # these six and the server's own. Closing the misplaced ones takes a moment.
    armed(wait_until(lambda: count() == clients, 5), 'connections counted')
    for hold in ('log-sync', 'log-sync2'):
        (server.fault / hold).write_text('0')
    first.send('SET', one[0], 'a')
    armed(wait_until((server.fault / 'log-sync.fired').exists, 10), 'first sync held')
    early.send('GET', one[0])
    gone.send('GET', one[0])
    time.sleep(.2)
    gone.close()
    second.send('SET', two[0], 'b')
    time.sleep(.2)
    late.send('GET', two[0])
    armed(silent(early, .3) and silent(late, .3), 'both readers wait')
    (server.fault / 'log-sync.pass').touch()
    armed(wait_until((server.fault / 'log-sync2.fired').exists, 10), 'second sync held')
    check(answered(early) == b'a', f'{name}: adjacent control, the first reader leaves with its sync')
    check(silent(late, .5), f'{name}: C.C19 a reader that joined later waits for its own')
    (server.fault / 'log-sync2.pass').touch()
    got = [answered(late), answered(first), answered(second)]
    check(got == [b'b', b'OK', b'OK'] and wait_until(lambda: count() == clients - 1, 5),
          f'{name}: everybody answers, a reader that left while waiting is gone ({got}, {clients} -> {count()})')
    check(server.stop() == 0, f'{name}: clean stop')


def publishing(args, strict):
    """The IO thread, not an owner, finishes an EXEC that publishes, and FUNCTION. Both have records."""
    name = f'strict={strict} always'
    server = boot(args, f'publishing-{strict}', strict, 'epoll', 'always')
    write, exec_, listener, load = (on_io(server) for _ in range(4))
    (one, *_), _ = owned(write, 'k')
    listener.must('SUBSCRIBE', 'news')
    for command in (('MULTI',), ('SET', one[0], 'v'), ('PUBLISH', 'news', 'v')):
        exec_.must(*command)
    (server.fault / 'log-sync').write_text('0')
    write.send('SET', one[1], 'v')
    armed(wait_until((server.fault / 'log-sync.fired').exists, 10) and silent(write, .3), 'sync held')
    exec_.send('EXEC')
    load.send('FUNCTION', 'LOAD', "#!lua name=lib\nredis.register_function('f', function() return 1 end)")
    early = [not silent(exec_, .7), not silent(listener, .1), not silent(load, .1)]
    (server.fault / 'log-sync.pass').touch()
    got = [answered(exec_), answered(listener), answered(load), answered(write)]
    check(early == [False] * 3 and got == [[b'OK', 1], [b'message', b'news', b'v'], b'lib', b'OK'],
          f'{name}: an EXEC that publishes, its message and FUNCTION LOAD wait for the sync ({early}, {got})')
    server.stop()


def busy(args, strict, policy):
    """An endless script has written, so its receipt stays open. The others still get their answers."""
    name = f'strict={strict} {policy}'
    server = boot(args, f'busy-{strict}-{policy}', strict, 'epoll', policy)
    script = on_io(server)
    script.must('CONFIG', 'SET', 'busy-reply-threshold', '100')
    keys, owners = owned(script, 'k')
    near = on_io(server, lambda tid: tid == owners[0])  # this thread runs the script
    far = on_io(server, lambda tid: tid != owners[0])
    script.send('EVAL', "redis.call('SET', KEYS[1], 'v') while true do end", 1, keys[0][0])
    time.sleep(.6)
    got = []
    for conn in (near, far):
        for command in (('GET', keys[1][0]), ('SCRIPT', 'KILL')):
            conn.send(*command)
            reply = answered(conn, 2)
            got.append(getattr(reply, 'message', str(reply).encode()).split(b' ')[0])
    check(got == [b'BUSY', b'UNKILLABLE'] * 2,
          f'{name}: adjacent control, a busy script does not silence the others ({got})')
    far.send('SHUTDOWN', 'NOSAVE')
    try:
        server.process.wait(15)
    except subprocess.TimeoutExpired:
        server.process.kill()
        server.process.wait()


def stranger(args, strict, policy, local):
    """The same script, long before anybody is told BUSY. It delays only who reads what it wrote."""
    name = f'strict={strict} {policy} read-local={local}'
    server = boot(args, f'stranger-{strict}-{policy}-{local}', strict, 'epoll', policy, ['--read-local', str(local)])
    control = on_io(server)
    control.must('CONFIG', 'SET', 'busy-reply-threshold', '60000')
    keys, owners = owned(control, 'k')
    one, two = keys[1], keys[2]
    armed(control.must('MSET', one[0], 'old', two[0], 'old') == b'OK' and control.must('RPUSH', one[4], 'job') == 1
          and control.must('XADD', one[5], '1-1', 'f', 'v'), 'old values')
    script, get, mget, put, mset, exec_, written = (on_io(server, lambda tid: tid != owners[0]) for _ in range(7))
    pop, empty, stream, quiet = (on_io(server, lambda tid: tid != owners[0]) for _ in range(4))
    script.send('EVAL', "redis.call('SET', KEYS[1], 'v') while true do end", 1, keys[0][0])
    time.sleep(.4)
    get.send('GET', one[0])
    mget.send('MGET', one[0], two[0])
    put.send('SET', one[1], 'v')
    mset.send('MSET', one[2], 'v', two[2], 'v')
    exec_.raw(b''.join(encode(*c) for c in (('MULTI',), ('SET', one[3], 'v'), ('GET', two[0]), ('EXEC',))))
    written.send('GET', keys[0][0])
    pop.send('BLPOP', one[4], '0')
    empty.send('BLPOP', one[6], '0.1')
    stream.send('XREAD', 'BLOCK', '0', 'STREAMS', one[5], '0')
    quiet.send('XREAD', 'BLOCK', '100', 'STREAMS', one[5], '$')
    got = [answered(c, 3) for c in (get, mget, put, mset)] + [[answered(exec_, 3) for _ in range(4)][3]]
    check(got == [b'old', [b'old', b'old'], b'OK', b'OK', [b'OK', b'old']],
          f'{name}: a script on one owner does not hold up the others ({got})')
    got = [answered(c, 3) for c in (pop, empty, stream, quiet)]
    check(got == [[one[4].encode(), b'job'], None, [[one[5].encode(), [[b'1-1', [b'f', b'v']]]]], None],
          f'{name}: nor blocked commands, served or timed out ({got})')
    check(silent(written, .3), f'{name}: C.C19 what it wrote is not shown')
    server.process.kill()
    server.process.wait()


def timeout(args, strict):
    """A block that ended without data shows none. It does not wait for the log."""
    name = f'strict={strict} always'
    server = boot(args, f'timeout-{strict}', strict, 'epoll', 'always')
    control, write, pop, move, zpop, stream, freed, served, push = (on_io(server) for _ in range(9))
    (one, *_), _ = owned(control, 'k')
    ident = freed.must('CLIENT', 'ID')
    (server.fault / 'log-sync').write_text('0')
    write.send('SET', one[0], 'v')
    armed(wait_until((server.fault / 'log-sync.fired').exists, 10) and silent(write, .3), 'sync held')
    served.send('BLPOP', one[1], '0')
    freed.send('BLPOP', one[2], '0')
    pop.send('BLPOP', one[2], '0.1')
    move.send('BLMOVE', one[2], one[3], 'LEFT', 'LEFT', '0.1')
    zpop.send('BZPOPMIN', one[4], '0.1')
    stream.send('XREAD', 'BLOCK', '100', 'STREAMS', one[5], '$')
    got = [answered(c, 1) for c in (pop, move, zpop, stream)]
    control.send('CLIENT', 'UNBLOCK', ident)
    got += [answered(control, 1), answered(freed, 1)]
    check(got == [None] * 4 + [1, None],
          f'{name}: timeouts and an unblock are answered while the log is held ({got})')
    push.send('RPUSH', one[1], 'job')
    check(silent(served, .3) and silent(push, .1), f'{name}: adjacent control, a served one waits for its sync')
    (server.fault / 'log-sync.pass').touch()
    got = [answered(c) for c in (served, push, write)]
    check(got == [[one[1].encode(), b'job'], 1, b'OK'] and server.stop() == 0,
          f'{name}: adjacent control, and then answers ({got})')


def full(args, strict, clients):
    """The log takes nothing for a while. An owner that commits a group into a full channel goes on."""
    name = f'strict={strict} no'  # under everysec the default engine sends nothing before it is written
    server = boot(args, f'full-{strict}', strict, 'epoll', 'no')
    control, trigger = on_io(server), on_io(server)
    writers = [on_io(server) for _ in range(clients)]
    threads = [on_io(server, lambda tid, want=want: tid == want) for want in range(WRITER)]
    # Nothing for the writer's own shards: its thread is stopped, and nobody else can run that.
    each = 2000 // clients
    names = [f'g{i}' for i in range(5000)]
    names = [name for name, (_, owner) in zip(names, shards_of(control, names)) if owner != WRITER]
    armed(len(names) >= 2 * clients * each, 'enough keys')
    (server.fault / 'log-write').write_text('0')
    trigger.send('SET', names.pop(), 'v')
    armed(wait_until((server.fault / 'log-write.fired').exists, 10), 'log write held')
    wanted = {name: b'%d' % (i // 2) for i, name in enumerate(names[:2 * clients * each])}
    groups = [encode('MSET', *(x for pair in part for x in pair)) for part in zip(*[iter(wanted.items())] * 2)]
    for n, conn in enumerate(writers):
        conn.raw(b''.join(groups[n::clients]))
    time.sleep(.5)
    for conn in threads:
        conn.send('ECHO', 'up')
    got = [answered(conn, 2) for conn in threads]
    (server.fault / 'log-write.pass').touch()
    check(got == [b'up'] * WRITER, f'{name}: every thread serves while the log takes nothing ({got})')
    replies = {str(answered(conn, 20)) for conn in writers for _ in range(each)}
    armed(replies == {"b'OK'"} and answered(trigger) == b'OK', 'every write answered')
    control.must('CONFIG', 'SET', 'appendfsync', 'everysec')
    armed(control.must('SET', 'last', 'v') == b'OK' and control.must('WAITAOF', '1', '0', '10000') == [1, 0], 'synced')
    server.process.kill()
    server.process.wait()
    found = reload(args, crash_image(args, server.directory), 'visible', strict, 'epoll') or {}
    missing = [key for key, value in wanted.items() if found.get(key) != value]
    check(not missing, f'{name}: every group is in the log ({len(wanted)} keys, {len(missing)} missing)')


def rendezvous(args, strict):
    """CONFIG stops everybody while an owner is inside a long record, and that owner needs the writer."""
    name = f'strict={strict} everysec'
    server = boot(args, f'rendezvous-{strict}', strict, 'uring', 'everysec')
    big, change = on_io(server), on_io(server)
    (one, *_), _ = owned(change, 'k')
    value = 'x' * (128 << 20)
    slowest = 0
    for turn in range(16):
        armed(wait_until(lambda: idle(status(server)), 20), 'first rewrite done')
        big.send('SET', one[0], value)  # returns when the server has read nearly all of it
        time.sleep(turn * .01)  # the record takes long enough to be hit by one of these
        began = time.monotonic()
        change.send('CONFIG', 'SET', 'appendonly', 'no')
        reply = answered(change, 20)
        slowest = max(slowest, time.monotonic() - began)
        armed(answered(big, 20) == b'OK' and change.must('DEL', one[0]) == 1, 'long record written')
        if reply != b'OK':
            break
        armed(change.cmd('CONFIG', 'SET', 'appendonly', 'yes') == b'OK', 'log on again')
    check(reply == b'OK' and slowest < 3,
          f'{name}: an owner inside a long record does not stall CONFIG (turn {turn}, {slowest:.1f} s, {reply!r})')
    server.process.kill()
    server.process.wait()


def flush_first(args, strict):
    """DEBUG LOADAOF waits for the log, on a thread that owes the log its own part of a group."""
    name = f'strict={strict} everysec'
    server = boot(args, f'flush-{strict}', strict, 'epoll', 'everysec')
    control = on_io(server)
    keys, owners = owned(control, 'k')
    admin = on_io(server, lambda tid: tid == owners[0])
    writers = [on_io(server, lambda tid: tid != owners[0]) for _ in range(6)]
    burst = [b''.join(encode('MSET', near, n, far, n) for near, far in zip(keys[0][:7], keys[1][:7]))
             for n in range(len(writers))]
    slowest = 0
    for turn in range(200):
        for conn, bytes_ in zip(writers, burst):
            conn.raw(bytes_)
        began = time.monotonic()
        admin.send('DEBUG', 'LOADAOF')
        reply = answered(admin, 20)
        slowest = max(slowest, time.monotonic() - began)
        armed({str(answered(conn)) for conn in writers for _ in range(7)} == {"b'OK'"}, 'writes answered')
        if reply != b'OK':
            break
    check(reply == b'OK' and slowest < 3,
          f'{name}: DEBUG LOADAOF does not wait for its own thread (turn {turn}, {slowest:.1f} s, {reply!r})')
    server.process.kill()
    server.process.wait()


def final_cut(args, strict):
    """FUNCTION LOAD waits for the final save, on the thread that writes the log."""
    name = f'strict={strict} everysec'
    server = boot(args, f'cut-{strict}', strict, 'epoll', 'everysec')
    control, stop = on_io(server), on_io(server)
    big = on_io(server, lambda tid: tid != stop.tid)
    load = on_thread(server, lambda tid: tid == WRITER)
    (one, *_), _ = owned(control, 'k')
    armed(control.must('SET', one[0], 'v') == b'OK', 'something to save')
    (server.fault / 'image-write').write_text('0')
    stop.send('SHUTDOWN', 'SAVE')
    armed(wait_until((server.fault / 'image-write.fired').exists, 10), 'final image held')
    load.send('FUNCTION', 'LOAD', "#!lua name=lib\nredis.register_function('f', function() return 1 end)")
    big.send('SET', one[1], 'x' * (8 << 20))  # many times what a log channel takes
    waits = silent(load, .3) and silent(big, .1)
    (server.fault / 'image-write.pass').touch()
    try:
        status = server.process.wait(10)
    except subprocess.TimeoutExpired:
        status = 'still running'
        server.process.kill()
        server.process.wait()
    got = [answered(load), answered(big)]
    check(waits and status == 0 and got == ['connection closed'] * 2,
          f'{name}: adjacent control, the final save ends while a FUNCTION LOAD waits for it ({status}, {got})')


def generation(args, strict):
    """AOF is turned off, and on again, while replies wait for the old log."""
    name = f'strict={strict} always'
    server = boot(args, f'generation-{strict}', strict, 'epoll', 'always')
    write, read, change = (on_io(server) for _ in range(3))
    (one, *_), _ = owned(change, 'k')
    (server.fault / 'log-sync').write_text('0')
    write.send('SET', one[0], 'v')
    armed(wait_until((server.fault / 'log-sync.fired').exists, 10), 'sync held')
    read.send('GET', one[0])
    change.send('CONFIG', 'SET', 'appendonly', 'no')
    armed(silent(read, .3) and silent(change, .3), 'the reader and the change wait')
    (server.fault / 'log-sync.pass').touch()
    got = [answered(c) for c in (write, read, change)]
    got += [change.cmd('CONFIG', 'SET', 'appendonly', 'yes'), write.cmd('SET', one[1], 'w'), read.cmd('GET', one[1])]
    check(got == [b'OK', b'v', b'OK', b'OK', b'OK', b'w'] and server.stop() == 0,
          f'{name}: adjacent control, waiting replies survive AOF off and on ({got})')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--cores', default='0-7')
    parser.add_argument('--port', type=int, default=20000)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--reorder', choices=('0', '1'), default='0', help='1: the loop in src/core/reorder.cc')
    parser.add_argument('--only', nargs='*', default=['failure', 'downgrade', 'waitaof', 'visibility', 'joiner',
                                                      'publishing', 'busy', 'stranger', 'timeout', 'full',
                                                      'rendezvous', 'flush_first', 'final_cut', 'generation'])
    args = parser.parse_args()
    args.binary = args.binary.resolve()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    args.shim = args.output / 'v13_manifest_preload.so'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O1', '-Wall', '-Werror', '-o', args.shim,
                    ROOT / 'tests/v13_manifest_preload.c'], check=True)
    if 'failure' in args.only:
        for policy in ('everysec', 'no'):
            failure(args, policy)
    for strict in (0, 1):
        if 'downgrade' in args.only:
            for policy in ('everysec', 'no'):
                downgrade(args, strict, policy)
        if 'joiner' in args.only:
            joiner(args, strict)
        if 'publishing' in args.only:
            publishing(args, strict)
        if 'busy' in args.only:
            for policy in ('always', 'everysec') if strict else ('always',):
                busy(args, strict, policy)
        if 'stranger' in args.only:
            for policy in ('always', 'everysec', 'no') if strict else ('always',):
                for local in (0, 1):
                    stranger(args, strict, policy, local)
        if 'timeout' in args.only:
            timeout(args, strict)
        if 'full' in args.only:
            # The strict engine holds every reply here, so only many clients get enough under way.
            full(args, strict, 1000 if strict else 40)
        if 'rendezvous' in args.only:
            rendezvous(args, strict)
        if 'flush_first' in args.only:
            flush_first(args, strict)
        if 'final_cut' in args.only:
            final_cut(args, strict)
        if 'generation' in args.only:
            generation(args, strict)
        for engine in ('uring', 'epoll'):
            if 'waitaof' in args.only:
                waitaof(args, strict, engine)
            if 'visibility' in args.only:
                for policy in ('always', 'everysec', 'no') if strict else ('always',):
                    for local in (0, 1):
                        # The hook stops a group's participant in the strict engine only.
                        for group in (False, True) if strict else (False,):
                            visibility(args, strict, engine, policy, local, group)
                    released(args, strict, engine, policy)
    print('failures', len(failures))
    raise SystemExit(1 if failures else 0)


if __name__ == '__main__':
    main()
