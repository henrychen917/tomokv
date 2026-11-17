#!/usr/bin/env python3
"""frontrun11: the split-mode "Lua RUN on the connection's IO thread" hand-off (1.1 frontlua).

In split mode (--thread-mode 2s) a claim-first multi-shard script hands its Lua RUN to the IO
thread that admitted it. Each case below boots its own servers on --cores/--port, requires a clean
exit (rc 0, no forced kill) and fails on any unopened window. No rates are measured.

f1   Every snapshot start (SAVE, BGSAVE, BGREWRITEAOF, the save schedule, DEBUG RELOAD and
     SHUTDOWN SAVE) issued on the IO thread that owes a claim-first script its RUN must return.
     Schedule: activation A (another IO thread) is held claimed and run but not applied
     (DEBUG SCRIPT-APPLY-DEFER); activation B, admitted on the snapshot's IO thread X, waits on A's
     claims (atomic_txn_place_waits) and has not run (script_run_attempts +1 = A only). The
     trigger is then issued on X. BGREWRITEAOF runs without and with --appendonly yes. The save
     schedule (--save "1 1") fires on the elected first IO thread, so B is placed there; its first
     save is let through before A and B start, and one unrelated write then makes it due.
     Required: the trigger answers within --stall, A answers [1,1], B [2,2], the data is [2,2]
     (after DEBUG RELOAD and after a restart from the SHUTDOWN SAVE file too). Fused legs run the
     same schedule (owner RUN; control). The Redis 7.4 oracle answers every trigger with the same
     reply. A stuck leg is stopped with SIGTERM and its exit is recorded (F2 after F1).
f2   SIGTERM while a front-RUN node is queued in an IO thread's retry inbox must exit cleanly.
     Schedule (no save configured): A held at APPLY on IO Y; B admitted on IO X waits on A's
     claims; a third claim-first script L on X, on disjoint keys, runs a long Lua body on X; A's
     hold expires while L runs, so B's PLACE completes and hands B's RUN to X while X is still
     inside L. SIGTERM then stops L (the stop flag kills a running body) and X leaves its loop with
     B's node still queued. Required: rc 0 within --stall. A second part repeats a short
     claim-first storm followed by SIGTERM (--storms times per leg) and requires rc 0 every time.
a4   With --appendonly yes --appendfsync always, a claim-first script whose RUN ends without a
     write (conditional write not taken; an error reply before any write) must still answer, and
     a pipelined PING behind it too. A writing script is the control. Fused legs and an everysec
     split leg are controls; the Redis 7.4 oracle gives the reply text.
l3   Diagnostic only, not a gate row (passes unless a boot fails): reply latency of claim-first
     scripts whose RUN is handed to an IO thread (idle, paced 2 ms, contended on one key pair from
     two IO threads, twelve connections with random think time) and the number of replies at or
     above 10 and 40 ms (a lost conditional wake sleeps out the 50 ms park timeout).
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import threading
import time
import traceback

from _lib import note_port_owner, wait_port_bindable, Conn, RespError, wait_ready

WRITE = "return {redis.call('INCR',KEYS[1]),redis.call('INCR',KEYS[2])}"
NOWRITE = "if redis.call('GET',KEYS[1]) == 'go' then redis.call('SET',KEYS[2],'x') end return 1"
ERRREPLY = "return redis.error_reply('no')"
# A body that runs about `ARGV[1]` milliseconds on the executing thread, then writes both keys.
LONG = ("local t0 = redis.call('TIME') local s0 = t0[1] * 1000 + math.floor(t0[2] / 1000) "
        "repeat local t = redis.call('TIME') "
        "until t[1] * 1000 + math.floor(t[2] / 1000) - s0 >= tonumber(ARGV[1]) "
        "redis.call('INCR',KEYS[1]) redis.call('INCR',KEYS[2]) return 1")
TRIGGERS = ('save', 'bgsave', 'bgrewriteaof', 'bgrewriteaof-aof', 'cron', 'debug-reload',
            'shutdown-save')


class Stall(AssertionError):
    pass


def stats(c, section='stats'):
    out = {}
    for line in c.must('INFO', section).decode(errors='replace').splitlines():
        key, _, value = line.partition(':')
        if value.lstrip('-').isdigit():
            out[key] = int(value)
    return out


def persistence(c):
    return dict(line.split(':', 1) for line in c.must('INFO', 'persistence').decode().splitlines()
                if ':' in line)


def wait(predicate, message, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(.005)
    raise AssertionError(message)


def integers(reply):
    if not isinstance(reply, list):
        raise AssertionError(('expected an array reply', reply))
    return [int(v) for v in reply]


class Boot:
    """One owned server lifetime. stop() requires a clean exit without a forced kill."""

    def __init__(self, args, directory, mode, engine, atomic, oracle, extra=(), name='server',
                 binary=None, ratio=None, save=''):
        self.oracle = oracle
        self.port = args.port + int(oracle)
        self.directory = directory
        binary = Path(args.oracle if oracle else (binary or args.binary)).resolve()
        flags = ['--bind', '127.0.0.1', '--port', str(self.port), '--dir', str(directory.resolve()),
                 '--save', save, '--enable-debug-command', 'yes', *extra]
        if not oracle:
            flags += ['--shards', '16', '--thread-mode', mode, '--net-io', engine,
                      '--atomic', str(atomic), '--read-local', '0',
                      '--key-lb', '0', '--client-lb', '0', '--flip-auto', '0']
            if mode == '2s':
                flags += ['--ratio', ratio or '6:2']
        self.argv = ['taskset', '-c', args.cores, str(binary), *flags]
        directory.mkdir(parents=True, exist_ok=True)
        self.log = directory / f'{name}.log'
        (directory / f'{name}.argv.json').write_text(json.dumps(self.argv) + '\n')
        self.name = name
        self.label = f'{directory.name}/{name}'
        wait_port_bindable(self.port)
        with self.log.open('w') as log:
            self.proc = subprocess.Popen(self.argv, stdout=log, stderr=subprocess.STDOUT,
                                         env=dict(os.environ, LC_ALL='C'))
        try:
            self.c = wait_ready('127.0.0.1', self.port, process=self.proc, timeout=60)
        except Exception:
            self.kill()
            raise
        self.c.sock.settimeout(args.stall)
        self.exit = None

    def kill(self):
        if self.proc.poll() is None:
            self.proc.kill()
        self.proc.wait()
        note_port_owner(self.port, self.label)

    def wait_exit(self, timeout):
        forced = False
        try:
            self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            forced = True
            self.kill()
        self.exit = dict(rc=self.proc.returncode, forced=forced)
        note_port_owner(self.port, self.label)
        (self.directory / f'{self.name}.exit.json').write_text(json.dumps(self.exit) + '\n')
        return self.exit

    def terminate(self, timeout):
        if self.c:
            with contextlib.suppress(Exception):
                self.c.close()
            self.c = None
        if self.exit is None:
            if self.proc.poll() is None:
                self.proc.terminate()
            self.wait_exit(timeout)
        return self.exit

    def stop(self, timeout=10):
        exit_status = self.terminate(timeout)
        assert exit_status == dict(rc=0, forced=False), ('server did not exit cleanly', self.name,
                                                         exit_status, tail(self.log))

    def __enter__(self):
        return self

    def __exit__(self, kind, value, tb):
        try:
            self.stop()
        except AssertionError:
            if kind is None:
                raise


def tail(path, lines=6):
    try:
        text = Path(path).read_text(errors='replace').splitlines()
    except OSError:
        return []
    return [line[:200] for line in text if not line.startswith('shutdown_report')][-lines:]


def placement(c, key):
    shard, owner = c.must('DEBUG', 'SHARDS', key)[0][:2]
    return int(shard), int(owner)


def keys_for(c, prefix, oracle, count=2):
    """`count` keys on pairwise different owners (or plain names on the oracle)."""
    if oracle:
        return [f'{prefix}:{i}' for i in range(count)]
    chosen, owners = [], []
    for i in range(4000):
        key = f'{prefix}:{i}'
        where = placement(c, key)
        if all(where[1] != o[1] for o in owners):
            chosen.append(key)
            owners.append(where)
            if len(chosen) == count:
                return chosen
    raise AssertionError('not enough distinct owners')


def io_thread(conn):
    return int(conn.must('DEBUG', 'IO-THREAD'))


def connect(port, stall, io=None, avoid=(), tries=128):
    """A connection, on IO thread `io` when given, else on one outside `avoid`."""
    spare = []
    try:
        for _ in range(tries):
            conn = Conn('127.0.0.1', port, timeout=stall)
            where = io_thread(conn)
            if (io is not None and where == io) or (io is None and where not in avoid):
                return conn
            spare.append(conn)
        raise AssertionError(f'no connection reached IO thread {io} / outside {sorted(avoid)}')
    finally:
        for conn in spare:
            conn.close()


def io_threads(port, stall, samples=48):
    seen = set()
    conns = []
    try:
        for _ in range(samples):
            conn = Conn('127.0.0.1', port, timeout=stall)
            conns.append(conn)
            seen.add(io_thread(conn))
    finally:
        for conn in conns:
            conn.close()
    return sorted(seen)


def read_within(conn, stall, what):
    try:
        return conn.read()
    except (TimeoutError, socket.timeout) as error:
        raise Stall(f'{what}: no reply in {stall}s') from error


def snapshot_evidence(obs):
    """INFO from an IO thread that is not the stuck one, for the failure record."""
    try:
        s = stats(obs)
        p = persistence(obs)
        return dict(atomic_inflight=s.get('atomic_inflight'),
                    atomic_txn_intents_live=s.get('atomic_txn_intents_live'),
                    script_front_runs=s.get('script_front_runs'),
                    rdb_bgsave_in_progress=p.get('rdb_bgsave_in_progress'),
                    aof_rewrite_in_progress=p.get('aof_rewrite_in_progress'))
    except Exception as error:  # noqa: BLE001
        return dict(evidence_error=repr(error))


# ---------------------------------------------------------------------------------------------
# f1: snapshot starts on the IO thread that owes a front RUN
# ---------------------------------------------------------------------------------------------

TRIGGER_REPLY = {'save': b'OK', 'bgsave': b'Background saving started',
                 'bgrewriteaof': b'Background append only file rewriting started',
                 'bgrewriteaof-aof': b'Background append only file rewriting started',
                 'debug-reload': b'OK'}


def trigger_command(trigger):
    return {'save': ('SAVE',), 'bgsave': ('BGSAVE',), 'bgrewriteaof': ('BGREWRITEAOF',),
            'bgrewriteaof-aof': ('BGREWRITEAOF',), 'debug-reload': ('DEBUG', 'RELOAD'),
            'shutdown-save': ('SHUTDOWN', 'SAVE')}[trigger]


def background_done(obs, trigger, stall):
    rewrite = trigger.startswith('bgrewriteaof')
    key = 'aof_rewrite_in_progress' if rewrite else 'rdb_bgsave_in_progress'
    wait(lambda: persistence(obs).get(key) == '0', f'{trigger} never finished', stall)
    status = 'aof_last_bgrewrite_status' if rewrite else 'rdb_last_bgsave_status'
    assert persistence(obs).get(status) == 'ok', (status, persistence(obs).get(status))


def f1_oracle(args, directory, trigger):
    """Reply parity: the oracle runs the two scripts, then the trigger."""
    extra = ['--appendonly', 'yes'] if trigger == 'bgrewriteaof-aof' else []
    b = Boot(args, directory / f'oracle-{trigger}', None, None, None, True, extra, 'oracle')
    try:
        c = b.c
        keys = keys_for(c, 'fr11:o', True)
        c.must('MSET', keys[0], 0, keys[1], 0)
        assert integers(c.must('EVAL', WRITE, 2, *keys)) == [1, 1]
        assert integers(c.must('EVAL', WRITE, 2, *keys)) == [2, 2]
        if trigger == 'cron':
            saves = int(persistence(c)['rdb_changes_since_last_save'])
            assert saves > 0, persistence(c)
            c.must('CONFIG', 'SET', 'save', '1 1')
            wait(lambda: persistence(c)['rdb_changes_since_last_save'] == '0',
                 'oracle save schedule never fired', args.stall)
            c.must('CONFIG', 'SET', 'save', '')
            return dict(reply='schedule fired')
        if trigger == 'shutdown-save':
            c.send(*trigger_command(trigger))
            with contextlib.suppress(EOFError, ConnectionError, OSError):
                c.read()
            assert b.wait_exit(args.stall) == dict(rc=0, forced=False), b.exit
            again = Boot(args, directory / f'oracle-{trigger}', None, None, None, True, extra,
                         'oracle-restart')
            with again:
                got = integers(again.c.must('MGET', *keys))
            assert got == [2, 2], got
            return dict(reply='exit 0', restored=got)
        reply = c.cmd(*trigger_command(trigger))
        assert reply == TRIGGER_REPLY[trigger], (trigger, reply)
        if trigger in ('bgsave', 'bgrewriteaof', 'bgrewriteaof-aof'):
            background_done(c, trigger, args.stall)
        assert integers(c.must('MGET', *keys)) == [2, 2]
        return dict(reply=reply.decode())
    finally:
        with contextlib.suppress(Exception):
            b.stop()


def finish(b, result, error, timeout, require_clean=True):
    """Stop `b` (unless the body already waited for its exit), record the exit and log tail, then
    re-raise the body's error with the partial result attached, or require a clean exit."""
    if b.exit is None:
        b.terminate(timeout)
    result.setdefault('exit', b.exit)
    if b.exit != dict(rc=0, forced=False):
        result['log_tail'] = tail(b.log)
    if error is not None:
        error.result = result
        raise error
    if require_clean and b.exit != dict(rc=0, forced=False):
        error = AssertionError(('server did not exit cleanly', b.exit, result.get('log_tail')))
        error.result = result
        raise error
    return result


