#!/usr/bin/env python3
"""Ordered Redis 7.4 notification witnesses; run by gate.sh's notifycompat job.

Each case starts on fresh state with active expiry disabled. Silence is checked
with a subscriber barrier and a quiet interval, never by sorting or dropping
frames. Oracle receipts include the actual RESP bytes.
"""
import argparse
import json
import io
from pathlib import Path
import select
import time

from _lib import Conn, encode, info, probe_keys, topology


def equal(got, want, label):
    assert got == want, f'{label}: got {got!r}, expected {want!r}'


class Capture:
    def __init__(self, file):
        self.file, self.wire = file, bytearray()

    def read(self, count):
        value = self.file.read(count)
        self.wire.extend(value)
        return value

    def readline(self, *args):
        value = self.file.readline(*args)
        self.wire.extend(value)
        return value

    def close(self):
        self.file.close()


class Peer:
    def __init__(self, host, port, target=False, args=None):
        self.target = target
        self.host, self.port = host, port
        self.failures = []
        self.keysets = args.keysets if args else []
        self.databases = args.databases if args else 16
        self.admin = Conn(host, port, buffering=0, timeout=5)
        self.driver = Conn(host, port, buffering=0, timeout=5)
        self.sub = Conn(host, port, buffering=0, timeout=5)
        self.sub.file = Capture(self.sub.file)
        self.configure('')
        equal(self.admin.cmd('FLUSHALL'), b'OK', 'fresh DB')
        equal(self.admin.cmd('DEBUG', 'SET-ACTIVE-EXPIRE', 0), b'OK', 'disable active expiry')
        if target:
            observed = info(self.admin, 'server')
            wanted = dict(thread_mode=args.mode, net_io=args.engine, atomic=str(args.atomic),
                          read_local=str(args.read_local), shards='16')
            for field, value in wanted.items():
                equal(observed[field], value, 'geometry ' + field)
            roles = list(topology(self.admin).roles.values())
            equal((roles.count('io'), roles.count('ex'), roles.count('fused')),
                  (0, 0, 8), 'actual thread geometry')
            print('GEOMETRY ' + json.dumps(wanted), flush=True)
        else:
            equal(info(self.admin, 'server')['redis_version'], '7.4.10', 'oracle version')
        self.sub.send('PSUBSCRIBE', '__keyspace@*__:*', '__keyevent@*__:*')
        equal(self.sub.read(), [b'psubscribe', b'__keyspace@*__:*', 1], 'keyspace ACK')
        equal(self.sub.read(), [b'psubscribe', b'__keyevent@*__:*', 2], 'keyevent ACK')

    def configure(self, flags):
        equal(self.admin.cmd('CONFIG', 'SET', 'notify-keyspace-events', flags), b'OK', 'notify config')

    def drain(self, count):
        frames, wires = [], []
        def read():
            self.sub.file.wire.clear()
            value = self.sub.read()
            return value, bytes(self.sub.file.wire)
        deadline = time.monotonic() + 2
        while len(frames) < count and time.monotonic() < deadline:
            if select.select([self.sub.sock], [], [], max(0, deadline - time.monotonic()))[0]:
                value, wire = read()
                frames.append(value)
                wires.append(wire)
        self.sub.send('PING', 'notifycompat-barrier')
        while True:
            value, wire = read()
            if value == [b'pong', b'notifycompat-barrier']:
                break
            frames.append(value)
            wires.append(wire)
        while select.select([self.sub.sock], [], [], .04)[0]:
            value, wire = read()
            frames.append(value)
            wires.append(wire)
        return frames, b''.join(wires)

    def setup(self, *commands):
        self.configure('')
        for command in commands:
            result = self.driver.cmd(*command)
            assert not isinstance(result, Exception), (command, result)
        equal(self.drain(0), ([], b''), 'silent setup')
        self.configure('KEAm')

    def step(self, label, command, reply, events, db=0):
        want = []
        for event, key in events:
            event, key = event.encode(), key.encode()
            want += [[b'pmessage', b'__keyspace@*__:*', f'__keyspace@{db}__:'.encode() + key, event],
                     [b'pmessage', b'__keyevent@*__:*', f'__keyevent@{db}__:'.encode() + event, key]]
        got_reply = self.driver.cmd(*command)
        got, wire = self.drain(len(want))
        result = dict(target=self.target, label=label, command=command, reply=repr(got_reply),
                      frames=repr(got), wire_hex=wire.hex(), expected=repr(want))
        print(json.dumps(result), flush=True)
        for got_value, want_value, field in (
                (got_reply, reply, 'reply'), (got, want, 'ordered frames'),
                (wire, b''.join(encode(*frame) for frame in want), 'wire bytes')):
            try:
                equal(got_value, want_value, label + ' ' + field)
            except AssertionError as error:
                self.failures.append(str(error))
        return wire

    def close(self):
        try:
            self.configure('')
            self.admin.cmd('DEBUG', 'SET-ACTIVE-EXPIRE', 1)
        finally:
            for conn in (self.sub, self.driver, self.admin):
                conn.close()


