#!/usr/bin/env python3
"""What stands on a group is not in the log without the group (docs/design/persistence.md).

An MSET, EXEC, RENAME or script over several shards counts after a crash when its marker is in the file, and the marker
comes behind the parts of all its shards. A later write is a picture of its key, with the group's change in it. It used
to be in the file at once. When one owner was late with its part, a crash took the group and kept that picture: half of
an MSET was in the data for good, and with RENAME and LMOVE elements were gone or there twice, also some that had been
acknowledged and synced long before.

One worker is held just before it hands over its part of a group (the hook TOMO_AOF_ACK_WINDOW). The group is decided,
everybody sees it, and the log cannot have it. Meanwhile something else stands on it: a write on another key of the
group, another group, or a command that reads there and writes in a third shard (COPY, a STORE form, a script, EXEC).

  kill      kill -9 at that moment. A restart has a beginning of what happened, whole: nothing, the group, or all.
  return    The worker goes on. Everything gets into the file, WAITAOF says so, and a restart has it.
  torn      Strict order: COPY in one shard has logged both keys, long ones, and the kill came before the end of that. No
            restart counts it. The first one goes on behind it in the same file, so the second has it in the middle:
            that one refused the whole log."""
import argparse
import os
from pathlib import Path
import signal
import struct
import sys
import time
import traceback

import _lib
from persist13_lib import Run, Server

ARGS = ['--appendonly', 'yes', '--auto-aof-rewrite-percentage', '0', '--key-lb', '0', '--client-lb', '0', '--enable-debug-command', 'yes']
ENGINES = {'uring': [], 'epoll': ['--net-io', 'epoll'], 'db1': ['--databases', '1'], 'readlocal': ['--read-local', '1'], 'strict': ['--strict-order', '1']}
COPY = "redis.call('SET', KEYS[2], redis.call('GET', KEYS[1])) return 1"


class Late:
    """Keys a, b, c and d on four workers, none of them the log's. The worker of b hands over nothing while it is held."""

    def __init__(self, run, server, window):
        self.window, self.server = window, server
        table, late = server.owners(candidates=4000), server.owners(prefix='persistfix:window', candidates=400)
        workers = sorted(o for o in table if o != max(table))
        self.owner = next(o for o in workers if o in late)
        a, c, d = [o for o in workers if o != self.owner][:3]
        self.keys = [next(iter(table[a].values()))[0], next(iter(late[self.owner].values()))[0],
                     next(iter(table[c].values()))[0], next(iter(table[d].values()))[0]]
        self.group, self.then = server.on(d, 60), server.on(d, 60)

    def file(self, what):
        return self.window.with_name(self.window.name + what)

    def hold(self):
        self.file('.entered').unlink(missing_ok=True)
        self.file('.release').unlink(missing_ok=True)

    def release(self):
        self.file('.release').touch()

    def close(self):
        self.group.close()
        self.then.close()


def state(conn, keys):
    read = {b'none': lambda k: None, b'string': lambda k: conn.cmd('GET', k).decode(),
            b'list': lambda k: [x.decode() for x in conn.cmd('LRANGE', k, 0, -1)],
            b'set': lambda k: sorted(x.decode() for x in conn.cmd('SMEMBERS', k))}
    return [read[conn.cmd('TYPE', k)](k) for k in keys]