def first_save_taken(obs):
    p = persistence(obs)
    return p['rdb_changes_since_last_save'] == '0' and int(p['rdb_saves']) >= 1


def claim_first_ran(obs, before):
    """A claim-first activation sent after `before` claimed its keys and ran its body."""
    now = stats(obs)
    return (now['script_claim_first_starts'] > before['script_claim_first_starts'] and
            now['script_run_attempts'] > before['script_run_attempts'] and
            now['atomic_txn_intents_live'] > 0)


def f1_body(args, b, result, mode, engine, atomic, trigger, binary, reference, extra, directory):
    # The save schedule fires on its 1 s beat; hold A long enough that B is still queued then.
    # Holds scale with --stall (0.5 s and 3 s at the default 10 s) so sanitizer builds, whose
    # setup takes longer, still meet the held window.
    hold_us = int(args.stall * (300000 if trigger == 'cron' else 50000))
    ios = io_threads(b.port, args.stall)
    result['io_threads'] = ios
    # The save cron runs on the first IO thread (Server::save_cron_writer).
    x = ios[0] if trigger == 'cron' else io_thread(b.c)
    obs = connect(b.port, args.stall, avoid={x})
    keys = keys_for(obs, f'fr11:{trigger}', False)
    obs.must('MSET', keys[0], 0, keys[1], 0)
    if trigger == 'cron':
        # Let the schedule take its first save now, so that A and B are not what makes it due.
        wait(lambda: first_save_taken(obs), 'the save schedule never took its first save',
             args.stall)
    second = connect(b.port, args.stall, io=x)
    saver = connect(b.port, args.stall, io=x)
    first = connect(b.port, args.stall, avoid={x})
    result['io'] = dict(x=x, first=io_thread(first), observer=io_thread(obs))
    before = stats(obs)
    obs.must('DEBUG', 'SCRIPT-APPLY-DEFER', hold_us)
    first.send('EVAL', WRITE, 2, *keys)
    if reference:
        wait(lambda: stats(obs)['atomic_inflight'] >= 1, 'A never went in flight')
        time.sleep(.05)
    else:
        wait(lambda: claim_first_ran(obs, before), 'A never held its claims after its RUN')
    obs.must('DEBUG', 'SCRIPT-APPLY-DEFER', 0)
    second.send('EVAL', WRITE, 2, *keys)
    if reference:
        time.sleep(.1)
    else:
        wait(lambda: stats(obs)['atomic_txn_place_waits'] > before['atomic_txn_place_waits'],
             "B never waited on A's claims")
        now = stats(obs)
        queued = {name: now[name] - before[name] for name in (
            'script_claim_first_starts', 'script_run_attempts', 'script_claim_first_commits',
            'script_front_runs')}
        result['queued'] = queued
        assert queued['script_claim_first_starts'] == 2 and queued['script_run_attempts'] == 1 \
            and queued['script_claim_first_commits'] == 0, ('A held after RUN, B queued', queued)
    began = time.monotonic()
    if trigger == 'cron':
        # One unrelated write makes the schedule due; it fires on X within about two seconds,
        # while A is still held (3 s) and B still queued.
        saves_before = int(persistence(obs)['rdb_saves'])
        obs.must('SET', f'{keys[0]}:due', 1)
    else:
        saver.send(*trigger_command(trigger))
    replies = {}
    try:
        try:
            replies['A'] = integers(read_within(first, args.stall, 'A'))
            replies['B'] = integers(read_within(second, args.stall, 'B'))
        except (EOFError, ConnectionError) as error:
            # v1.0 may close a connection whose reply is still owed when SHUTDOWN SAVE exits.
            if not (reference and trigger == 'shutdown-save'):
                raise
            replies['closed'] = repr(error)
        if trigger == 'cron':
            wait(lambda: int(persistence(obs)['rdb_saves']) > saves_before,
                 'the save schedule never completed a save', args.stall)
            obs.must('CONFIG', 'SET', 'save', '')
        elif trigger == 'shutdown-save':
            with contextlib.suppress(EOFError, ConnectionError, OSError):
                saver.read()
            replies['exit'] = b.wait_exit(args.stall)
        else:
            replies['trigger'] = read_within(saver, args.stall, trigger)
    except Stall as error:
        result['stall'] = str(error)
        result['evidence'] = snapshot_evidence(obs)
        raise
    finally:
        result['seconds'] = round(time.monotonic() - began, 3)
        result['replies'] = {k: (v.decode() if isinstance(v, bytes) else v)
                             for k, v in replies.items()}
    if reference:
        # v1.0 runs both scripts optimistically: B can commit first and A re-run after it.
        assert 'closed' in replies or sorted([replies['A'], replies['B']]) == [[1, 1], [2, 2]], \
            ('A and B', replies)
    else:
        assert replies['A'] == [1, 1] and replies['B'] == [2, 2], ('A then B', replies)
    if trigger == 'shutdown-save':
        assert replies['exit'] == dict(rc=0, forced=False), ('SHUTDOWN SAVE exit', replies)
        again = Boot(args, directory, mode, engine, atomic, False, extra, 'restart', binary=binary)
        with again:
            result['restored'] = integers(again.c.must('MGET', *keys))
        # v1.0 (control): only "returns" and a consistent pair are required, see final below.
        want = result['restored'][:1] * 2 if reference else [2, 2]
        assert result['restored'] == want, ('SHUTDOWN SAVE file', result['restored'])
        return
    if trigger != 'cron':
        assert replies['trigger'] == TRIGGER_REPLY[trigger], (trigger, replies['trigger'])
    if trigger in ('bgsave', 'bgrewriteaof', 'bgrewriteaof-aof'):
        background_done(obs, trigger, args.stall)
    assert saver.cmd('PING') == b'PONG'
    result['final'] = integers(obs.must('MGET', *keys))
    # v1.0 (control) re-runs an optimistic script after its rival: a DEBUG RELOAD cut can fall
    # between the two commits and the reload then drops the later one. The control only shows
    # that the trigger returns there; it requires a consistent pair, not both writes.
    want = result['final'][:1] * 2 if reference else [2, 2]
    assert result['final'] == want, ('final values', result['final'])
    for conn in (first, second, saver, obs):
        conn.close()


