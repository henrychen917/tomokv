#!/usr/bin/env python3
"""Black-box RESP2 invariant tester. Never starts a server. See docs/chaos.md."""
import argparse
import collections
import hashlib
import json
import math
import multiprocessing as mp
import os
from pathlib import Path
import queue
import random
import signal
import socket
import sys
import tempfile
import time
import traceback

from _chaos11_core import (Broken, Error, StringModel, Violation, Wire, bank_judge,
                           compact, counter_judge, encode, exec_reply, signature,
                           session_db, string_command, tagged_value, transaction)
from _chaos11_extra import (expire_finish, expire_inject, expire_operation, move_audit,
                            move_initialize, move_keys, move_operation, move_recover)
from _chaos11_faults import fault_process
from _chaos11_streams import (blocking_audit, blocking_operation, pubsub_finish,
                              pubsub_operation, streams_inject)

SCENARIOS = ('bank-exec', 'bank-script', 'bank-watch', 'counter', 'order', 'move', 'expire-mix',
             'pubsub-order', 'blocking')
FAULTS = ('kill', 'drop', 'partial', 'bigpipe', 'pause', 'persist', 'slowcmd')
INJECTIONS = {
    'bank-leak': ('bank-exec', 'bank-sum'),
    'bank-nonatomic': ('bank-exec', 'bank-sum'),
    'script-leak': ('bank-script', 'bank-sum'),
    'watch-leak': ('bank-watch', 'bank-sum'),
    'counter-hidden': ('counter', 'counter-bound'),
    'order-swap': ('order', 'order'),
    'order-foreign': ('order', 'order'),
    'hang': ('order', 'hang'),
    'move-dup': ('move', 'move-token'),
    'move-loss': ('move', 'move-token'),
    'expire-early': ('expire-mix', 'expire-early'),
    'expire-late': ('expire-mix', 'expire-late'),
    'pubsub-gap': ('pubsub-order', 'pubsub-order'),
    'pubsub-dup': ('pubsub-order', 'pubsub-order'),
    'blocking-dup': ('blocking', 'blocking-token'),
    'blocking-loss': ('blocking', 'blocking-token'),
}
BALANCE = 1000000
TRANSFER = "local n=tonumber(ARGV[1]); redis.call('DECRBY',KEYS[1],n); redis.call('INCRBY',KEYS[2],n); return 1"
COVERED = "if tonumber(redis.call('GET',KEYS[1]))<tonumber(ARGV[1]) then return 0 end; " + TRANSFER
READ_KEYS = "local r={}; for i,k in ipairs(KEYS) do r[i]=redis.call('GET',k) or false end; return r"


def keyset(o, scenario, tail=''):
    if scenario.startswith('bank-') and o.shared_accounts:
        scenario = 'bank-shared'
    return [(o.prefix + scenario + ':' + tail + str(i)).encode() for i in range(o.keys)]


def audit_values(wire, keys, mode):
    if mode == 'exec':
        return exec_reply(wire, wire.call(transaction([('GET', k) for k in keys])), len(keys))
    if mode == 'script':
        return wire.call([('EVAL', READ_KEYS, len(keys), *keys)])[0]
    return wire.call([('MGET', *keys)])[0]


def initialize(o, control):
    if 'move' in o.scenarios:
        move_initialize(o, control)
    for db in range(o.databases):
        control.call([('SELECT', db)])
        seen = set()
        for scenario in o.scenarios:
            if scenario.startswith('bank-') or scenario == 'counter':
                keys = keyset(o, scenario)
                if keys[0] in seen:
                    continue
                seen.add(keys[0])
                value = BALANCE if scenario.startswith('bank-') else 0
                args = [a for key in keys for a in (key, value)]
                control.check(control.call([('MSET', *args)])[0], b'OK')
    control.call([('SELECT', 0)])


def clean_namespace(o, control):
    for db in range(o.databases):
        control.call([('SELECT', db)])
        # Collect before deleting, so shrinking the dictionary cannot hide a key.
        cursor, keys = b'0', []
        while True:
            reply = control.call([('SCAN', cursor, 'MATCH', o.prefix + '*', 'COUNT', 1000)])[0]
            if not isinstance(reply, list) or len(reply) != 2 or not isinstance(reply[1], list):
                control.fail('reply', '[cursor, keys]', reply)
            cursor = reply[0]
            keys.extend(reply[1])
            if cursor == b'0':
                break
        for start in range(0, len(keys), 256):
            control.call([('DEL', *keys[start:start + 256])])
    control.call([('SELECT', 0)])