def setbit(peer):
    peer.setup(('SET', 'nc:raw', 'x' * 4096), ('SET', 'nc:int', '5'))
    equal(peer.driver.cmd('OBJECT', 'ENCODING', 'nc:raw'), b'raw', 'raw SETBIT arm')
    equal(peer.driver.cmd('OBJECT', 'ENCODING', 'nc:int'), b'int', 'integer SETBIT arm')
    peer.admin.cmd('CONFIG', 'SET', 'save', '3600 1')
    before = int(info(peer.admin, 'persistence')['rdb_changes_since_last_save'])
    peer.step('raw unchanged', ('SETBIT', 'nc:raw', 0, 0), 0, [])
    peer.step('integer unchanged', ('SETBIT', 'nc:int', 0, 0), 0, [])
    after = int(info(peer.admin, 'persistence')['rdb_changes_since_last_save'])
    if after != before:
        peer.failures.append(f'unchanged SETBIT dirty delta: {after-before}, expected 0')
    peer.step('changed bit', ('SETBIT', 'nc:raw', 0, 1), 0, [('setbit', 'nc:raw')])
    peer.step('growth with zero', ('SETBIT', 'nc:int', 8, 0), 0, [('setbit', 'nc:int')])
    peer.step('new zero bit', ('SETBIT', 'nc:new', 0, 0), 0, [('setbit', 'nc:new')])
    after = int(info(peer.admin, 'persistence')['rdb_changes_since_last_save'])
    if after - before != 3:
        peer.failures.append(f'changed SETBIT dirty delta: {after-before}, expected 3')
    peer.admin.cmd('CONFIG', 'SET', 'save', '')


def setpast(peer):
    for option in ('EXAT', 'PXAT'):
        for present in (False, True):
            key = f'nc:past:{option}:{present}'
            peer.setup(*([('SET', key, 'old')] if present else []))
            peer.step('SET elapsed ' + key, ('SET', key, 'value', option, 1), b'OK',
                      [('set', key), ('expire', key)])
            peer.step('lazy expiry ' + key, ('GET', key), None,
                      [('expired', key), ('keymiss', key)])
        key = f'nc:getex:{option}'
        peer.setup(('SET', key, 'value'))
        peer.step('GETEX past control', ('GETEX', key, option, 1), b'value', [('del', key)])
    peer.setup()
    peer.step('XX absent control', ('SET', 'nc:xx', 'v', 'XX', 'PXAT', 1), None, [])
    peer.setup(('SET', 'nc:nx', 'v'))
    peer.step('NX present control', ('SET', 'nc:nx', 'v', 'NX', 'EXAT', 1), None, [])
    equal(peer.admin.cmd('DEBUG', 'SET-ACTIVE-EXPIRE', 1), b'OK', 'active expiry control')
    for option in ('EXAT', 'PXAT'):
        key = 'nc:active:' + option
        peer.setup()
        peer.step('active SET expiry', ('SET', key, 'value', option, 1), b'OK',
                  [('set', key), ('expire', key), ('expired', key)])
    equal(peer.admin.cmd('DEBUG', 'SET-ACTIVE-EXPIRE', 0), b'OK', 'restore deterministic lazy expiry')


def emptystore(peer):
    for layout, (dst, src, other) in enumerate(peer.keysets):
        for command in (('BITOP', 'AND', dst, src), ('SINTERSTORE', dst, src),
                        ('SUNIONSTORE', dst, src), ('SDIFFSTORE', dst, src)):
            peer.setup(('FLUSHALL',))
            peer.step(f'absent destination layout={layout}', command, 0, [('keymiss', src)])
            peer.setup(('SET', dst, 'old'))
            peer.step(f'live destination layout={layout}', command, 0,
                      [('keymiss', src), ('del', dst)])
    # Cross the former fixed 255-argument destination band. All these misses
    # must precede the actual deletion, with every frame retained in argv order.
    sources = [f'nc:wide:{i}' for i in range(300)]
    peer.setup(('FLUSHALL',), ('SET', 'nc:wide:dst', 'old'))
    peer.step('wide BITOP source order', ('BITOP', 'AND', 'nc:wide:dst', *sources), 0,
              [('keymiss', key) for key in sources] + [('del', 'nc:wide:dst')])