def f1_leg(args, directory, mode, engine, atomic, trigger, binary=None, reference=False):
    """One trigger on one boot. reference=True: the v1.0 binary (no claim-first counters).
    A stuck leg is stopped with SIGTERM, which records how the server reacts (F2 after F1)."""
    extra = ['--appendonly', 'yes'] if trigger == 'bgrewriteaof-aof' else []
    result = dict(trigger=trigger)
    b = Boot(args, directory, mode, engine, atomic, False, extra, 'server', binary=binary,
             save='1 1' if trigger == 'cron' else '')
    error = None
    try:
        f1_body(args, b, result, mode, engine, atomic, trigger, binary, reference, extra, directory)
    except Exception as e:  # noqa: BLE001
        error = e
    return finish(b, result, error, 15 if 'stall' in result else args.stall)


def case_f1(args, out):
    legs = [(mode, engine, atomic) for mode in args.modes for engine in args.engines
            for atomic in args.atomics]
    triggers = args.triggers or TRIGGERS
    report = dict(legs={}, oracle={}, reference={})
    failures = []
    for mode, engine, atomic in legs:
        for trigger in triggers:
            name = f'{mode}-{engine}-a{atomic}-{trigger}'
            try:
                report['legs'][name] = f1_leg(args, out / name, mode, engine, atomic, trigger)
                report['legs'][name]['ok'] = True
            except Exception as e:  # noqa: BLE001
                failures.append(name)
                report['legs'][name] = dict(ok=False, error=traceback.format_exc()[-1500:],
                                            **getattr(e, 'result', {}))
            print(f'f1 {name}: {"ok" if name not in failures else "FAIL"}', flush=True)
    if args.reference:
        for trigger in triggers:
            name = f'v10-2s-uring-a0-{trigger}'
            try:
                report['reference'][name] = f1_leg(args, out / name, '2s', 'uring', 0, trigger,
                                                   binary=args.reference, reference=True)
                report['reference'][name]['ok'] = True
            except Exception as e:  # noqa: BLE001
                failures.append(name)
                report['reference'][name] = dict(ok=False, error=traceback.format_exc()[-1500:],
                                                 **getattr(e, 'result', {}))
            print(f'f1 {name}: {"ok" if name not in failures else "FAIL"}', flush=True)
    if args.oracle and not args.no_oracle:
        for trigger in triggers:
            try:
                report['oracle'][trigger] = f1_oracle(args, out, trigger)
            except Exception:  # noqa: BLE001
                failures.append(f'oracle-{trigger}')
                report['oracle'][trigger] = dict(ok=False, error=traceback.format_exc()[-1500:])
            print(f'f1 oracle {trigger}: {"ok" if f"oracle-{trigger}" not in failures else "FAIL"}',
                  flush=True)
    return report, failures