class Session:
    def __init__(self, o, worker, slot, registry):
        self.o, self.worker, self.slot, self.registry = o, worker, slot, registry
        self.name = '%d.%d' % (worker, slot)
        self.db = session_db(o, worker, slot)
        self.wire = Wire(o.host, o.port, o.reply_timeout, self.name, self.db)
        self.generation = 0
        self.sequence = 0
        self.last = {}
        self.ack, self.unknown = collections.Counter(), collections.Counter()
        self.orphans = []
        self.reset_model()
        self.publish()

    def publish(self):
        self.registry[self.name] = self.wire.client_id

    def reset_model(self):
        n = max(4, (self.o.keys + self.o.workers * self.o.conns_per_worker - 1) //
                (self.o.workers * self.o.conns_per_worker))
        self.order_keys = [(self.o.prefix + 'order:%s:g%d:%d' % (self.name, self.generation, i)).encode()
                           for i in range(n)]
        self.model = StringModel(self.order_keys)

    def reconnect(self):
        self.wire.connect()
        self.last.clear()
        self.publish()
        if 'move' in self.o.scenarios:
            move_recover(self.o, self)

    def finish(self, stats):
        w = self.wire
        if 'pubsub-order' in self.o.scenarios:
            pubsub_finish(self, stats)
        if 'expire-mix' in self.o.scenarios:
            expire_finish(self.o, self, stats)
        w.scenario = 'order'
        if 'order' in self.o.scenarios:
            candidates = self.orphans + [(self.order_keys, {signature(self.model.values)})]
            for keys, allowed in candidates:
                actual = audit_values(w, keys, 'exec')
                got = signature(dict(zip(keys, actual))) if isinstance(actual, list) and len(actual) == len(keys) else None
                if got not in allowed:
                    w.fail('order-state', sorted(allowed), actual, keys=keys,
                           explanation='Final state must be a possible executed pipeline prefix')
                stats['audits']['order'] += 1
        result = {'db': self.db, 'ack': dict(self.ack), 'unknown': dict(self.unknown)}
        if hasattr(self, 'produced'):
            result['blocking'] = {'origin': self.name, 'produced': self.produced,
                                  'delivered': self.delivered, 'unknown': dict(self.unknown_pops)}
        return result