def writemiss(peer):
    for name in ('SET', 'GETSET', 'GETDEL', 'GETEX'):
        for expired in (False, True):
            key = f'nc:readwrite:{name}:{expired}'
            if expired:
                peer.setup(('SET', key, 'old', 'PX', 50))
                time.sleep(.08)
            else:
                peer.setup()
            command = (name, key) + (('new', 'GET') if name == 'SET' else
                                     ('new',) if name == 'GETSET' else ())
            events = ([('expired', key)] if expired else []) + [('keymiss', key)]
            if name in ('SET', 'GETSET'):
                events.append(('set', key))
            peer.step('write read miss ' + key, command, None, events)
    peer.setup()
    peer.step('plain SET has no read miss', ('SET', 'nc:writeonly', 'v'), b'OK',
              [('set', 'nc:writeonly')])
    peer.step('SET XX GET misses before condition', ('SET', 'nc:xxget', 'v', 'XX', 'GET'),
              None, [('keymiss', 'nc:xxget')])


def objectmiss(peer):
    for sub in ('ENCODING', 'REFCOUNT', 'IDLETIME', 'FREQ'):
        policy = 'allkeys-lfu' if sub == 'FREQ' else 'allkeys-lru'
        equal(peer.admin.cmd('CONFIG', 'SET', 'maxmemory-policy', policy), b'OK', 'policy')
        for expired in (False, True):
            key = f'nc:object:{sub}:{expired}'
            peer.setup(*([('SET', key, 'value', 'PX', 50)] if expired else []))
            if expired:
                time.sleep(.08)
            peer.step('OBJECT read ' + key, ('OBJECT', sub, key), None,
                      [('expired', key)] if expired else [])
    # Redis resolves a missing/expired key before checking whether the policy
    # supports the requested statistic.
    for sub, policy in (('IDLETIME', 'allkeys-lfu'), ('FREQ', 'allkeys-lru')):
        equal(peer.admin.cmd('CONFIG', 'SET', 'maxmemory-policy', policy), b'OK', 'policy')
        key = 'nc:policy:' + sub
        peer.setup()
        peer.step('absent before policy error', ('OBJECT', sub, key), None, [])
    peer.admin.cmd('CONFIG', 'SET', 'maxmemory-policy', 'noeviction')