# ---------------------------------------------------------------------------------------------
# f2: SIGTERM with a queued front-RUN node
# ---------------------------------------------------------------------------------------------

def f2_queued_body(args, b, result, mode):
    ios = io_threads(b.port, args.stall)
    x = io_thread(b.c)
    obs = connect(b.port, args.stall, avoid={x})
    y = io_thread(obs)
    keys = keys_for(obs, 'fr11:f2', False)
    lkeys = keys_for(obs, 'fr11:f2long', False)
    obs.must('MSET', keys[0], 0, keys[1], 0, lkeys[0], 0, lkeys[1], 0)
    first = connect(b.port, args.stall, io=y)
    second = connect(b.port, args.stall, io=x)
    runner = connect(b.port, args.stall, io=x)
    result['io'] = dict(threads=ios, x=x, y=y)
    before = stats(obs)
    # 1.2 s hold and a 4 s body at the default --stall 10; both scale with it.
    obs.must('DEBUG', 'SCRIPT-APPLY-DEFER', int(args.stall * 120000))
    first.send('EVAL', WRITE, 2, *keys)
    wait(lambda: (lambda now: now['script_run_attempts'] > before['script_run_attempts']
                  and now['atomic_txn_intents_live'] > 0)(stats(obs)),
         'A never held its claims after its RUN')
    obs.must('DEBUG', 'SCRIPT-APPLY-DEFER', 0)
    second.send('EVAL', WRITE, 2, *keys)
    wait(lambda: stats(obs)['atomic_txn_place_waits'] > before['atomic_txn_place_waits'],
         "B never waited on A's claims")
    front = stats(obs)['script_front_runs']
    if mode == '2s':
        # L's body runs on X (front RUN) for 4 s; B's RUN is handed to X while it runs.
        runner.send('EVAL', LONG, 2, *lkeys, int(args.stall * 400))
        wait(lambda: stats(obs)['script_front_runs'] > front, 'L never started its front RUN')
    got = integers(read_within(first, args.stall, 'A'))
    assert got == [1, 1], ('A', got)
    # B's PLACE completes on its owners right after A's decision; give it that moment.
    time.sleep(.3)
    now = stats(obs)
    result['before_sigterm'] = {name: now[name] - before[name] for name in (
        'script_claim_first_starts', 'script_run_attempts', 'script_claim_first_commits',
        'script_front_runs', 'atomic_txn_place_waits')}
    for conn in (obs, first):
        conn.close()
    b.proc.send_signal(signal.SIGTERM)
    result['exit'] = b.wait_exit(args.stall)
    for conn in (second, runner):
        conn.close()