def run_operation(o, session, scenario, rng, stats, mode=None):
    w = session.wire
    w.scenario = scenario
    keys = keyset(o, scenario)
    operation_count = 1
    before, commands, predicted = None, None, None
    amount, counter_key = 0, None
    if scenario.startswith('bank-'):
        a, b = rng.sample(keys, 2)
        amount = rng.randrange(1, 101)
    try:
        if scenario == 'bank-exec':
            replies = w.call(transaction([('DECRBY', a, amount), ('INCRBY', b, amount)]), mode=mode, rng=rng)
            result = exec_reply(w, replies, 2)
            if any(type(x) is not int for x in result):
                w.fail('reply', 'two integer balances', result)
        elif scenario == 'bank-script':
            script = rng.choice((TRANSFER, COVERED))
            sha = hashlib.sha1(script.encode()).hexdigest()
            if rng.randrange(2):
                loaded = w.call([('SCRIPT', 'LOAD', script)])[0]
                w.check(loaded, sha.encode())
                command = ('EVALSHA', sha, 2, a, b, amount)
            else:
                command = ('EVAL', script, 2, a, b, amount)
            allowed = (b'NOSCRIPT ',) if command[0] == 'EVALSHA' else ()
            reply = w.call([command], allowed=allowed, mode=mode, rng=rng)[0]
            if isinstance(reply, Error):
                w.check(w.call([('SCRIPT', 'LOAD', script)])[0], sha.encode())
                reply = w.call([('EVALSHA', sha, 2, a, b, amount)])[0]
            if type(reply) is not int or reply not in (0, 1):
                w.fail('reply', '0 or 1', reply)
        elif scenario == 'bank-watch':
            # Retrying is bounded by the run deadline, never by silently giving up an abort.
            while True:
                reply = w.call([('WATCH', a, b), ('GET', a), ('GET', b)])
                w.check(reply[0], b'OK')
                try:
                    av, bv = int(reply[1]), int(reply[2])
                except (TypeError, ValueError):
                    w.fail('bank-sum', 'integer accounts', reply)
                replies = w.call(transaction([('SET', a, av - amount), ('SET', b, bv + amount)]), mode=mode, rng=rng)
                result = exec_reply(w, replies, 2, True)
                if result is not None:
                    w.check(result, [b'OK', b'OK'])
                    break
                stats['watch_aborts'] += 1
                if time.monotonic() >= o.deadline:
                    return
        elif scenario == 'counter':
            counter_key = rng.randrange(o.keys)
            amount = rng.randrange(1, 8)
            command = ('INCR', keys[counter_key]) if amount == 1 else ('INCRBY', keys[counter_key], amount)
            reply = w.call([command], mode=mode, rng=rng)[0]
            if type(reply) is not int or reply <= session.last.get(counter_key, -1):
                w.fail('counter-order', 'strictly increasing own replies', reply,
                       previous=session.last.get(counter_key), key=keys[counter_key])
            session.last[counter_key] = reply
            session.ack[counter_key] += amount
        elif scenario == 'order':
            depth = rng.choice((1, 1, 2, 8, 16, 32, 64, 1024))
            if mode == 'bigpipe':
                depth = rng.randrange(1000, 10001)
            before = dict(session.model.values)
            commands, predicted = [], []
            for _ in range(depth):
                session.sequence += 1
                cmd = string_command(rng, session.order_keys, session.name, session.sequence, depth > 64)
                commands.append(cmd)
                predicted.append(session.model.apply(cmd))
            operation_count = depth
            # INCR of a private non-integer is intentionally modeled, including exact error text.
            w.call(commands, mode=mode, rng=rng, expected=predicted,
                   allowed=(b'ERR value is not an integer or out of range', b'ERR increment or decrement would overflow'))
        elif scenario == 'move':
            move_operation(o, session, rng, mode)
        elif scenario == 'expire-mix':
            expire_operation(o, session, rng, stats, mode)
        elif scenario == 'pubsub-order':
            operation_count = pubsub_operation(o, session, rng, stats, mode)
        elif scenario == 'blocking':
            blocking_operation(o, session, rng, stats, mode)
        else:
            raise ValueError('scenario not implemented: ' + scenario)
        stats['operations'][scenario] += operation_count
    except Broken:
        unknown_ops = max(0, operation_count - len(w.observed)) if scenario == 'order' else 1
        if scenario == 'pubsub-order':
            unknown_ops = 0  # Only the unrelated fault guard PING can be broken here.
        if scenario == 'counter' and counter_key is not None:
            if w.observed:
                reply = w.observed[0]
                if type(reply) is not int or reply <= session.last.get(counter_key, -1):
                    w.fail('counter-order', 'strictly increasing own replies', reply)
                session.last[counter_key] = reply
                session.ack[counter_key] += amount
                stats['operations'][scenario] += 1
                unknown_ops = 0
            elif w.sent >= len(encode(w.commands[0])):
                session.unknown[counter_key] += amount
            else:
                unknown_ops = 0  # An incomplete RESP frame cannot increment anything.
        stats['unknown_outcomes'][scenario] += unknown_ops
        if scenario == 'order' and commands is not None:
            # Known replies still must be correct, even if the connection died later.
            for i, got in enumerate(w.observed):
                w.check(got, predicted[i], 'order', index=i, command=compact(commands[i]))
            stats['operations'][scenario] += len(w.observed)
            model = StringModel(session.order_keys)
            model.values = before
            allowed = set()
            byte_end = 0
            if not w.observed:
                allowed.add(signature(model.values))
            for i, command in enumerate(commands):
                byte_end += len(encode(command))
                if byte_end > w.sent:
                    break
                model.apply(command)
                if i + 1 >= len(w.observed):
                    allowed.add(signature(model.values))
            session.orphans.append((session.order_keys, allowed))
            session.generation += 1
            session.reset_model()
        raise


def new_stats():
    return {'operations': collections.Counter(), 'audits': collections.Counter(),
            'unknown_outcomes': collections.Counter(), 'faults': collections.Counter(),
            'watch_aborts': 0}