def cases(a, b, c, d):
    """name: (what was there, the group, what stands on it)"""
    old, mset = [['MSET', a, 'old', b, 'old', c, 'old', d, 'old']], [['MSET', a, 'new', b, 'new']]
    lists = [['RPUSH', a, '1', '2'], ['RPUSH', b, '3']]
    return {
        'a write': (old, mset, [['APPEND', a, '+']]),
        'a script and INCR': ([['MSET', a, '1', b, '1']], [['EVAL', "redis.call('INCRBY', KEYS[1], 4) redis.call('INCRBY', KEYS[2], 4) return 1", 2, a, b]], [['INCR', a]]),
        'EXEC': (old, [['MULTI'], ['APPEND', a, '!'], ['APPEND', b, '!'], ['EXEC']], [['APPEND', a, '+']]),
        'a group on a group': (old, mset, [['MULTI'], ['APPEND', a, '+'], ['APPEND', c, '+'], ['EXEC']]),
        'a deadline and a DEL': (old, mset, [['PEXPIRE', a, 600000], ['DEL', a]]),
        'RENAME': (lists, [['RENAME', a, b]], [['RPUSH', a, '17']]),
        'LMOVE': (lists, [['LMOVE', a, b, 'LEFT', 'RIGHT']], [['RPUSH', a, '17']]),
        'DEL': (old, [['DEL', a, b]], [['APPEND', a, '+']]),
        'COPY': (old, mset, [['COPY', a, c, 'REPLACE']]),
        'a STORE form': ([['SADD', a, '1'], ['SADD', b, '1']], [['MULTI'], ['SADD', a, '2'], ['SADD', b, '2'], ['EXEC']], [['SUNIONSTORE', c, a, d]]),
        'a script that copies': (old, mset, [['EVAL', COPY, 2, a, c]]),
        'COPY in EXEC': (old, mset, [['MULTI'], ['COPY', a, c, 'REPLACE'], ['SET', d, 'x'], ['EXEC']]),
        'a copy of a copy': (old, mset, [['COPY', a, c, 'REPLACE'], ['COPY', c, d, 'REPLACE']]),
    }


def settle(conn, commands):
    for command in commands:
        reply = conn.cmd(*command)
        assert not isinstance(reply, Exception), (command, reply)


def beginnings(late, before, group, after):
    """What a beginning of the history leaves: nothing of it, the group, and then each command behind it. The server says so."""
    states, whole = [], [group] + ([after] if after[0] == ['MULTI'] else [[c] for c in after])
    for n in range(len(whole) + 1):
        settle(late.then, [['FLUSHALL']] + before + sum(whole[:n], []))
        states.append(state(late.then, late.keys))
    settle(late.then, [['FLUSHALL']])
    return states


def happen(late, group, after):
    """The group is decided and one part of it is not handed over. Then the rest happens. The replies may wait."""
    # Nobody is on his way through the window any more. (Under appendfsync no there is nothing to wait for.)
    if isinstance(late.then.cmd('WAITAOF', 1, 0, 20000), Exception): time.sleep(.5)
    late.hold()
    late.group.raw(b''.join(_lib.encode(*c) for c in group))
    assert _lib.wait_until(late.file('.entered').exists, 20), ('the worker of b is held', group)
    time.sleep(.05)
    late.then.raw(b''.join(_lib.encode(*c) for c in after))
    time.sleep(.15)


def kill(run, engine, policy, only):
    label = 'kill-%s-%s' % (engine, policy)
    args = ARGS + ['--appendfsync', policy] + ENGINES[engine]
    window = run.path / (label + '.window')
    torn, seen = [], []
    for name in cases(*'abcd'):
        if only and name not in only: continue
        data = '%s-%s' % (label, name.replace(' ', '-'))
        with Server(run, data, args, env={'TOMO_AOF_ACK_WINDOW': str(window)}) as server:
            late = Late(run, server, window)
            late.release()
            before, group, after = cases(*late.keys)[name]
            states = beginnings(late, before, group, after)
            settle(late.then, before + [['BGREWRITEAOF']])
            _lib.wait_until(lambda: _lib.info(late.then, 'persistence')['aof_rewrite_in_progress'] == '0', 30)
            happen(late, group, after)
            server.stop(sig=signal.SIGKILL)
            late.close()
        late.release()
        with Server(run, data, args, env={'TOMO_AOF_ACK_WINDOW': str(window)}) as server:
            conn = server.conn(60)
            found = state(conn, late.keys)
            conn.close()
            server.stop()
        seen.append(states.index(found) if found in states else -1)
        if found not in states: torn.append((name, found, 'and not one of', states))
    print('%s: how far each history came back: %s' % (label, seen), flush=True)
    run.check(label + ': a restart has a beginning of what happened, whole', torn, [])