def f2_queued(args, directory, mode, engine, atomic):
    result = {}
    # INFO witnesses A's claims and B's queued RUN while L executes for stall * 400 ms.
    # Keep those observers available at sanitizer stall values too; BUSY parsing is covered
    # separately by hang11. The hold, body, vacuity guards and exit bound remain unchanged.
    busy_ms = max(5000, int(args.stall * 1000))
    b = Boot(args, directory, mode, engine, atomic, False,
             ('--busy-reply-threshold', str(busy_ms)), 'server')
    error = None
    try:
        f2_queued_body(args, b, result, mode)
    except Exception as e:  # noqa: BLE001
        error = e
    return finish(b, result, error, 5)


def f2_storm(args, directory, mode, engine, atomic, storms):
    outcomes = []
    for i in range(storms):
        b = Boot(args, directory, mode, engine, atomic, False, (), f'storm{i}')
        try:
            keys = keys_for(b.c, f'fr11:st{i}a', False) + keys_for(b.c, f'fr11:st{i}b', False)
            owners = [placement(b.c, k)[1] for k in keys]
            pairs = [(keys[m], keys[n]) for m in range(4) for n in range(4)
                     if m < n and owners[m] != owners[n]]
            b.c.must('MSET', *[v for k in keys for v in (k, 0)])
            stop = threading.Event()
            done = [0]

            def storm(j):
                with contextlib.suppress(Exception):
                    with contextlib.closing(Conn('127.0.0.1', b.port, timeout=args.stall)) as x:
                        pair = pairs[j % len(pairs)]
                        while not stop.is_set():
                            x.send('EVAL', WRITE, 2, *pair)
                            x.send('EVAL', WRITE, 2, *pair[::-1])
                            x.read()
                            x.read()
                            done[0] += 2

            threads = [threading.Thread(target=storm, args=(j,), daemon=True) for j in range(12)]
            for t in threads:
                t.start()
            time.sleep(.4 + (i % 4) * .1)
            b.proc.send_signal(signal.SIGTERM)
            status = b.wait_exit(args.stall)
            stop.set()
            for t in threads:
                t.join(timeout=args.stall)
            outcomes.append(dict(run=i, scripts=done[0], **status))
            if status != dict(rc=0, forced=False):
                outcomes[-1]['log_tail'] = tail(b.log)
        finally:
            with contextlib.suppress(Exception):
                b.terminate(5)
    bad = [o for o in outcomes if (o['rc'], o['forced']) != (0, False)]
    summary_ = dict(runs=storms, clean=storms - len(bad), scripts=[o['scripts'] for o in outcomes],
                    unclean=[dict(run=o['run'], rc=o['rc'], forced=o['forced']) for o in bad])
    if bad:
        error = AssertionError(('SIGTERM during a claim-first storm', len(bad), 'of', storms))
        error.result = summary_
        raise error
    return summary_