def worker(o, index, registry, killmarks, jobs, events, stop, faults_finished):
    rng = random.Random((o.seed << 32) ^ index ^ 0xC11)
    sessions, stats, ledger = [], new_stats(), []
    try:
        sessions = [Session(o, index, slot, registry) for slot in range(o.conns_per_worker)]
        events.put(('ready', index))
        turn = index
        while not stop.is_set() and time.monotonic() < o.deadline:
            session = sessions[turn % len(sessions)]
            scenario = o.scenarios[(turn // len(sessions)) % len(o.scenarios)]
            mode = None
            try:
                target, mode = jobs.get_nowait()
                session = sessions[target]
                if mode == 'bigpipe' and 'order' in o.scenarios:
                    scenario = 'order'
            except queue.Empty:
                pass
            try:
                if mode == 'bigpipe' and scenario != 'order':
                    # Standalone scenario self-tests still exercise a real shard pipeline.
                    count = rng.randrange(500, 5001)
                    key = (o.prefix + 'fault:pipe:' + session.name).encode()
                    cmds, wants = [], []
                    for n in range(count):
                        value = tagged_value(session.name, n, 44)
                        cmds += [('SET', key, value), ('GET', key)]
                        wants += [b'OK', value]
                    session.wire.call(cmds, mode='bigpipe', rng=rng, expected=wants)
                    stats['faults']['bigpipe'] += 1
                    mode = None
                run_operation(o, session, scenario, rng, stats, mode)
                if mode:
                    stats['faults'][mode] += 1
            except Broken as exc:
                expected = mode == 'drop' or session.wire.client_id in killmarks
                if mode == 'drop':
                    stats['faults']['drop'] += 1
                if session.wire.client_id in killmarks:
                    killmarks.pop(session.wire.client_id, None)
                if not expected:
                    session.wire.fail('connection-loss', 'live connection or scheduled fault', str(exc))
                session.reconnect()
            turn += 1
        if not stop.is_set():
            if not faults_finished.wait(o.reply_timeout + 5):
                raise RuntimeError('fault process failed to finish before final audits')
            for session in sessions:
                if session.wire.client_id in killmarks:
                    killmarks.pop(session.wire.client_id, None)
                    session.reconnect()
                ledger.append(session.finish(stats))
    except Violation as exc:
        events.put(('violation', exc.witness))
        stop.set()
    except Exception:
        events.put(('tool_error', traceback.format_exc()))
        stop.set()
    finally:
        for session in sessions:
            session.wire.close()
            for attribute in ('publisher', 'subscriber'):
                if hasattr(session, attribute):
                    getattr(session, attribute).close()
            registry.pop(session.name, None)
        events.put(('worker_done', {'index': index, 'stats': stats, 'ledger': ledger}))


def audit_banks(o, control, stats):
    if 'move' in o.scenarios:
        move_audit(o, control, stats)
    for db in range(o.databases):
        control.db = db
        control.call([('SELECT', db)])
        for scenario in o.scenarios:
            if not scenario.startswith('bank-'):
                continue
            control.scenario = scenario
            values = audit_values(control, keyset(o, scenario), o.audit)
            stats['audits'][scenario] += 1
            if not bank_judge(values, o.keys, BALANCE):
                control.fail('bank-sum', {'sum': o.keys * BALANCE, 'accounts': o.keys}, values)


def audit_counters(o, control, ledgers, stats):
    if 'counter' not in o.scenarios:
        return
    for db in range(o.databases):
        control.db = db
        control.call([('SELECT', db)])
        control.scenario = 'counter'
        ack, unknown = collections.Counter(), collections.Counter()
        for ledger in ledgers:
            if ledger['db'] == db:
                ack.update(ledger['ack'])
                unknown.update(ledger['unknown'])
        values = audit_values(control, keyset(o, 'counter'), 'exec')
        for i, value in enumerate(values):
            try:
                value = int(value)
            except (TypeError, ValueError):
                value = None
            if not counter_judge(value, ack[i], unknown[i]):
                control.fail('counter-bound', {'minimum': ack[i], 'maximum': ack[i] + unknown[i]},
                             value, key=keyset(o, 'counter')[i])
        stats['audits']['counter'] += 1


def inject(o, control, stats):
    name = o.inject
    if not name:
        return
    scenario, _ = INJECTIONS[name]
    control.scenario, control.db = scenario, 0
    control.call([('SELECT', 0)])
    keys = keyset(o, scenario)
    if name in ('bank-leak', 'script-leak', 'watch-leak', 'bank-nonatomic'):
        if name == 'script-leak':
            control.call([('EVAL', "return redis.call('DECRBY',KEYS[1],1)", 1, keys[0])])
        elif name == 'watch-leak':
            control.call([('WATCH', keys[0])])
            control.call(transaction([('DECRBY', keys[0], 1)]))
        else:
            control.call([('DECRBY', keys[0], 1)])
        try:
            audit_banks(o, control, stats)
        finally:
            if name == 'bank-nonatomic':
                # Restore only AFTER the auditor has returned/raised: a certain open window.
                control.call([('INCRBY', keys[1], 1)])
    elif name == 'counter-hidden':
        control.call([('DECR', keys[0])])
        audit_counters(o, control, [], stats)
    elif name in ('order-swap', 'order-foreign'):
        commands = [('ECHO', b'c=inject;seq=1'), ('ECHO', b'c=inject;seq=2')]
        transform = (lambda r: r[::-1]) if name == 'order-swap' else (lambda r: [b'c=FOREIGN;seq=1', r[1]])
        control.call(commands, expected=[c[1] for c in commands], transform=transform)
    elif name == 'hang':
        control.call([('PING',)], mode='hang')
    elif name in ('move-dup', 'move-loss'):
        command = ('RPUSH', move_keys(o, 'list')[0], 'L:0') if name == 'move-dup' else ('LPOP', move_keys(o, 'list')[0])
        control.call([command])
        move_audit(o, control, stats)
    elif name.startswith('expire-'):
        expire_inject(o, control, name, stats)
    elif name.startswith(('pubsub-', 'blocking-')):
        streams_inject(o, control, name, stats)


def diagnostics(control):
    out = {}
    for command in (('CLIENT', 'LIST'), ('INFO',)):
        key = ' '.join(command)
        try:
            control.timeout = min(control.timeout, 2)
            control.connect()
            reply = control.call([command])[0]
            out[key] = compact(reply) if len(repr(reply)) > 12000 else (reply.decode('utf8', 'replace') if isinstance(reply, bytes) else compact(reply))
        except Exception as exc:
            out[key] = {'unavailable': str(exc)}
    return out


def options(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--host', default='127.0.0.1')
    p.add_argument('--port', type=int, default=22000)
    p.add_argument('--scenario', default='all')
    p.add_argument('--seconds', type=float, default=60)
    p.add_argument('--seed', type=int, default=11)
    p.add_argument('--workers', type=int, default=4)
    p.add_argument('--conns-per-worker', type=int, default=3)
    p.add_argument('--keys', type=int, default=256)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--faults', default='')
    p.add_argument('--inject', choices=INJECTIONS)
    p.add_argument('--audit', choices=('exec', 'script', 'mget'), default='exec')
    p.add_argument('--reply-timeout', type=float, default=20)
    p.add_argument('--databases', type=int, default=1)
    p.add_argument('--shared-accounts', action='store_true')
    p.add_argument('--expire-tolerance-ms', type=float, default=100)
    o = p.parse_args(argv)
    o.scenarios = list(SCENARIOS) if o.scenario == 'all' else o.scenario.split(',')
    o.fault_names = list(FAULTS) if o.faults == 'all' else ([s for s in o.faults.split(',') if s])
    if set(o.scenarios) - set(SCENARIOS) or not o.scenarios or len(set(o.scenarios)) != len(o.scenarios):
        p.error('unknown or duplicate scenario')
    if set(o.fault_names) - set(FAULTS):
        p.error('unknown fault')
    if not 1 <= o.workers <= 64 or not 1 <= o.conns_per_worker <= 64 or o.keys < 2 or not 1 <= o.databases <= 256:
        p.error('workers/connections: 1..64; keys >= 2; databases: 1..256')
    if o.seconds <= 0 or o.reply_timeout <= 0 or o.seed < 0 or o.expire_tolerance_ms < 0 or not 1 <= o.port <= 65535:
        p.error('invalid duration, seed, tolerance or port')
    if not all(math.isfinite(x) for x in (o.seconds, o.reply_timeout, o.expire_tolerance_ms)):
        p.error('durations and tolerance must be finite')
    if o.inject and INJECTIONS[o.inject][0] not in o.scenarios:
        p.error('injection scenario must be selected')
    o.prefix = 'chaos11:%d:' % o.seed
    if o.out.exists() and (not o.out.is_dir() or any(o.out.iterdir())):
        p.error('--out must be new or empty')
    return o


def main(argv=None):
    o = options(argv)
    # multiprocessing.Manager otherwise creates its Unix listener below /tmp.
    # Keep even library-owned temporary filesystem objects inside this worktree.
    temporary = Path(__file__).resolve().parents[1] / 'build' / 'chaos11' / 'tmp'
    temporary.mkdir(parents=True, exist_ok=True)
    os.environ['TMPDIR'] = str(temporary)
    tempfile.tempdir = str(temporary)
    def interrupted(signum, frame):
        raise KeyboardInterrupt()
    signal.signal(signal.SIGTERM, interrupted)
    o.out.mkdir(parents=True, exist_ok=True)
    start = time.time()
    summary = {'schema_version': 1, 'options': {k: str(v) if isinstance(v, Path) else v for k, v in vars(o).items()},
               'seed': o.seed, 'started_at': start, 'server_info_start': None, 'server_info_end': None,
               'scenarios': {s: {'operations': 0, 'audits': 0, 'unknown_outcomes': 0} for s in o.scenarios},
               'violations_by_class': {}, 'faults_done': {}, 'faults_skipped': {}, 'tool_errors': [],
               'injection': o.inject, 'diagnostics': {}, 'completed': False}
    summary['active_databases'] = sorted({session_db(o, 0, c) for c in range(o.conns_per_worker)})
    control, manager, children, done, ledgers = None, None, [], {}, []
    stats, witnesses, exit_code = new_stats(), [], 0
    ctx = mp.get_context('spawn')
    stop, events, faults_finished = ctx.Event(), ctx.Queue(), ctx.Event()

    def event(kind, value):
        if kind == 'violation':
            witnesses.append(value)
            stop.set()
        elif kind == 'tool_error':
            summary['tool_errors'].append(value)
            stop.set()
        elif kind == 'worker_done':
            done[value['index']] = value
            ledgers.extend(value['ledger'])
        elif kind == 'fault_done':
            summary['faults_done'].update(value['counts'])
            summary['faults_skipped'].update(value['skipped'])

    try:
        try:
            control = Wire(o.host, o.port, o.reply_timeout, 'control')
        except (OSError, Broken):
            exit_code = 3
            raise RuntimeError('server unreachable at start')
        reply = control.call([('INFO',)])[0]
        summary['server_info_start'] = reply.decode('utf8', 'replace') if isinstance(reply, bytes) else compact(reply)
        for db in range(o.databases):
            reply = control.call([('SELECT', db)], allowed=(b'ERR DB index is out of range',))[0]
            if isinstance(reply, Error):
                raise RuntimeError('--databases exceeds the server database count')
            control.check(reply, b'OK')
        clean_namespace(o, control)
        initialize(o, control)
        inject(o, control, stats)
        manager = ctx.Manager()
        registry, killmarks = manager.dict(), manager.dict()
        jobs = [ctx.Queue() for _ in range(o.workers)]
        o.deadline = time.monotonic() + o.seconds
        if not o.fault_names:
            faults_finished.set()
        for i in range(o.workers):
            process = ctx.Process(target=worker, args=(o, i, registry, killmarks, jobs[i], events, stop, faults_finished))
            process.start()
            children.append(process)
        if o.fault_names:
            process = ctx.Process(target=fault_process, args=(o, registry, killmarks, jobs, events, stop, faults_finished))
            process.start()
            children.append(process)
        while len(done) < o.workers and not stop.is_set():
            try:
                while True:
                    event(*events.get_nowait())
            except queue.Empty:
                pass
            if time.monotonic() < o.deadline and not stop.is_set():
                audit_banks(o, control, stats)
            if time.monotonic() > o.deadline + o.reply_timeout * 3 + 10:
                raise RuntimeError('worker failed to finish by its shutdown deadline')
            for i, child in enumerate(children):
                if child.exitcode not in (None, 0):
                    raise RuntimeError('worker %d exited %s' % (i, child.exitcode))
            time.sleep(.05)
        stop.set()
        end_wait = time.monotonic() + o.reply_timeout + 5
        while len(done) < o.workers and time.monotonic() < end_wait:
            try:
                event(*events.get(timeout=.1))
            except queue.Empty:
                pass
        if not witnesses and not summary['tool_errors']:
            audit_banks(o, control, stats)
            audit_counters(o, control, ledgers, stats)
            if 'blocking' in o.scenarios:
                blocking_audit(o, control, ledgers, stats)
            summary['completed'] = True
    except Violation as exc:
        witnesses.append(exc.witness)
    except Broken as exc:
        try:
            control.fail('connection-loss', 'live control connection', str(exc))
        except Violation as failure:
            witnesses.append(failure.witness)
    except KeyboardInterrupt:
        summary['tool_errors'].append('run interrupted; final audits incomplete')
    except Exception:
        summary['tool_errors'].append(traceback.format_exc())
    finally:
        stop.set()
        for process in children:
            process.join(timeout=.5)
            if process.is_alive():
                process.terminate()
                process.join(timeout=2)
                if not witnesses:
                    summary['tool_errors'].append('worker required termination')
        try:
            while True:
                event(*events.get_nowait())
        except queue.Empty:
            pass
        for result in done.values():
            for field in ('operations', 'audits', 'unknown_outcomes', 'faults'):
                stats[field].update(result['stats'][field])
            stats['watch_aborts'] += result['stats']['watch_aborts']
        for scenario, record in summary['scenarios'].items():
            for field in ('operations', 'audits', 'unknown_outcomes'):
                record[field] = stats[field][scenario]
        summary['uncertainty_bounds'] = {
            'counter_acknowledged_amount': sum(sum(x['ack'].values()) for x in ledgers),
            'counter_unknown_amount': sum(sum(x['unknown'].values()) for x in ledgers),
            'blocking_unknown_pops': sum(sum(x.get('blocking', {}).get('unknown', {}).values()) for x in ledgers),
            'blocking_unknown_pushes': sum(x.get('blocking', {}).get('produced', b'').count(1) for x in ledgers),
            'ledgers_complete': len(ledgers) == o.workers * o.conns_per_worker,
        }
        if summary['completed'] and any(not s['operations'] or not s['audits'] for s in summary['scenarios'].values()):
            summary['completed'] = False
            summary['tool_errors'].append('insufficient duration: at least one scenario had zero operations or audits')
        summary['watch_aborts'] = stats['watch_aborts']
        for kind, count in stats['faults'].items():
            summary['faults_done'][kind] = summary['faults_done'].get(kind, 0) + count
        if control:
            if any(w['class'] == 'hang' for w in witnesses):
                summary['diagnostics'] = diagnostics(control)
            try:
                control.timeout = min(o.reply_timeout, 2) if witnesses else o.reply_timeout
                control.connect()
                reply = control.call([('INFO',)])[0]
                summary['server_info_end'] = reply.decode('utf8', 'replace') if isinstance(reply, bytes) else compact(reply)
            except Violation as exc:
                summary['server_info_end'] = {'unavailable': str(exc)}
                if not witnesses:
                    witnesses.append(exc.witness)
                    if exc.witness['class'] == 'hang':
                        summary['diagnostics'] = diagnostics(control)
            except Broken as exc:
                summary['server_info_end'] = {'unavailable': str(exc)}
                if not witnesses:
                    try:
                        control.fail('connection-loss', 'final INFO reply', str(exc))
                    except Violation as failure:
                        witnesses.append(failure.witness)
            except Exception as exc:
                summary['server_info_end'] = {'unavailable': str(exc)}
            control.close()
        if manager:
            manager.shutdown()
        summary['violations_by_class'] = dict(collections.Counter(w['class'] for w in witnesses))
        if witnesses:
            exit_code = 1
        elif summary['tool_errors'] and exit_code != 3:
            exit_code = 2
        summary['exit_code'], summary['ended_at'] = exit_code, time.time()
        (o.out / 'summary.json').write_text(json.dumps(summary, indent=2, sort_keys=True) + '\n')
        (o.out / 'violations.jsonl').write_text(''.join(json.dumps(w, sort_keys=True) + '\n' for w in witnesses))
        print(json.dumps({'out': str(o.out), 'exit_code': exit_code, 'scenarios': summary['scenarios'],
                          'violations': summary['violations_by_class'], 'tool_errors': summary['tool_errors']}), flush=True)
    return exit_code


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (Exception, KeyboardInterrupt):
        # Failures before output initialization (e.g. an unwritable --out) are
        # tool errors too. argparse's intentional SystemExit is left untouched.
        traceback.print_exc()
        sys.exit(2)