def returned(run, engine, policy, only):
    label = 'return-%s-%s' % (engine, policy)
    args = ARGS + ['--appendfsync', policy] + ENGINES[engine]
    window = run.path / (label + '.window')
    with Server(run, label, args, env={'TOMO_AOF_ACK_WINDOW': str(window)}) as server:
        late = Late(run, server, window)
        late.release()
        wrong = []
        for name, (before, group, after) in cases(*late.keys).items():
            if only and name not in only: continue
            states = beginnings(late, before, group, after)
            settle(late.then, before)
            happen(late, group, after)
            late.release()
            replies = [late.group.read() for _ in group] + [late.then.read() for _ in after]
            if any(isinstance(r, Exception) for r in replies): wrong.append((name, replies))
            if policy != 'no' and late.then.cmd('WAITAOF', 1, 0, 20000)[0] != 1: wrong.append((name, 'never synced'))
            found = state(late.then, late.keys)
            if found != states[-1]: wrong.append((name, found, states[-1]))
        run.check(label + ': everybody gets through, and the data are right', wrong, [])
        last = state(late.then, late.keys)
        late.close()
        run.check(label + ': clean stop', server.stop(), 0)
    with Server(run, label, args, env={'TOMO_AOF_ACK_WINDOW': str(window)}) as server:
        conn = server.conn(60)
        run.check(label + ': a restart has the last state', state(conn, late.keys), last)
        conn.close()
        server.stop()


def frames(path):
    """Of a log file: where each frame begins, and its flags."""
    data, at, found = path.read_bytes(), 80, []
    while at + 40 <= len(data):
        tag, _, _, flags, size, header = struct.unpack_from('<6I', data, at)
        assert (tag, header) == (0x4D524641, 40), (path, at)
        found.append((at, flags))
        at += header + size
    return found


def torn(run, engine, policy, only):
    if engine != 'strict': return
    label = 'torn-%s-%s' % (engine, policy)
    args = ARGS + ['--appendfsync', policy] + ENGINES[engine]
    with Server(run, label, args) as server:
        keys = next(keys for shards in server.owners().values() for keys in shards.values() if len(keys) > 2)[:3]
        conn = server.conn(60)
        settle(conn, [['SET', key, c * 120000] for key, c in zip(keys, 'xyz')])
        expected = state(conn, keys)
        settle(conn, [['COPY', keys[0], keys[1], 'REPLACE']])
        conn.close()
        server.stop()
    log, = (server.directory / 'appendonlydir').glob('*.incr.tomo')
    written = frames(log)
    last = [i for i, (_, flags) in enumerate(written) if flags == 2][-1]  # the second value is complete with it
    os.truncate(log, written[last + 1][0])
    for start in (1, 2, 3):
        with Server(run, label, args) as server:
            conn = server.conn(60)
            run.check('%s: start %d has nothing of it' % (label, start), state(conn, keys), expected)
            for i in (0, 2): expected[i] = 'of start %d' % start
            settle(conn, [['SET', keys[i], expected[i]] for i in (0, 2)])
            conn.close()
            server.stop()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--arms', default='kill,return,torn')
    parser.add_argument('--engines', default='uring:everysec,uring:always,epoll:no,db1:everysec,strict:everysec')
    parser.add_argument('--only', default='', help='cases, separated by commas')
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    run = Run(args, memory=True)
    only = [x for x in args.only.split(',') if x]
    for arm in args.arms.split(','):
        for leg in args.engines.split(','):
            try:
                {'kill': kill, 'return': returned, 'torn': torn}[arm](run, *leg.split(':'), only)
            except Exception:
                traceback.print_exc()
                run.check('completed', False, True)
    return bool(run.finish('persist13_order'))


if __name__ == '__main__':
    sys.exit(main())