def case_f2(args, out):
    report, failures = dict(queued={}, storm={}), []
    for mode in args.modes:
        for engine in args.engines:
            for atomic in args.atomics:
                name = f'{mode}-{engine}-a{atomic}'
                for part, fn in (('queued', lambda: f2_queued(args, out / f'q-{name}', mode, engine,
                                                              atomic)),
                                 ('storm', lambda: f2_storm(args, out / f's-{name}', mode, engine,
                                                            atomic, args.storms))):
                    if part not in args.parts:
                        continue
                    try:
                        report[part][name] = dict(ok=True, **fn())
                    except Exception as e:  # noqa: BLE001
                        failures.append(f'{part}-{name}')
                        report[part][name] = dict(ok=False, error=traceback.format_exc()[-2000:],
                                                  **getattr(e, 'result', {}))
                    verdict = 'FAIL' if f'{part}-{name}' in failures else 'ok'
                    print(f'f2 {part} {name}: {verdict}', flush=True)
    return report, failures


# ---------------------------------------------------------------------------------------------
# a4: appendfsync always, a front RUN that ends without a write
# ---------------------------------------------------------------------------------------------

def a4_body(args, b, result, oracle):
    c = b.c
    keys = keys_for(c, 'fr11:a4', oracle)
    c.must('DEL', *keys)
    before = None if oracle else stats(c)
    stalls = []
    for name, script in (('nowrite', NOWRITE), ('errreply', ERRREPLY), ('write', WRITE)):
        x = Conn('127.0.0.1', b.port, timeout=args.stall)
        try:
            x.send('EVAL', script, 2, *keys)
            x.send('PING')
            began = time.monotonic()
            try:
                reply = read_within(x, args.stall, f'{name} script')
                pong = read_within(x, args.stall, f'PING behind the {name} script')
            except Stall as error:
                result[name] = dict(stall=str(error))
                stalls.append(str(error))
                continue
            result[name] = dict(reply=str(reply) if isinstance(reply, RespError) else reply,
                                pong=pong, seconds=round(time.monotonic() - began, 3))
        finally:
            x.close()
    if stalls:
        raise Stall('; '.join(stalls))
    if not oracle:
        now = stats(c)
        result['counters'] = {k: now[k] - before[k] for k in (
            'script_claim_first_starts', 'script_front_runs', 'script_run_attempts')}
    assert result['nowrite']['reply'] == 1, result
    assert 'no' in str(result['errreply']['reply']), result
    assert result['write']['reply'] == [1, 1], result
    assert all(result[n]['pong'] == b'PONG' for n in ('nowrite', 'errreply', 'write')), result