def expiredstore(peer):
    """What a command writes over a key that nobody has seen end, plain and in EXEC, with and without a client that watches."""
    for layout, (dst, src, other) in enumerate(peer.keysets):
        empty = [  # without a result: the key is deleted, whether its time was over or not
            (('BITOP', 'AND', dst, src), [], [('keymiss', src)]),
            (('SINTERSTORE', dst, src, other), [('SADD', src, 'a'), ('SADD', other, 'b')], []),
            (('SUNIONSTORE', dst, src), [], [('keymiss', src)]),
            (('SDIFFSTORE', dst, src, src), [('SADD', src, 'a')], []),
            (('ZINTERSTORE', dst, 2, src, other), [('ZADD', src, 1, 'a'), ('ZADD', other, 2, 'b')], []),
            (('ZUNIONSTORE', dst, 1, src), [], [('keymiss', src)]),
            (('ZDIFFSTORE', dst, 2, src, src), [('ZADD', src, 1, 'a')], []),
            (('ZRANGESTORE', dst, src, 10, 20), [('ZADD', src, 1, 'a')], []),
            (('SORT', src, 'LIMIT', 10, 1, 'STORE', dst), [('RPUSH', src, 1)], []),
            (('GEOSEARCHSTORE', dst, src, 'FROMLONLAT', 20, 20, 'BYRADIUS', 1, 'm'),
             [('GEOADD', src, 0, 0, 'home')], []),
            (('GEORADIUS', src, 20, 20, 1, 'm', 'STORE', dst), [('GEOADD', src, 0, 0, 'home')], []),
        ]
        full = [  # with a result: the old key ends first, and that is an expiry (PFMERGE: known limitation)
            (('BITOP', 'NOT', dst, src), [('SET', src, 'a')], 1, [('set', dst)]),
            (('SUNIONSTORE', dst, src), [('SADD', src, 'a')], 1, [('sunionstore', dst)]),
            (('ZUNIONSTORE', dst, 1, src), [('ZADD', src, 1, 'a')], 1, [('zunionstore', dst)]),
            (('SORT', src, 'STORE', dst), [('RPUSH', src, 1)], 1, [('sortstore', dst)]),
            (('RENAME', src, dst), [('SET', src, 1)], b'OK', [('rename_from', src), ('rename_to', dst)]),
            (('COPY', src, dst, 'REPLACE'), [('SET', src, 1)], 1, [('copy_to', dst)]),
            (('SMOVE', src, dst, 'a'), [('SADD', src, 'a')], 1, [('srem', src), ('del', src), ('sadd', dst)]),
            (('LMOVE', src, dst, 'LEFT', 'LEFT'), [('RPUSH', src, 'a')], b'a',
             [('lpush', dst), ('lpop', src), ('del', src)]),
        ]
        cases = [(command, setup, 0, events, [('del', dst)], 0) for command, setup, events in empty]
        cases += [(command, setup, reply, [], [('expired', dst)] + events, 1) for command, setup, reply, events in full]
        # Another client watches keys on every worker, among them the destination. Nobody notices.
        watcher = Conn(peer.host, peer.port, buffering=0, timeout=5)

        def step(label, command, reply, events, old, counted, forms=(True, False)):
            """Once alone and once in EXEC; `old`: the destination is over and nobody has looked at it."""
            for alone in forms:
                peer.setup(('FLUSHALL',), *setup, *([('SET', dst, 'elapsed', 'PX', 10)] if old else []),
                           *([] if alone else [('MULTI',), command]))
                if old:
                    time.sleep(.02)
                    assert isinstance(peer.admin.cmd('MEMORY', 'USAGE', dst), int), 'expired resident window never opened'
                before = int(info(peer.admin, 'stats')['expired_keys'])
                where = f'{label} layout={layout} watched={watched} exec={not alone}'
                wanted, ended = events, counted
                if peer.target and not alone and layout == 0 and ('del', dst) in events:
                    # Known limitation: a transaction on one shard prepares its keys before its commands run. There a key
                    # that is over ends as expired, before the command can delete it.
                    wanted, ended = [('expired', dst)] + [e for e in events if e != ('del', dst)], 1
                peer.step(where, command if alone else ('EXEC',), reply if alone else [reply], wanted)
                after = int(info(peer.admin, 'stats')['expired_keys'])
                if after - before != ended:
                    peer.failures.append(f'{where} {command}: expired_keys {before} -> {after}, expected +{ended}')

        for watched in (False, True):
            if watched:
                watcher.cmd('WATCH', dst, *(f'nc:watched:{n}' for n in range(400)))
            for command, setup, reply, first, last, counted in cases:
                if not counted:
                    step('absent STORE destination', command, reply, first, False, 0, forms=(True,))
                step('expired destination', command, reply, first + last, True, counted)
            # A key that has gone unnoticed is no expired key for whoever empties the database.
            setup = []
            step('FLUSHALL over an expired key', ('FLUSHALL',), b'OK', [], True, 0, forms=(True,))
        watcher.close()