def a4_leg(args, directory, mode, engine, atomic, fsync, oracle=False):
    aof = ['--appendonly', 'yes', '--appendfsync', fsync]
    b = Boot(args, directory, mode, engine, atomic, oracle, aof, 'oracle' if oracle else 'server')
    result = {}
    error = None
    try:
        a4_body(args, b, result, oracle)
    except Exception as e:  # noqa: BLE001
        error = e
    return finish(b, result, error, args.stall)


def case_a4(args, out):
    report, failures = {}, []
    legs = [(mode, engine, atomic, 'always') for mode in args.modes for engine in args.engines
            for atomic in args.atomics]
    legs.append(('2s', 'uring', 0, 'everysec'))
    for mode, engine, atomic, fsync in legs:
        name = f'{mode}-{engine}-a{atomic}-{fsync}'
        try:
            report[name] = dict(ok=True, **a4_leg(args, out / name, mode, engine, atomic, fsync))
        except Exception as e:  # noqa: BLE001
            failures.append(name)
            report[name] = dict(ok=False, error=traceback.format_exc()[-1500:],
                                **getattr(e, 'result', {}))
        print(f'a4 {name}: {"ok" if name not in failures else "FAIL"}', flush=True)
    if args.oracle and not args.no_oracle:
        try:
            report['oracle'] = dict(ok=True, **a4_leg(args, out / 'oracle', None, None, None,
                                                      'always', oracle=True))
        except Exception:  # noqa: BLE001
            failures.append('oracle')
            report['oracle'] = dict(ok=False, error=traceback.format_exc()[-1500:])
        print(f'a4 oracle: {"ok" if "oracle" not in failures else "FAIL"}', flush=True)
    return report, failures


# ---------------------------------------------------------------------------------------------
# l3: reply latency of handed-off RUNs (diagnostic)
# ---------------------------------------------------------------------------------------------

def latencies(conn, script, keys, count):
    out = []
    for _ in range(count):
        began = time.perf_counter()
        reply = conn.cmd('EVAL', script, 2, *keys)
        out.append(time.perf_counter() - began)
        assert not isinstance(reply, RespError), reply
    return out


def summary(samples):
    samples = sorted(samples)
    n = len(samples)
    return dict(n=n, p50_ms=round(samples[n // 2] * 1e3, 3),
                p99_ms=round(samples[min(n - 1, int(n * .99))] * 1e3, 3),
                max_ms=round(samples[-1] * 1e3, 3),
                at_or_above_40ms=sum(s >= .040 for s in samples),
                at_or_above_10ms=sum(s >= .010 for s in samples))


def l3_leg(args, directory, mode, engine, atomic, binary=None):
    b = Boot(args, directory, mode, engine, atomic, False, (), 'server', binary=binary)
    result = {}
    try:
        keys = keys_for(b.c, 'fr11:l3', False)
        b.c.must('MSET', keys[0], 0, keys[1], 0)
        # idle: one client, sequential, the IO parks between calls.
        x = Conn('127.0.0.1', b.port, timeout=args.stall)
        result['idle'] = summary(latencies(x, WRITE, keys, args.samples))
        # paced: the IO parks between calls for 2 ms each time.
        paced = []
        for _ in range(args.samples // 4):
            time.sleep(.002)
            paced += latencies(x, WRITE, keys, 1)
        result['paced'] = summary(paced)
        # contended: two clients on different IO threads alternate on the same keys, so one
        # waits on the other's claims and its PLACE completes from the owner's deferred service.
        y = connect(b.port, args.stall, avoid={io_thread(x)}) if mode == '2s' else \
            Conn('127.0.0.1', b.port, timeout=args.stall)
        stop = threading.Event()
        other = []

        def rival():
            while not stop.is_set():
                other.extend(latencies(y, WRITE, keys, 1))

        t = threading.Thread(target=rival, daemon=True)
        t.start()
        mine = latencies(x, WRITE, keys, args.samples)
        stop.set()
        t.join(timeout=args.stall)
        result['contended'] = summary(mine + other)
        x.close()
        y.close()
        # spread: twelve connections over all IO threads, random 0-1 ms think time, so handed-off
        # RUNs reach IO threads at every point of their park path.
        import random
        spread = []
        lock = threading.Lock()
        pairs = [keys_for(b.c, f'fr11:l3s{i}', False) for i in range(6)]
        for pair in pairs:
            b.c.must('MSET', pair[0], 0, pair[1], 0)

        def worker(i):
            rng = random.Random(i)
            with contextlib.closing(Conn('127.0.0.1', b.port, timeout=args.stall)) as z:
                mine_ = []
                for _ in range(args.samples // 8):
                    time.sleep(rng.random() / 1000)
                    mine_ += latencies(z, WRITE, pairs[i % len(pairs)], 1)
            with lock:
                spread.extend(mine_)

        threads = [threading.Thread(target=worker, args=(i,), daemon=True) for i in range(12)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(timeout=120)
        result['spread'] = summary(spread)
        return result
    finally:
        exit_status = b.terminate(args.stall)
        result['exit'] = exit_status
        assert exit_status == dict(rc=0, forced=False), ('server exit', exit_status)


def case_l3(args, out):
    report, failures = {}, []
    for mode in args.modes:
        for engine in args.engines:
            for atomic in args.atomics:
                name = f'{mode}-{engine}-a{atomic}'
                try:
                    report[name] = l3_leg(args, out / name, mode, engine, atomic)
                except Exception:  # noqa: BLE001
                    failures.append(name)
                    report[name] = dict(error=traceback.format_exc()[-1500:])
                print(f'l3 {name}: {json.dumps(report[name])}', flush=True)
    if args.reference:
        name = 'v10-2s-uring-a0'
        try:
            report[name] = l3_leg(args, out / name, '2s', 'uring', 0, binary=args.reference)
        except Exception:  # noqa: BLE001
            failures.append(name)
            report[name] = dict(error=traceback.format_exc()[-1500:])
        print(f'l3 {name}: {json.dumps(report[name])}', flush=True)
    return report, failures


CASES = {'f1': case_f1, 'f2': case_f2, 'a4': case_a4, 'l3': case_l3}


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--case', choices=sorted(CASES), required=True)
    p.add_argument('--binary', required=True)
    p.add_argument('--reference', default='', help='v1.0 control binary (f1, l3)')
    p.add_argument('--oracle', default='')
    p.add_argument('--no-oracle', action='store_true')
    p.add_argument('--cores', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--output', required=True)
    p.add_argument('--stall', type=float, default=10.0)
    p.add_argument('--modes', nargs='+', default=None)
    p.add_argument('--engines', nargs='+', default=['uring', 'epoll'])
    p.add_argument('--atomics', nargs='+', type=int, default=[0, 1])
    p.add_argument('--triggers', nargs='+', choices=TRIGGERS, default=None)
    p.add_argument('--parts', nargs='+', default=['queued', 'storm'])
    p.add_argument('--storms', type=int, default=6)
    p.add_argument('--samples', type=int, default=2000)
    args = p.parse_args()
    if args.modes is None:
        # Fused legs are controls (owner RUN, no front-RUN node); l3 measures the split hand-off.
        args.modes = ['2s'] if args.case == 'l3' else ['2s', '1s']
    out = Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    report, failures = CASES[args.case](args, out)
    (out / f'{args.case}.json').write_text(json.dumps(report, indent=1, default=str) + '\n')
    if failures:
        print(f'FRONTRUN11 {args.case} FAIL {len(failures)}: {" ".join(failures)}')
        print(json.dumps(report, indent=1, default=str)[-6000:])
        return 1
    print(f'FRONTRUN11 {args.case} all legs passed')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