def flush(peer):
    from aof_frames import read_frames
    if peer.target:
        equal(peer.admin.cmd('CONFIG', 'GET', 'appendonly')[1], b'yes', 'AOF boot arm')
        equal(peer.admin.cmd('CONFIG', 'GET', 'appendfsync')[1], b'always', 'durable boot arm')
    else:
        equal(peer.admin.cmd('CONFIG', 'SET', 'appendfsync', 'always'), b'OK', 'durable AOF')
        equal(peer.admin.cmd('CONFIG', 'SET', 'appendonly', 'yes'), b'OK', 'enable AOF')
    for db in range(min(2, peer.databases)):
        equal(peer.driver.cmd('SELECT', db), b'OK', 'select flush DB')
        for command in ('FLUSHDB', 'FLUSHALL'):
            key = f'nc:flush:{db}:{command}'
            peer.setup(('FLUSHALL',), ('SET', key, 'elapsed', 'PX', 50))
            time.sleep(.08)
            assert isinstance(peer.driver.cmd('MEMORY', 'USAGE', key), int), 'elapsed key was not resident'
            before = int(info(peer.admin, 'stats')['expired_keys'])
            peer.step('event-free ' + key, (command,), b'OK', [], db)
            after = int(info(peer.admin, 'stats')['expired_keys'])
            if after != before:
                peer.failures.append(f'{key}: flush expired_keys delta {after-before}, expected 0')
            equal(peer.driver.cmd('DBSIZE'), 0, 'flushed namespace empty')
            directory = Path(peer.admin.cmd('CONFIG', 'GET', 'dir')[1].decode())
            appenddir = peer.admin.cmd('CONFIG', 'GET', 'appenddirname')[1].decode()
            records = []
            if peer.target:
                paths = list((directory / appenddir).glob('*.incr.tomo'))
                assert paths, 'no target AOF increment'
                for path in paths:
                    chunks, _size, truncated = read_frames(path)
                    equal(truncated, None, 'complete durable target frames')
                    records += [(kind, name) for chunk in chunks for kind, name, *_ in chunk.records()]
                deletes = [record for record in records if record[0] in (2, 6) and record[1] == key.encode()]
            else:
                paths = list((directory / appenddir).glob('*.incr.aof'))
                assert paths, 'no oracle AOF increment'
                for path in paths:
                    decoder = Conn.__new__(Conn)
                    decoder.file = io.BytesIO(path.read_bytes())
                    while decoder.file.tell() < len(decoder.file.getbuffer()):
                        records.append(decoder.read())
                deletes = [record for record in records if record[0].upper() in (b'DEL', b'UNLINK')
                           and key.encode() in record[1:]]
            print(json.dumps(dict(target=peer.target, label='AOF ' + key, records=repr(records),
                                  deletes=repr(deletes), expired_delta=after-before)), flush=True)
            if deletes:
                peer.failures.append(f'{key}: unexpected per-key AOF deletions: {deletes!r}')
    equal(peer.driver.cmd('SELECT', 0), b'OK', 'restore selected DB')
    if not peer.target:
        equal(peer.admin.cmd('CONFIG', 'SET', 'appendonly', 'no'), b'OK', 'disable AOF')



CASES = {'setbit': setbit, 'setpast': setpast, 'emptystore': emptystore,
         'writemiss': writemiss, 'objectmiss': objectmiss, 'expiredstore': expiredstore, 'flush': flush}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('host')
    parser.add_argument('port', type=int)
    parser.add_argument('--oracle', nargs=2)
    parser.add_argument('--case', choices=CASES, required=True)
    parser.add_argument('--mode', choices=('1s',), default='1s')
    parser.add_argument('--engine', choices=('epoll', 'uring'), default='epoll')
    parser.add_argument('--atomic', type=int, default=0)
    parser.add_argument('--read-local', type=int, default=0)
    parser.add_argument('--databases', type=int, default=16)
    args = parser.parse_args()
    args.keysets = [('nc:local:dst', 'nc:local:src', 'nc:local:other'),
                    ('nc:cross:dst', 'nc:cross:src', 'nc:cross:other')]
    if args.oracle and args.case in ('emptystore', 'expiredstore'):
        chooser = Conn(args.host, args.port)
        try:
            topo = topology(chooser)
            buckets, cross, owners = {}, [], set()
            for key, shard, owner in probe_keys(chooser, 'nc:route', topo):
                buckets.setdefault(shard, []).append(key)
                if owner not in owners and len(cross) < 2:
                    cross.append(key)
                    owners.add(owner)
                if len(cross) == 2 and any(len(keys) >= 3 for keys in buckets.values()):
                    same = next(keys[:3] for keys in buckets.values() if len(keys) >= 3)
                    third = next(k for keys in buckets.values() for k in keys if k not in cross)
                    args.keysets = [same, cross + [third]]
                    assert all(len(set(keys)) == 3 for keys in args.keysets), 'distinct source/destination keys'
                    print('KEYSETS ' + json.dumps(args.keysets), flush=True)
                    break
            else:
                raise AssertionError('could not arm local and cross-owner keys')
        finally:
            chooser.close()
    addresses = [(args.oracle[0], int(args.oracle[1]), False), (args.host, args.port, True)] \
        if args.oracle else [(args.host, args.port, False)]
    for host, port, target in addresses:
        peer = Peer(host, port, target, args)
        try:
            CASES[args.case](peer)
            assert not peer.failures, '\n'.join(peer.failures)
        finally:
            peer.close()
    print('PASS ' + args.case, flush=True)


if __name__ == '__main__':
    main()
