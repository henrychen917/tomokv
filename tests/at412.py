#!/usr/bin/env python3
"""AT4.12 directed schedules; errors and unopened windows always fail.

Each invocation owns its boots. No rates are measured. T3/T11a require a
single IO and multiple owners, and therefore use split 1:7 only.

1.1 (claimfirst, scriptonewave, hardcode): a writing cross-owner script claims every declared
key first and runs PLACE/RUN/APPLY in one wave. Rival writers wait for its claims, so the serial
order is "script first, then rival", and SCRIPT-STAGE-DEFER, SCRIPT-STAGE-WATCH and forced
escalation no longer reach it; SCRIPT-APPLY-DEFER and TXN-PLACE-DEFER hold it instead. The v1.0
optimistic protocol (PIN/READ/RUN/VALIDATE/APPLY, OCC retries, escalation, the four-slot FIFO)
still runs for guaranteed read-only forms (EVAL_RO, EVALSHA_RO, FCALL_RO) and for a writing call
whose IO holds a stale read-only hint for the same script: HINTED's 'read' call teaches its IO
that hint, the next 'write' call on that connection then runs optimistically. Each row keeps its
v1.0 schedule on the form that still has the mechanism, and adds the claim-first schedule.
"""
import argparse
import contextlib
import hashlib
import json
import os
from pathlib import Path
import select
import signal
import subprocess
import threading
import time
import traceback

from _lib import Conn, RespError, encode, wait_ready

WRITE = "return {redis.call('INCR',KEYS[1]),redis.call('INCR',KEYS[2])}"
READ = "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}"
# Stale-hint form of WRITE: ARGV 'read' completes without a write (its IO records a read-only
# hint), ARGV 'write' is WRITE. Not a guaranteed read-only form, so it consults the hint table.
HINTED = "if ARGV[1] == 'read' then " + READ + " end " + WRITE


def stats(c):
    return {k.decode(): int(v) for k, v in
            (line.split(b':', 1) for line in c.must('INFO', 'stats').splitlines() if b':' in line)
            if v.lstrip(b'-').isdigit()}


def wait(predicate, message, timeout=3):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(.001)
    raise AssertionError(message)


@contextlib.contextmanager
def boot(args, directory, mode, engine, atomic, oracle=False, single=False, aof=False):
    directory.mkdir(parents=True)
    port = args.port + int(oracle)
    binary = args.oracle if oracle else args.binary
    flags = ['--bind', '127.0.0.1', '--port', str(port), '--dir', str(directory.resolve()),
             '--save', '', '--appendonly', 'yes' if aof else 'no', '--appendfsync', 'no',
             '--enable-debug-command', 'yes']
    if not oracle:
        flags += ['--shards', '16', '--thread-mode', mode, '--net-io', engine,
                  '--atomic', str(atomic), '--read-local', '1' if mode == '1s' else '0',
                  '--key-lb', '0', '--client-lb', '0', '--flip-auto', '0', '--databases', '16']
        if mode == '2s':
            flags += ['--ratio', '1:7' if single else '6:2']
    argv = ['taskset', '-c', args.cores, str(Path(binary).resolve()), *flags]
    if getattr(args, 'debug_stacks', False) and not oracle:
        argv = ['taskset', '-c', args.cores, 'gdb', '-q', '-batch',
                '-ex', 'set pagination off', '-ex', 'handle SIGINT stop nopass',
                '-ex', 'set print elements 8', '-ex', 'set print max-depth 4',
                '-ex', 'run', '-ex', 'thread apply all bt full', '--args', *argv[3:]]
    (directory / 'argv.json').write_text(json.dumps(argv) + '\n')
    with (directory / 'server.log').open('w') as log:
        p = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
    c = None
    original_read = Conn.read
    stopped = threading.Event()
    def diagnostic_read(conn):
        try:
            return original_read(conn)
        except TimeoutError:
            if not stopped.is_set():
                stopped.set()
                p.send_signal(signal.SIGINT)
                try:
                    p.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    pass
            raise
    try:
        debug = getattr(args, 'debug_stacks', False) and not oracle
        c = wait_ready('127.0.0.1', port, process=None if debug else p, timeout=20)
        if debug:
            info = dict(line.split(b':', 1) for line in c.must('INFO', 'server').splitlines() if b':' in line)
            pid = int(info[b'process_id'])
            assert Path(f'/proc/{pid}/exe').resolve() == Path(binary).resolve(), 'debug boot PID mismatch'
            Conn.read = diagnostic_read
        c.sock.settimeout(4)
        yield c, port
    except Exception:
        if getattr(args, 'debug_stacks', False) and not oracle and p.poll() is None:
            p.send_signal(signal.SIGINT)
            try:
                p.wait(timeout=30)
            except subprocess.TimeoutExpired:
                pass
        raise
    finally:
        Conn.read = original_read
        if c:
            c.close()
        p.terminate()
        forced = False
        try:
            p.wait(timeout=3)
        except subprocess.TimeoutExpired:
            forced = True
            p.kill()
            p.wait()
        (directory / 'exit.json').write_text(json.dumps(dict(rc=p.returncode, forced=forced)) + '\n')
        assert not forced and p.returncode == 0, ('server did not exit cleanly', p.returncode, forced)


def pair(c, prefix, oracle):
    if oracle:
        return [prefix + ':a', prefix + ':b']
    first = None
    for i in range(1000):
        key = f'{prefix}:{i}'
        placement = c.must('DEBUG', 'SHARDS', key)[0]
        if first is None:
            first = (key, placement)
        elif placement[1] != first[1][1]:
            print(json.dumps(dict(keys=[first[0], key], geometry=[first[1], placement])), flush=True)
            return [first[0], key]
    raise AssertionError('no two-owner pair')


def invocation(c, command, keys, source=WRITE):
    if command == 'EVALSHA':
        return (command, c.must('SCRIPT', 'LOAD', source), 2, *keys)
    if command == 'FCALL':
        name = 'at412_' + hashlib.sha1(source.encode()).hexdigest()[:12]
        c.must('FUNCTION', 'LOAD', 'REPLACE',
               f'#!lua name={name}\nredis.register_function("{name}",function(KEYS,ARGV) {source} end)')
        return (command, name, 2, *keys)
    return (command, source, 2, *keys)


def hinted(c, command, keys, source=HINTED):
    """(seed, call) of the stale-hint form: run `seed` on the connection that then sends `call`."""
    base = invocation(c, command, keys, source)
    return base + ('read',), base + ('write',)


def ro_invocation(c, command, keys, source=READ):
    """The guaranteed read-only form of `source`: EVAL_RO, EVALSHA_RO, or FCALL_RO of a function
    registered with the no-writes flag. 1.1 runs it on the optimistic protocol with a cut slot
    and the per-IO FIFO; it never consults or populates the claim-first hint table."""
    if command == 'EVALSHA':
        return ('EVALSHA_RO', c.must('SCRIPT', 'LOAD', source), 2, *keys)
    if command == 'FCALL':
        name = 'at412_ro_' + hashlib.sha1(source.encode()).hexdigest()[:12]
        c.must('FUNCTION', 'LOAD', 'REPLACE',
               f"#!lua name={name}\nredis.register_function{{function_name='{name}',"
               f"callback=function(KEYS,ARGV) {source} end,flags={{'no-writes'}}}}")
        return ('FCALL_RO', name, 2, *keys)
    return ('EVAL_RO', source, 2, *keys)


def dispatched_path(c, before, label):
    """Which protocol the script call sent after `before` took: 'optimistic' (stale read-only
    hint) or 'claim-first'. Fails with the counter deltas when it was neither, or both."""
    names = ('script_readonly_hint_uses', 'script_claim_first_starts')
    deltas = []
    def moved():
        s = stats(c)
        deltas[:] = [s[n] - before[n] for n in names]
        return any(deltas)
    wait(moved, label + ': the script call was never prepared')
    assert deltas in ([1, 0], [0, 1]), (label + ': (hint uses, claim-first starts)', deltas)
    return 'optimistic' if deltas == [1, 0] else 'claim-first'


def optimistic(c, before, label):
    path = dispatched_path(c, before, label)
    assert path == 'optimistic', (label + ': the stale read-only hint was not used; the call ran', path)


def claim_first(c, before, label):
    path = dispatched_path(c, before, label)
    assert path == 'claim-first', (label + ': the writing call did not claim first; it ran', path)


def pending(conn):
    """No reply byte has arrived on `conn` (its earlier replies were all read)."""
    return not select.select([conn.sock], [], [], 0)[0]


def await_exec_parked(c, before, settle=.05):
    """An EXEC queued under one-shot TXN-PLACE-DEFER is parked: dispatched (atomic_txn_attempts),
    `settle` seconds for its lead participant to place, and not executed. No counter marks the
    lead's placement: split's arrival fast poll moves only for one arrival order, and fused 1.1
    has no arrival barrier. Callers prove the window opened (a wait, a wound)."""
    wait(lambda: stats(c)['atomic_txn_attempts'] > before['atomic_txn_attempts'],
         'the deferred EXEC was never dispatched')
    time.sleep(settle)
    executed = stats(c)['atomic_txn_executed'] - before['atomic_txn_executed']
    assert executed == 0, ('the deferred EXEC executed before its window was used', executed)


def exact(c, keys, values):
    observed = c.must('MGET', *keys)
    assert observed == [str(v).encode() for v in values], (observed, values)


def settle(c):
    wait(lambda: stats(c).get('script_keys_armed', 0) == stats(c).get('script_keys_released', 0),
         'script PINs leaked')
    # Claim-first scripts hold no PINs: their claims are unit intents, reclaimed lazily by owners.
    wait(lambda: stats(c)['atomic_txn_intents_live'] == 0, 'claims (unit intents) leaked', 10)
    s = stats(c)
    for key in ('atomic_gauge_underflows',):
        assert s.get(key, 0) == 0, (key, s.get(key))


def conflicts(c, port, keys, call, oracle, aof=False, during=None, seed=None):
    """T1 (v1.0 schedule, kept on the stale-hint form): nine rival INCRs each land inside an
    optimistic READ park; eight OCC retries, the ninth conflict escalates, and a tenth rival meets
    the escalated claims at APPLY and waits. `seed` runs first on the script's connection, so the
    IO holds a read-only hint and `call` (a writing call) runs optimistically, as in v1.0."""
    c.must('MSET', keys[0], 0, keys[1], 0)
    with contextlib.closing(Conn('127.0.0.1', port, timeout=5)) as script:
        if seed is not None:
            seeded = script.must(*seed)
            assert seeded == [b'0', b'0'], ('hint seed', seeded)
        before = stats(c)
        if oracle:
            for _ in range(9):
                c.must('INCR', keys[1])
            reply = script.must(*call)
        else:
            assert seed is not None, '1.1: a cold or writing-hinted call claims first; seed a hint'
            if during:
                c.must('DEBUG', 'SCRIPT-STAGE-WATCH', script.must('CLIENT', 'ID'))
            c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 30000)
            c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 300000)
            script.send(*call)
            optimistic(c, before, 'conflicts')
            if during:
                during()
            base = before['script_stage_owner_tasks']
            for n in range(9):
                wait(lambda: stats(c).get('script_stage_watch_tasks', 0) >= n+1 if during else
                     stats(c)['script_stage_owner_tasks'] >= base + 2*n + 1,
                     f'READ park {n+1} never opened')
                rival = c.must('INCR', keys[1])
                assert rival == n+1, ('rival INCR inside READ park', n+1, 'got', rival)
            wait(lambda: stats(c).get('script_escalations', 0) > before.get('script_escalations', 0),
                 'ninth conflict did not escalate')
            # The escalation counter precedes redispatch and claim acquisition.
            # A writer sent at that counter may legally win the hand-off gap.
            # Park the non-lead APPLY owner and prove E now owns its claims,
            # then require W to encounter that live window before E replies.
            wait(lambda: stats(c)['script_apply_owner_tasks'] > before['script_apply_owner_tasks'],
                 'escalated APPLY park never opened')
            armed = stats(c)
            assert armed['script_escalated_commits'] == before['script_escalated_commits'],                 'escalated APPLY park already closed'
            with contextlib.closing(Conn('127.0.0.1', port, timeout=5)) as observer:
                c.send('INCR', keys[1])
                wait(lambda: stats(observer)['atomic_txn_writer_waits'] > armed['atomic_txn_writer_waits'],
                     'W never encountered the escalated claim')
                reply = script.read()
                tenth = c.read()
            c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 0)
            c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 0)
            if during:
                c.must('DEBUG', 'SCRIPT-STAGE-WATCH', 0)
        assert reply == [1, 10], reply
        if oracle:
            tenth = c.must('INCR', keys[1])
        assert tenth == 11, tenth
    exact(c, keys, [1, 11])
    if not oracle:
        after = stats(c)
        moved = {k: after.get(k, 0) - before.get(k, 0) for k in (
            'script_group_occ_retries', 'script_escalations', 'script_escalated_commits',
            'script_run_attempts', 'script_claim_first_starts')}
        expected = dict(script_group_occ_retries=8, script_escalations=1, script_escalated_commits=1,
                        script_run_attempts=10, script_claim_first_starts=0)
        if during:  # T5's read-only holders run Lua too
            del moved['script_run_attempts'], expected['script_run_attempts']
        assert moved == expected, ('nine-conflict counters', moved)
    if aof:
        c.must('DEBUG', 'LOADAOF')
        exact(c, keys, [1, 11])
    return [reply, 11]


def claimed(c, port, keys, call, oracle, aof=False, rivals=9):
    """T1 (1.1 schedule): the writing call claims both keys before it runs. SCRIPT-APPLY-DEFER
    parks its non-coordinator APPLY with the claims live: keys[0]'s candidate stays invisible,
    and nine rival INCRs of keys[1] all wait (atomic_txn_writer_waits) and land after the script,
    which runs Lua once with no OCC retry and no escalation: [1,1], then 2..10, exact [1,10]."""
    c.must('MSET', keys[0], 0, keys[1], 0)
    with contextlib.ExitStack() as stack:
        script = stack.enter_context(contextlib.closing(Conn('127.0.0.1', port, timeout=5)))
        writers = [stack.enter_context(contextlib.closing(Conn('127.0.0.1', port, timeout=5)))
                   for _ in range(rivals)]
        if oracle:
            reply = script.must(*call)
            tail = [w.must('INCR', keys[1]) for w in writers]
        else:
            before = stats(c)
            c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 500000)
            try:
                script.send(*call)
                claim_first(c, before, 'claimed')
                wait(lambda: stats(c)['script_apply_owner_tasks'] > before['script_apply_owner_tasks'],
                     'claim-first APPLY park never opened')
            finally:
                c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 0)
            armed = stats(c)
            assert armed['atomic_txn_intents_live'] > 0, ('no live claims in the APPLY park', armed['atomic_txn_intents_live'])
            assert pending(script), 'claim-first script replied before its parked APPLY'
            partial = c.must('GET', keys[0])
            assert partial == b'0', ('partial candidate visible', partial)
            for w in writers:
                w.send('INCR', keys[1])
            wait(lambda: stats(c)['atomic_txn_writer_waits'] > armed['atomic_txn_writer_waits'],
                 'rival writers never met the claims')
            assert pending(script), 'APPLY park closed before the rivals met the claims'
            reply = script.read()
            tail = [w.read() for w in writers]
        assert reply == [1, 1], ('claim-first reply', reply)
        assert sorted(tail) == list(range(2, rivals+2)), ('rivals after the script', tail)
    exact(c, keys, [1, rivals+1])
    if not oracle:
        after = stats(c)
        moved = {k: after.get(k, 0) - before.get(k, 0) for k in (
            'script_claim_first_starts', 'script_claim_first_commits', 'script_run_attempts',
            'script_group_occ_retries', 'script_escalations', 'script_readonly_hint_uses')}
        assert moved == dict(script_claim_first_starts=1, script_claim_first_commits=1,
                             script_run_attempts=1, script_group_occ_retries=0,
                             script_escalations=0, script_readonly_hint_uses=0), ('claim-first counters', moved)
    if aof:
        c.must('DEBUG', 'LOADAOF')
        exact(c, keys, [1, rivals+1])
    return [reply, sorted(tail)]


def combined(c, port, keys, call, command, oracle, mode, seed=None):
    held_keys = pair(c, 'at412:combined-held', oracle)
    c.must('MSET', held_keys[0], 'w', held_keys[1], 'w')
    # 1.1: a cold EVAL/EVALSHA/FCALL of READ claims first and takes no cut slot; the read-only
    # form keeps the optimistic READ, its slot and the FIFO.
    held_call = ro_invocation(c, command, held_keys, READ)
    holders = [Conn('127.0.0.1', port, timeout=5) for _ in range(4*(8 if mode == '1s' else 6)+1)]
    before = stats(c)
    def during():
        c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 800000)
        for h in holders:
            h.send(*held_call)
        wait(lambda: stats(c)['script_crossshard_window_waits'] > before['script_crossshard_window_waits'],
             'combined FIFO window never opened', .2)
        assert stats(c)['atomic_inflight'] > 4, 'combined run did not hold >4 cuts'
        c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 30000)
    try:
        if oracle:
            for h in holders:
                h.send(*held_call)
        result = conflicts(c, port, keys, call, oracle, during=None if oracle else during, seed=seed)
        held = [h.read() for h in holders]
        assert all(r == [b'w', b'w'] for r in held), ('read-only holders', held)
        return result
    finally:
        for h in holders:
            h.close()


def window(c, port, keys, call, oracle, mode, mget=False):
    c.must('MSET', keys[0], 'w', keys[1], 'w')
    count = 4 if mget else 4 * (8 if mode == '1s' else 6) + 1
    clients = [Conn('127.0.0.1', port, timeout=5) for _ in range(count)]
    bypass = None
    try:
        ids = {x.must('CLIENT', 'ID') for x in clients} if mget else set()
        if not mget and not oracle:
            # 1.1 retired "a writing script queues for a cut slot": it claims first and takes no
            # slot. The replacement is proven on the IO with the most read-only members (more
            # than its four slots, by pigeonhole): a writer there answers before any of them.
            ios = [x.must('DEBUG', 'IO-THREAD') for x in clients]
            busiest = max(set(ios), key=ios.count)
            members = [x for x, io in zip(clients, ios) if io == busiest]
            # Hold the misses until one lands on the busiest IO: balanced accept (1.1.1
            # default) never places a new connection above the minimum, so closing them
            # would never reach it. They are closed before the window runs.
            spare = []
            try:
                for _ in range(256):
                    candidate = Conn('127.0.0.1', port, timeout=5)
                    if candidate.must('DEBUG', 'IO-THREAD') == busiest:
                        bypass = candidate
                        break
                    spare.append(candidate)
            finally:
                for candidate in spare:
                    candidate.close()
            assert bypass is not None and len(members) > 4, ('no saturated IO for the bypass writer', ios)
            bypass_keys = pair(c, 'at412:T2-bypass', oracle)
            c.must('MSET', bypass_keys[0], 0, bypass_keys[1], 0)
        before = stats(c)
        if not oracle:
            c.must('DEBUG', 'ATOMIC-FANOUT-DEFER' if mget else 'SCRIPT-STAGE-DEFER', 500000)
        begin = time.monotonic()
        for client in clients:
            client.send(*(('MGET', *keys) if mget else call))
        if bypass is not None:
            wait(lambda: stats(c)['script_crossshard_window_waits'] > before['script_crossshard_window_waits'],
                 'FIFO never queued before the bypass writer')
            mark = stats(c)
            wrote = bypass.cmd('EVAL', WRITE, 2, *bypass_keys)
            replied = len(members) - sum(pending(x) for x in members)
            assert wrote == [1, 1], ('bypass writer', wrote)
            assert replied == 0, ('the bypass writer waited for a cut slot: read-only members of its IO '
                                  'answered first', replied, len(members))
            started = stats(c)['script_claim_first_starts'] - mark['script_claim_first_starts']
            assert started == 1, ('the bypass writer did not claim first', started)
        if mget:
            if not oracle:
                def consumed():
                    rows = [dict(part.split(b'=', 1) for part in line.split())
                            for line in c.must('CLIENT', 'LIST').splitlines()]
                    held = [r for r in rows if int(r[b'id']) in ids and
                            r[b'cmd'] == b'mget' and r[b'qbuf'] == b'0']
                    return len(held) == 4
                # Four consumed fan-out frames in the single IO, each still
                # parked, prove four registrations at atomic 0 AND atomic 1.
                # atomic_fanout_cuts intentionally counts only atomic-OFF cuts.
                wait(consumed, 'four MGET frames were not admitted')
                assert not any(select.select([x.sock], [], [], 0)[0] for x in clients), 'MGET park missed'
            # The script must return while all four MGETs remain parked.
            assert c.must(*call) == [b'w', b'w']
            if not oracle:
                assert not any(select.select([x.sock], [], [], 0)[0] for x in clients), 'script waited for MGET'
        replies = [x.read() for x in clients]
        assert all(x == [b'w', b'w'] for x in replies), replies
        elapsed = time.monotonic()-begin
        assert elapsed < ((count+3)//4+1)*.5+2, ('FIFO completion bound exceeded', round(elapsed, 3))
        if not oracle:
            c.must('DEBUG', 'ATOMIC-FANOUT-DEFER' if mget else 'SCRIPT-STAGE-DEFER', 0)
            if not mget:
                after = stats(c)
                moved = {k: after.get(k, 0) - before.get(k, 0) for k in (
                    'script_crossshard_window_waits', 'script_claim_first_starts',
                    'script_readonly_hint_uses', 'script_crossshard_window_refusals')}
                assert moved['script_crossshard_window_waits'] > 0, ('FIFO never queued', moved)
                # T2 sends the read-only form: never claims, never consults a hint, never refused
                # (the one claim-first start is the bypass writer).
                assert moved['script_claim_first_starts'] == 1 and moved['script_readonly_hint_uses'] == \
                    moved['script_crossshard_window_refusals'] == 0, ('read-only window path', moved)
        return len(replies)
    finally:
        for x in clients:
            x.close()
        if bypass is not None:
            bypass.close()


def partial(c, port, keys, call, oracle, seed=None, hinted_call=None):
    """T4: a parked APPLY never exposes the lead candidate (GET keys[0] stays 0).
    v1.0 schedule, kept on the stale-hint form (`seed`, `hinted_call`): the optimistic APPLY is
    parked, a rival INCR of keys[1] lands (1), cancels the optimistic APPLY and the script
    escalates and re-runs: [1,2]. 1.1 claim-first schedule (`call`): the rival INCR meets the
    script's claims and waits; the script answers [1,1] first, the rival then 2. Both end [1,2]."""
    c.must('MSET', keys[0], 0, keys[1], 0)
    with contextlib.closing(Conn('127.0.0.1', port, timeout=5)) as script:
        seeded = script.must(*seed)
        assert seeded == [b'0', b'0'], ('hint seed', seeded)
        before = stats(c)
        if oracle:
            assert (got := c.must('INCR', keys[1])) == 1, ('T4 rival INCR (oracle)', got)
            reply = script.must(*hinted_call)
        else:
            c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 250000)
            script.send(*hinted_call)
            optimistic(c, before, 'T4 optimistic')
            wait(lambda: stats(c)['script_apply_owner_tasks'] > before['script_apply_owner_tasks'],
                 'lead APPLY did not install')
            assert pending(script), 'optimistic script replied before its parked APPLY'
            visible = c.must('GET', keys[0])
            assert visible == b'0', ('partial candidate visible', visible)
            rival = c.must('INCR', keys[1])
            assert rival == 1, ('rival INCR beside the optimistic APPLY', rival)
            reply = script.read()
            c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 0)
            escalations = stats(c)['script_escalations'] - before.get('script_escalations', 0)
            assert escalations == 1, ('the optimistic APPLY did not escalate', escalations)
        assert reply == [1, 2], ('optimistic reply', reply)
    exact(c, keys, [1, 2])
    optimistic_result = reply
    c.must('MSET', keys[0], 0, keys[1], 0)
    with contextlib.closing(Conn('127.0.0.1', port, timeout=5)) as script, \
         contextlib.closing(Conn('127.0.0.1', port, timeout=5)) as rival:
        if oracle:
            reply = script.must(*call)
            later = rival.must('INCR', keys[1])
        else:
            before = stats(c)
            c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 250000)
            try:
                script.send(*call)
                claim_first(c, before, 'T4 claim-first')
                wait(lambda: stats(c)['script_apply_owner_tasks'] > before['script_apply_owner_tasks'],
                     'claim-first lead APPLY did not install')
            finally:
                c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 0)
            armed = stats(c)
            assert pending(script), 'claim-first script replied before its parked APPLY'
            visible = c.must('GET', keys[0])
            assert visible == b'0', ('partial candidate visible', visible)
            rival.send('INCR', keys[1])
            wait(lambda: stats(c)['atomic_txn_writer_waits'] > armed['atomic_txn_writer_waits'],
                 'rival never met the claim-first claims')
            reply = script.read()
            later = rival.read()
            after = stats(c)
            assert after['script_escalations'] == before['script_escalations'], 'claim-first script escalated'
        assert reply == [1, 1], ('claim-first reply', reply)
        assert later == 2, ('rival after the claim-first script', later)
    exact(c, keys, [1, 2])
    return dict(optimistic=optimistic_result, claim_first=[reply, later])


def bgsave_done(c, label):
    wait(lambda: b'rdb_bgsave_in_progress:0' in c.must('INFO', 'persistence'), label + ' BGSAVE did not finish', 10)
    assert b'rdb_last_bgsave_status:ok' in c.must('INFO', 'persistence'), label + ' BGSAVE failed'


def save(c, port, keys, call, oracle, seed=None, hinted_call=None):
    """T11a, single-IO boot: the one IO thread runs the snapshot drain, so nothing that needs
    that IO can close an apply window while it spins.
    S1: SAVE while a script is parked at READ. The script reaches Final on an EX; only the
        owner-side window close at Final lets the drain end (PRE: SAVE never returns).
    H2: BGSAVE while a forced-escalation script, parked at READ, has met a rival write. It
        hands off at that conflict; only the EX-side window close at the hand-off lets the drain
        end, and E redispatches from the IO lane after the snapshot barrier clears.
    1.1: S1 and H2 keep that schedule on the stale-hint form (an optimistic READ park). The
    claim-first analogues follow. H2c: BGSAVE while a claim-first script waits at PLACE behind an
    older EXEC (TXN-PLACE-DEFER); the EXEC wounds it, the hand-off closes its window on the EX and
    it redispatches after the barrier. S1c (last: it needs the single IO): SAVE while a
    claim-first script waits at PLACE behind a claim-first holder parked at APPLY; in split mode
    its Lua RUN is owed to the very IO that runs the drain."""
    c.must('MSET', keys[0], 0, keys[1], 0)
    with contextlib.closing(Conn('127.0.0.1', port, timeout=4)) as script:
        seeded = script.must(*seed)
        assert seeded == [b'0', b'0'], ('hint seed', seeded)
        before = stats(c)
        if not oracle:
            c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 250000)
        script.send(*hinted_call)
        if not oracle:
            optimistic(c, before, 'S1')
            wait(lambda: stats(c)['script_stage_owner_tasks'] > before['script_stage_owner_tasks'],
                 'S1 stage window never opened')
            assert pending(script), 'S1 script finished before SAVE'
        assert (got := c.must('SAVE')) == b'OK', ('S1 SAVE', got)
        reply = script.read()
        assert reply == [1, 1], ('S1 reply', reply)
        if not oracle:
            c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 0)
    exact(c, keys, [1, 1])
    with contextlib.closing(Conn('127.0.0.1', port, timeout=4)) as script, \
         contextlib.closing(Conn('127.0.0.1', port, timeout=4)) as rival:
        seeded = script.must(*seed)
        assert seeded == [b'1', b'1'], ('hint seed', seeded)
        if oracle:
            assert (got := rival.must('INCR', keys[1])) == 2, ('H2 rival INCR (oracle)', got)
            assert (got := c.must('BGSAVE')) == b'Background saving started', ('H2 BGSAVE (oracle)', got)
            assert (got := script.must(*hinted_call)) == [2, 3], ('H2 reply (oracle)', got)
        else:
            before = stats(c)
            c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 250000)
            c.must('DEBUG', 'SCRIPT-ESCALATE-FORCE', 1)
            script.send(*hinted_call)
            optimistic(c, before, 'H2')
            wait(lambda: stats(c)['script_stage_owner_tasks'] > before['script_stage_owner_tasks'],
                 'H2 stage window never opened')
            got = rival.must('INCR', keys[1])
            assert got == 2, ('H2 rival INCR inside the READ park', got)
            assert (got := c.must('BGSAVE')) == b'Background saving started', ('H2 BGSAVE', got)
            reply = script.read()
            assert reply == [2, 3], ('H2 reply', reply)
            after = stats(c)
            assert after['script_escalations'] == before['script_escalations']+1, 'H2 hand-off did not happen'
            c.must('DEBUG', 'SCRIPT-ESCALATE-FORCE', 0)
            c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 0)
        bgsave_done(c, 'H2')
    exact(c, keys, [2, 3])
    c.must('MSET', keys[0], 0, keys[1], 0)
    with contextlib.closing(Conn('127.0.0.1', port, timeout=4)) as ex, \
         contextlib.closing(Conn('127.0.0.1', port, timeout=4)) as script:
        if oracle:
            h2c = [transaction(ex, [('INCR', keys[0]), ('INCR', keys[1])])]
            assert (got := c.must('BGSAVE')) == b'Background saving started', ('H2c BGSAVE (oracle)', got)
            h2c.append(script.must(*call))
        else:
            before = stats(c)
            c.must('DEBUG', 'TXN-PLACE-DEFER', 1000000)  # one-shot: this EXEC's keys[1] placement
            ex.raw(encode('MULTI') + encode('INCR', keys[0]) + encode('INCR', keys[1]) + encode('EXEC'))
            assert [ex.read() for _ in range(3)] == [b'OK', b'QUEUED', b'QUEUED']
            await_exec_parked(c, before)
            script.send(*call)
            claim_first(c, before, 'H2c')
            wait(lambda: stats(c)['atomic_txn_place_waits'] > before['atomic_txn_place_waits'],
                 'H2c script never waited behind the EXEC')
            assert pending(script) and pending(ex), 'H2c window closed before BGSAVE'
            assert (got := c.must('BGSAVE')) == b'Background saving started', ('H2c BGSAVE', got)
            h2c = [ex.read(), script.read()]
            after = stats(c)
            wounds = {k: after[k] - before[k] for k in ('atomic_group_wounds', 'script_onewave_wounds')}
            assert wounds == dict(atomic_group_wounds=1, script_onewave_wounds=1), ('H2c wound hand-off', wounds)
        assert h2c == [[1, 1], [2, 2]], ('H2c replies', h2c)
        bgsave_done(c, 'H2c')
    exact(c, keys, [2, 2])
    c.must('MSET', keys[0], 0, keys[1], 0)
    with contextlib.closing(Conn('127.0.0.1', port, timeout=4)) as holder, \
         contextlib.closing(Conn('127.0.0.1', port, timeout=4)) as script:
        if oracle:
            s1c = [holder.must(*call)]
            assert (got := c.must('SAVE')) == b'OK', ('S1c SAVE (oracle)', got)
            s1c.append(script.must(*call))
        else:
            before = stats(c)
            c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 500000)
            try:
                holder.send(*call)
                claim_first(c, before, 'S1c holder')
                wait(lambda: stats(c)['script_apply_owner_tasks'] > before['script_apply_owner_tasks'],
                     'S1c holder APPLY park never opened')
            finally:
                c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 0)
            mid = stats(c)
            script.send(*call)
            claim_first(c, mid, 'S1c')
            wait(lambda: stats(c)['atomic_txn_place_waits'] > mid['atomic_txn_place_waits'],
                 'S1c script never waited at PLACE behind the holder')
            assert pending(holder) and pending(script), 'S1c window closed before SAVE'
            c.sock.settimeout(10)
            try:
                saved = c.must('SAVE')
            except TimeoutError:
                raise AssertionError('S1c: SAVE did not return in 10 s while a claim-first script '
                                     'owed its Lua RUN to the draining IO') from None
            c.sock.settimeout(4)
            assert saved == b'OK', ('S1c SAVE', saved)
            s1c = [holder.read(), script.read()]
        assert s1c == [[1, 1], [2, 2]], ('S1c replies', s1c)
    exact(c, keys, [2, 2])
    return [[1, 1], [2, 3], h2c, s1c]


def stall_info(port):
    """Print the counters that locate a stall, from a fresh connection: a snapshot and the
    deltas over one second (which waits are still being polled), then return. A connection on
    the stalled thread cannot answer, so up to eight connections are tried."""
    def sample(probe):
        out = {}
        for line in probe.must('INFO', 'everything').decode(errors='replace').splitlines():
            key, _, value = line.partition(':')
            if value.lstrip('-').isdigit():
                out[key] = int(value)
        return out
    for attempt in range(8):
        try:
            with contextlib.closing(Conn('127.0.0.1', port, timeout=1)) as probe:
                first = sample(probe)
                time.sleep(1)
                second = sample(probe)
            keep = ('atomic_', 'script_', 'rdb_', 'snapshot', 'multi_', 'txn_')
            print('STALL-INFO', json.dumps({k: v for k, v in second.items() if k.startswith(keep) and v}), flush=True)
            print('STALL-DELTA', json.dumps({k: second[k]-first.get(k, 0) for k in second
                                            if second[k] != first.get(k, 0)}), flush=True)
            return
        except Exception as e:
            print('STALL-INFO attempt', attempt, repr(e), flush=True)


def snapshot_batches(c, port, keys, call, oracle, seed=None, claim_keys=None, claim_call=None):
    """T11b: finish each forced-conflict batch before the next BGSAVE cut.

    Continuous unit traffic across repeated cuts hits the independently reproduced
    SNAP-STORM-1. T11a owns the live SAVE/hand-off overlap; this row checks exact
    script replies and persisted data across repeated, quiescent BGSAVEs.
    The original storm remains in `git show v1.0:tools/archive/tests/at412_diagnostics.py`, outside the gate.
    1.1: each batch runs the nine-conflict schedule on the stale-hint form (`seed`, `call`) and
    the claim-first schedule (`claim_keys`, `claim_call`); both pairs are persisted and restored.
    """
    replies = []
    for _ in range(3):
        replies.append(conflicts(c, port, keys, call, oracle, seed=seed))
        replies.append(claimed(c, port, claim_keys, claim_call, oracle))
        if not oracle:
            wait(lambda: stats(c)['atomic_inflight'] == 0, 'snapshot batch did not drain', 6)
            settle(c)
        assert (got := c.must('BGSAVE')) == b'Background saving started', ('T11b BGSAVE', got)
        bgsave_done(c, 'T11b')
        assert (got := c.must('DEBUG', 'RELOAD')) == b'OK', ('T11b DEBUG RELOAD', got)
        exact(c, keys, [1, 11])
        exact(c, claim_keys, [1, 10])
    return dict(replies=replies, saves=3, restored=[[1, 11], [1, 10]])


class WoundNotObserved(AssertionError):
    """T6's contention window never opened on this fresh boot: no group wound occurred."""


class BlindWindowNotOpened(AssertionError):
    """T9's blind restart window never opened on this fresh boot in five checked rounds."""


def storm(c, port, keys, call, oracle, seconds=30, bgsave=False, flip=False, refusals=None):
    c.must('MSET', keys[0], 0, keys[1], 0)
    before = stats(c)
    start = threading.Barrier(21)
    stop = threading.Event()
    counts = [0]*20
    attempts = [0]*20
    errors = []
    # Diagnostic only (never set by the gate): AT412_STORM_MIX=scripts,execs,writers selects
    # which worker classes run; idle workers just wait at the barrier and count nothing.
    # T10: a connection that ever ran MULTI keeps a session and is never transferable
    # (migration_protocol_idle; PRE identical), so FLIP would refuse every attempt. The FLIP
    # storm therefore runs the scripts and plain writers only.
    mix = set(os.environ.get('AT412_STORM_MIX',
                             'scripts,writers' if flip else 'scripts,execs,writers').split(','))
    # Open T6 with three of the real storm workers. The older EXEC holds keys[0]
    # while its keys[1] placement is deferred (one-shot TXN-PLACE-DEFER). 1.1: the
    # younger script claims first: it places keys[1], waits for the EXEC on keys[0]
    # and must be wounded when the older EXEC resumes (v1.0 needed a forced
    # escalation to reach that state). A plain writer then meets the script's claim
    # on keys[1]. These first operations use the normal counts/attempts and
    # exact-value oracle. PRE refusal controls, BGSAVE, and FLIP/diagnostic mixes
    # retain their schedule.
    arm_wound = (not oracle and refusals is None and not flip and not bgsave and
                 mix == {'scripts', 'execs', 'writers'})
    first_start = {i: threading.Event() for i in (0, 8, 17)} if arm_wound else {}
    first_done = {i: threading.Event() for i in first_start}
    storm_ready = threading.Event() if arm_wound else None
    opening_wounds = opening_script_wounds = 0
    exec_seen = None
    if arm_wound:
        c.must('DEBUG', 'TXN-PLACE-DEFER', 2000000)
        first_start[8].set()
    def enabled(i):
        return ('scripts' if i < 8 else 'execs' if i < 16 else 'writers') in mix
    def worker(i):
        try:
            # V16: an observed five-second freeze must exceed the client deadline.
            with contextlib.closing(Conn('127.0.0.1', port, timeout=4 if flip else 5)) as client:
                start.wait(timeout=10)
                if arm_wound:
                    assert first_start.get(i, storm_ready).wait(5), 'wound opening did not start'
                while not stop.is_set() and enabled(i):
                    # Keep issuing verified work while the controller transfers clients.
                    attempts[i] += 1
                    if i < 8:
                        reply = client.cmd(*call)
                        if isinstance(reply, RespError) and refusals is not None and (
                                str(reply).startswith('TRYAGAIN Cross-shard') or
                                str(reply).startswith('BUSY Cross-shard')):
                            refusals[0] += 1  # PRE control only: no write happened
                            continue
                        assert isinstance(reply, list) and len(reply) == 2, reply
                    elif i < 16:
                        if i >= 12:
                            client.must('WATCH', *keys)
                        client.raw(encode('MULTI') + encode('INCR', keys[0]) +
                                   encode('INCR', keys[1]) + encode('EXEC'))
                        assert [client.read() for _ in range(3)] == [b'OK', b'QUEUED', b'QUEUED']
                        reply = client.read()
                        if i >= 12 and reply is None:
                            continue
                        assert isinstance(reply, list) and len(reply) == 2, reply
                    else:
                        client.must('INCR', keys[(i-16)%2])
                    counts[i] += 1
                    if i in first_done and attempts[i] == 1:
                        first_done[i].set()
                        assert storm_ready.wait(5), 'wound opening did not finish'
        except Exception as e:
            errors.append(repr(e))
            stop.set()
    threads = [threading.Thread(target=worker, args=(i,)) for i in range(20)]
    for t in threads:
        t.start()
    start.wait(timeout=10)
    deadline = time.monotonic() + seconds
    next_flip = time.monotonic()+1
    flips = saves = 0
    flip_target = [4]
    flip_seconds = []
    flipper = Conn('127.0.0.1', port, timeout=4) if flip and not oracle else None
    try:
        if arm_wound:
            opening_deadline = time.monotonic() + 4
        while time.monotonic() < deadline and not stop.is_set():
            now = time.monotonic()
            try:
                assert (got := c.must('PING')) == b'PONG', ('storm PING', got)
            except TimeoutError:
                stall_info(port)
                raise
            assert time.monotonic()-now < 1, 'PING stalled'
            if arm_wound and not storm_ready.is_set():
                # PING must also cover the wound and its deliberately parked
                # owners, so advance the opening without blocking this loop.
                if not first_start[0].is_set():
                    s = stats(c)
                    # The EXEC is parked (see await_exec_parked): dispatched at least one loop
                    # pass ago, so it placed keys[0], and its deferred keys[1] placement pending.
                    if s['atomic_txn_attempts'] > before['atomic_txn_attempts']:
                        exec_seen = exec_seen or time.monotonic()
                        if time.monotonic() - exec_seen >= .05:
                            executed = s['atomic_txn_executed'] - before['atomic_txn_executed']
                            assert executed == 0, ('the deferred EXEC executed before the opening', executed)
                            first_start[0].set()
                elif not first_start[17].is_set():
                    s = stats(c)
                    # The claim-first script placed keys[1] and waits for the EXEC on keys[0].
                    if (s['script_claim_first_starts'] > before['script_claim_first_starts'] and
                            s['atomic_txn_place_waits'] > before['atomic_txn_place_waits']):
                        first_start[17].set()
                elif all(event.is_set() for event in first_done.values()):
                    s = stats(c)
                    opening_wounds = s['atomic_group_wounds'] - before['atomic_group_wounds']
                    opening_script_wounds = s['script_onewave_wounds'] - before['script_onewave_wounds']
                    c.must('DEBUG', 'TXN-PLACE-DEFER', 0)
                    storm_ready.set()
                assert storm_ready.is_set() or time.monotonic() < opening_deadline, \
                    'wound opening workers did not finish'
            if bgsave:
                try:
                    reply = c.cmd('BGSAVE')
                except TimeoutError:
                    stall_info(port)
                    raise
                assert reply == b'Background saving started' or (
                    isinstance(reply, RespError) and 'Background save already in progress' in str(reply)), reply
                saves += reply == b'Background saving started'
            if flip and time.monotonic() >= next_flip:
                io = flip_target[0]
                if oracle:
                    flips += 1
                else:
                    # A valid shape must finish while producers remain active.
                    began = time.monotonic()
                    try:
                        reply = flipper.cmd('FLIP', io, 8-io)
                    except TimeoutError:
                        stall_info(port)
                        raise
                    flip_seconds.append(round(time.monotonic()-began, 3))
                    if reply == b'OK':
                        flips += 1
                        flip_target[0] = 6 if io == 4 else 4  # move only after a real change
                    else:
                        assert isinstance(reply, RespError), reply
                        raise AssertionError(('V16 valid FLIP refused', str(reply)))
                next_flip += 1
            time.sleep(.1)
    finally:
        stop.set()
        if arm_wound:
            storm_ready.set()
            for event in first_start.values():
                event.set()
        for t in threads:
            t.join(timeout=16 if flip else 6)
    if errors or any(t.is_alive() for t in threads):
        stall_info(port)
        if flip:
            print('FLIP-LOG', json.dumps(dict(flips=flips, seconds=flip_seconds)), flush=True)
    assert not any(t.is_alive() for t in threads), 'storm workers stuck'
    assert not errors, errors
    both = sum(counts[:16])
    exact(c, keys, [both+sum(counts[16::2]), both+sum(counts[17::2])])
    if mix == {'scripts', 'execs', 'writers'}:
        assert all(attempts) and all(counts[:12]) and all(counts[16:]), (counts, attempts)
    elif mix == {'scripts', 'writers'} and flip:
        assert all(counts[:8]) and all(counts[16:]), (counts, attempts)
    if bgsave:
        assert saves > 0, 'no BGSAVE started'
        wait(lambda: b'rdb_bgsave_in_progress:0' in c.must('INFO', 'persistence'), 'BGSAVE did not finish', 10)
        assert b'rdb_last_bgsave_status:ok' in c.must('INFO', 'persistence')
    if not oracle and (mix == {'scripts', 'execs', 'writers'} or flip):
        after = stats(c)
        if refusals is None and not flip:  # PRE controls have no escalated units to wound
            if after['atomic_group_wounds'] <= before['atomic_group_wounds']:
                raise WoundNotObserved('no group wound observed')
            if arm_wound and opening_wounds == 0:
                raise WoundNotObserved('no group wound during the directed opening')
            if arm_wound and opening_script_wounds == 0:
                raise WoundNotObserved('the directed opening wounded no claim-first script',
                                       opening_wounds, opening_script_wounds)
        if refusals is None and flip:
            # 1.1: every storm script claims its keys first (v1.0 reached claims by escalating),
            # so each script commit during the FLIPs is a claim-first commit.
            committed = after.get('script_claim_first_commits', 0) - before.get('script_claim_first_commits', 0)
            escalated = after.get('script_escalations', 0) - before.get('script_escalations', 0)
            assert committed == sum(counts[:8]) > 0 and escalated == 0, (
                'FLIP storm scripts not all claim-first (commits, script replies, escalations)',
                committed, sum(counts[:8]), escalated)
        if flip:
            flip_delta = {k: after.get(k, 0)-before.get(k, 0) for k in after if k.startswith('flip_')}
            # The completed/transfer counters witness an actual ownership change.
            assert flips > 0 and after['flip_completed'] >= before['flip_completed']+flips, (flip_delta, flips, flip_seconds)
            assert after['flip_clients_transferred'] > before['flip_clients_transferred'], ('no client transferred', flip_delta)
    if flipper:
        flipper.close()
    return dict(counts=counts, attempts=attempts, flips=flips, saves=saves,
                flip_max_seconds=max(flip_seconds, default=0),
                **(dict(opening_wounds=opening_wounds, opening_script_wounds=opening_script_wounds,
                        wounds=after['atomic_group_wounds']-before['atomic_group_wounds'])
                   if arm_wound else {}),
                **(dict(claim_first_commits=after.get('script_claim_first_commits', 0) -
                        before.get('script_claim_first_commits', 0)) if flip and not oracle else {}),
                **({} if refusals is None else dict(pre_control_refusals=refusals[0])))


def transaction(c, commands):
    c.raw(encode('MULTI') + b''.join(encode(*cmd) for cmd in commands) + encode('EXEC'))
    assert (got := c.read()) == b'OK', ('MULTI', got)
    for _ in commands:
        assert (got := c.read()) == b'QUEUED', ('QUEUED', got)
    return c.read()


def parallel(port, workers, timeout=25):
    errors = []
    def run(fn):
        try:
            with contextlib.closing(Conn('127.0.0.1', port, timeout=6)) as conn:
                fn(conn)
        except Exception:
            errors.append(traceback.format_exc())
    threads = [threading.Thread(target=run, args=(f,), daemon=True) for f in workers]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join(timeout)
    assert not any(t.is_alive() for t in threads), 'concurrent actors exceeded bound'
    assert not errors, errors


class ContentionNotObserved(AssertionError):
    """T8's opposite-order scripts never met each other's claims on this fresh boot."""


def opposite(c, port, keys, call, oracle):
    """T8: two connections each run 40 writing scripts over the same pair in opposite key orders;
    wound-wait must order them with no deadlock and no lost update: exact [80,80].
    1.1: every call claims first (v1.0 forced escalation to get claims), so the witness is that
    the two orders met: a claim wait (atomic_txn_place_waits) or a wound between them."""
    c.must('MSET', keys[0], 0, keys[1], 0)
    before = stats(c)
    counts = [0, 0]
    def actor(i):
        ordered = call[:3] + tuple(keys if i == 0 else keys[::-1])
        def run(conn):
            for _ in range(40):
                reply = conn.must(*ordered)
                assert isinstance(reply, list) and len(reply) == 2, reply
                counts[i] += 1
        return run
    parallel(port, [actor(0), actor(1)])
    exact(c, keys, [80, 80])
    assert counts == [40, 40], counts
    if not oracle:
        after = stats(c)
        moved = {k: after[k] - before[k] for k in (
            'script_claim_first_starts', 'script_claim_first_commits', 'script_escalations',
            'atomic_txn_place_waits', 'atomic_group_wounds')}
        assert moved['script_claim_first_commits'] == 80 and moved['script_claim_first_starts'] >= 80 \
            and moved['script_escalations'] == 0, ('T8 calls not all claim-first', moved)
        if moved['atomic_txn_place_waits'] + moved['atomic_group_wounds'] == 0:
            raise ContentionNotObserved('opposite-order scripts never met each other', moved)
        return dict(counts=counts, place_waits=moved['atomic_txn_place_waits'],
                    wounds=moved['atomic_group_wounds'])
    return dict(counts=counts)


def blind(c, port, keys, command, oracle, atomic=1):
    """T9: writing scripts against blind MSET groups. Four script and four MSET connections race;
    every round must leave one whole generation and no refusal. A blind restart needs a script's
    placement to cross an MSET group that is still pending, which no hook can park without
    touching MSET's path, so rounds repeat (each one fully checked) until the counter moves, at
    most five times.
    1.1: the scripts claim first and apply the blind-group rule at PLACE (a completing group is
    waited for, a crossing one restarts the script: script_onewave_blind_restarts). MSET is a
    blind group at atomic 1. At atomic 0 it is one only while some optimistic script holds PINs
    (xshard_prepare's script guard): v1.0's escalated scripts pinned before they escalated,
    claim-first scripts never pin. The atomic-0 legs therefore park a read-only script (_RO form)
    at READ across each round and prove its PINs were still live when the round ended."""
    call = invocation(c, command, keys,
        "for i=1,#KEYS do redis.call('SET',KEYS[i],ARGV[1]) end return 1")
    pin_keys = pair(c, 'at412:T9-pins', oracle) if not oracle and atomic == 0 else None
    pin_call = ro_invocation(c, command, pin_keys, READ) if pin_keys else None
    before = stats(c)
    def script(conn):
        for _ in range(100):
            assert (got := conn.must(*call, 'S')) == 1, ('T9 script reply', got)
    def writer(conn):
        for _ in range(100):
            assert (got := conn.must('MSET', keys[0], 'M', keys[1], 'M')) == b'OK', ('T9 MSET reply', got)
    def live_pins():
        s = stats(c)
        return s['script_keys_armed'] - s['script_keys_released']
    rounds = 0
    while True:
        rounds += 1
        holder = None
        if pin_call:
            c.must('MSET', pin_keys[0], 'p', pin_keys[1], 'p')
            armed = stats(c)
            c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 1000000)
            holder = Conn('127.0.0.1', port, timeout=5)
            try:
                holder.send(*pin_call)
                wait(lambda: live_pins() > 0 and
                     stats(c)['script_stage_owner_tasks'] > armed['script_stage_owner_tasks'],
                     'T9 PIN holder never parked at READ')
            finally:
                c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 0)
        try:
            parallel(port, [script]*4 + [writer]*4, timeout=60)
            if holder:
                held_until_end = pending(holder) and live_pins() > 0
        finally:
            if holder:
                held = holder.read()
                holder.close()
        if holder:
            assert held == [b'p', b'p'], ('T9 PIN holder', held)
            if not held_until_end:
                raise BlindWindowNotOpened('T9 PIN holder released before the round ended', rounds)
        result = c.must('MGET', *keys)
        assert result in ([b'S', b'S'], [b'M', b'M']), ('torn generation', result)
        if oracle:
            break
        after = stats(c)
        if after['atomic_txn_blind_restarts'] > before['atomic_txn_blind_restarts']:
            break
        if rounds >= 5:
            raise BlindWindowNotOpened('blind restart window never opened in five checked rounds')
    if oracle:
        return dict(values=[v.decode() for v in result])
    after = stats(c)
    moved = {k: after[k] - before[k] for k in (
        'atomic_txn_blind_restarts', 'script_onewave_blind_restarts', 'script_claim_first_commits',
        'script_escalations', 'atomic_group_wounds')}
    assert moved['script_onewave_blind_restarts'] > 0, ('no claim-first script restarted', moved)
    assert moved['script_claim_first_commits'] == 400*rounds and moved['script_escalations'] == 0, (
        'T9 scripts not all claim-first', rounds, moved)
    return dict(rounds=rounds, pins=bool(pin_call), **moved)


def crowded(c, port, keys, call, oracle):
    """T13: more than 64 units wait on one key pair at once.
    1.1: E0 claims first and is parked at APPLY (SCRIPT-APPLY-DEFER), so it executes with started
    Write claims on both keys; a rival INCR of keys[1] waits for it. 128 claim-first scripts then
    queue behind E0 at PLACE, with 32 EXECs and 8 INCR writers. (v1.0 reached that state by
    escalating E0 at a rival conflict and forcing the 128 scripts to escalate; the rival INCR now
    waits and lands after E0.) SCRIPT-ESCALATE-FORCE only arms the claim-queue observation
    (script_waiters_peak) for waiting claim-first scripts.
    The constant-time witness (registry visits per placement flat from 16 to 128 waiters) is
    the serverless at412-owner fixture on the same production placement code."""
    k0, k1 = keys
    c.must('MSET', k0, 0, k1, 0)
    holder = Conn('127.0.0.1', port, timeout=10)
    rival = Conn('127.0.0.1', port, timeout=10)
    clients = [Conn('127.0.0.1', port, timeout=10) for _ in range(168)]
    scripts, execs, writers = clients[:128], clients[128:160], clients[160:]
    try:
        if oracle:
            assert (got := holder.must(*call)) == [1, 1], ('E0 reply (oracle)', got)
            assert (got := rival.must('INCR', k1)) == 2, ('rival INCR after E0 (oracle)', got)
        else:
            before = stats(c)
            c.must('DEBUG', 'SCRIPT-ESCALATE-FORCE', 1)
            c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 2500000)
            try:
                holder.send(*call)
                claim_first(c, before, 'E0')
                wait(lambda: stats(c)['script_apply_owner_tasks'] > before['script_apply_owner_tasks'],
                     'E0 claim-first APPLY park never opened')
            finally:
                c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 0)
            armed = stats(c)
            rival.send('INCR', k1)
            wait(lambda: stats(c)['atomic_txn_writer_waits'] > armed['atomic_txn_writer_waits'],
                 'rival INCR never met E0 claims')
        for x in scripts:
            x.send(*call)
        for x in execs:
            x.raw(encode('MULTI')+encode('INCR', k0)+encode('INCR', k1)+encode('EXEC'))
        for i, x in enumerate(writers):
            x.send('INCR', keys[i % 2])
        peak = 0
        if not oracle:
            wait(lambda: stats(c).get('script_waiters_peak', 0) > 64,
                 'never had >64 simultaneous waiters', 2)
            peak = stats(c)['script_waiters_peak']
            assert pending(holder), 'E0 decided before >64 waiters queued behind it'
            now = time.monotonic()
            assert c.must('PING') == b'PONG' and time.monotonic()-now < 1, 'PING stalled'
            e0 = holder.read()
            assert e0 == [1, 1], ('E0 reply', e0)
            later = rival.read()
            assert later == 2, ('rival INCR after E0', later)
        for x in scripts:
            r = x.read()
            assert isinstance(r, list) and len(r) == 2 and all(isinstance(v, int) for v in r), r
        for x in execs:
            assert [x.read() for _ in range(3)] == [b'OK', b'QUEUED', b'QUEUED']
            r = x.read()
            assert isinstance(r, list) and len(r) == 2 and all(isinstance(v, int) for v in r), r
        for x in writers:
            assert isinstance(got := x.read(), int), ('T13 writer reply', got)
        exact(c, keys, [1+128+32+4, 2+128+32+4])
        committed = 0
        if not oracle:
            c.must('DEBUG', 'SCRIPT-ESCALATE-FORCE', 0)
            after = stats(c)
            committed = after['script_claim_first_commits'] - before['script_claim_first_commits']
            escalated = after['script_escalations'] - before['script_escalations']
            assert committed == 129 and escalated == 0, (
                'E0 and the 128 queued scripts not all claim-first (commits, escalations)', committed, escalated)
        return dict(scripts=128, execs=32, writers=8, peak=peak, claim_first_commits=committed)
    finally:
        holder.close()
        rival.close()
        for x in clients:
            x.close()


def same_shard(c, key, oracle):
    if oracle:
        return key+':peer'
    sid = c.must('DEBUG', 'SHARDS', key)[0][0]
    for n in range(1000):
        candidate = f'{key}:peer:{n}'
        if c.must('DEBUG', 'SHARDS', candidate)[0][0] == sid:
            return candidate
    raise AssertionError('no same-shard peer')


def episode(c, port, keys, call, oracle, disconnect=False):
    """T7 (T15 reuses it with a disconnect): a writer episode between claim-holding scripts.
    H (EXEC: MGET k' j; SET k' 0) holds k' and j, parked by ATOMIC-FANOUT-DEFER.
    E_old places k and waits behind H on j (v1.0: it yielded to H at its APPLY (H6) and
    escalated; 1.1: it claims first, so its first PLACE does the same).
    W = MSET k 100 k' 100
    (k' shares k's shard: localfast) is blocked by H and opens an episode that marks k and k'
    with a stamp later than E_old's age. E_young draws its age after that stamp (v1.0: it
    escalated after it). When H commits, E_old passes W's mark (age <= stamp), W waits for
    E_old's claim, and E_young waits for W's mark: the serial order H, E_old, W, E_young that
    the A' rule predicts."""
    k, j = keys
    peer = same_shard(c, k, oracle)
    c.must('MSET', k, 0, j, 0, peer, 0)
    hold = [('MGET', peer, j), ('SET', peer, 0)]
    with contextlib.ExitStack() as stack:
        h, old, writer, young = [stack.enter_context(contextlib.closing(
            Conn('127.0.0.1', port, timeout=6))) for _ in range(4)]
        if oracle:
            assert (got := transaction(h, hold)) == [[b'0', b'0'], b'OK'], ('H (oracle)', got)
            assert (got := old.must(*call)) == [1, 1], ('E_old (oracle)', got)
            if not disconnect:
                assert (got := writer.must('MSET', k, 100, peer, 100)) == b'OK', ('W (oracle)', got)
                assert (got := young.must(*call)) == [101, 2], ('E_young (oracle)', got)
        else:
            before = stats(c)
            c.must('DEBUG', 'ATOMIC-FANOUT-DEFER', 1500000)
            h.raw(encode('MULTI')+b''.join(encode(*x) for x in hold)+encode('EXEC'))
            assert [h.read() for _ in range(3)] == [b'OK', b'QUEUED', b'QUEUED']
            wait(lambda: stats(c)['atomic_txn_executed'] > before['atomic_txn_executed'], 'H never started')
            c.must('DEBUG', 'ATOMIC-FANOUT-DEFER', 0)
            base = stats(c)
            old.send(*call)
            claim_first(c, base, 'E_old')
            # A waiter behind H on k would NOT keep W behind E_old: the writer gate blocks on
            # started holders, not waiter marks. Hold k' instead, and prove E_old both waits on
            # j and has read k under its started claim before W draws its stamp. 1.1: E_old's
            # PLACE on k reads k (one stage task); its PLACE on j waits behind H.
            wait(lambda: stats(c)['atomic_txn_place_waits'] > base['atomic_txn_place_waits'],
                 'E_old never placed behind H')
            wait(lambda: stats(c)['script_stage_owner_tasks'] >= base['script_stage_owner_tasks']+1,
                 'E_old never read k under its started claim')
            if disconnect:
                old.close()
            else:
                writer.send('MSET', k, 100, peer, 100)
                wait(lambda: stats(c)['atomic_txn_writer_marks'] > base['atomic_txn_writer_marks'],
                     'W did not open its episode')
                stamped = stats(c)
                young.send(*call)
                claim_first(c, stamped, 'E_young after the stamp')
            assert pending(h), 'H committed before the episode was armed'
            now = time.monotonic()
            assert c.must('PING') == b'PONG' and time.monotonic()-now < 1, 'PING stalled'
            held = h.read()
            assert held == [[b'0', b'0'], b'OK'], ('H', held)
            if not disconnect:
                old_reply = old.read()
                assert old_reply == [1, 1], ('E_old', old_reply)
                w = writer.read()
                assert w == b'OK', ('W', w)
                young_reply = young.read()
                assert young_reply == [101, 2], ('E_young', young_reply)
                after = stats(c)
                assert after['script_escalations'] == base['script_escalations'], 'claim-first script escalated'
            else:
                wait(lambda: c.must('MGET', k, j) == [b'1', b'1'], 'dispatched disconnected E did not finish')
    values = [1, 1] if disconnect else [101, 2]
    exact(c, keys, values)
    if not disconnect:
        exact(c, [peer], [100])
    return values


def errors(c, port, keys, command, oracle):
    """T14: errors of a claim-holding script are final and exact (v1.0: of an ESCALATED script;
    that schedule is kept on the stale-hint form, then repeated with a claim-first script).
    WRONGTYPE: E INCRs k1, then INCRs a list: Redis keeps the first write. OOM: E (escalated by a
    DEL of k1 during its READ park; DEL is allowed under maxmemory) reaches APPLY under maxmemory 1.
    Redis appends ". script: <sha>, on @user_script:1." to an EVAL/EVALSHA OOM raised inside the
    script. Since s1pair, EVAL/EVALSHA decide OOM at script start like FCALL, so the refusal is
    raised inside the script with that suffix; before s1pair it came from APPLY admission without
    it (XS-OOM-1). The message itself is compared, and a suffix mismatch is still recorded."""
    c.must('SET', keys[0], 0)
    c.must('RPUSH', keys[1], 'list')
    seed, call = hinted(c, command, keys, "if ARGV[1] == 'read' then return redis.call('EXISTS',KEYS[1]) end "
                        "redis.call('INCR',KEYS[1]); return redis.call('INCR',KEYS[2])")
    oom_seed, oom_call = hinted(c, command, keys, "if ARGV[1] == 'read' then return redis.call('EXISTS',KEYS[1]) end "
                                "return redis.call('SET',KEYS[1],'oom')")
    def text(reply):
        assert isinstance(reply, RespError), reply
        message = str(reply)
        return message.split(' script: ')[0], ' script: ' in message
    # v1.0 schedule on the stale-hint form: forced escalation at a rival conflict inside the
    # optimistic READ park; the escalated attempt's WRONGTYPE is final and keeps one INCR.
    with contextlib.closing(Conn('127.0.0.1', port, timeout=6)) as script:
        seeded = script.must(*seed)
        assert seeded == 1, ('hint seed', seeded)
        if oracle:
            assert (got := c.must('INCR', keys[0])) == 1, ('T14 rival INCR (oracle)', got)
            reply = script.cmd(*call)
        else:
            before = stats(c)
            c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 100000)
            c.must('DEBUG', 'SCRIPT-ESCALATE-FORCE', 1)
            script.send(*call)
            optimistic(c, before, 'T14 WRONGTYPE')
            wait(lambda: stats(c)['script_stage_owner_tasks'] > before['script_stage_owner_tasks'], 'WRONGTYPE conflict window absent')
            rival = c.must('INCR', keys[0])
            assert rival == 1, ('rival INCR inside the READ park', rival)
            reply = script.read()
            escalations = stats(c)['script_escalations'] - before['script_escalations']
            assert escalations == 1, ('WRONGTYPE did not escalate', escalations)
        assert isinstance(reply, RespError) and str(reply).startswith('WRONGTYPE'), reply
        kept = c.must('GET', keys[0])
        assert kept == b'2', ('Lua writes before WRONGTYPE were lost or doubled', kept)
        assert (got := c.must('LRANGE', keys[1], 0, -1)) == [b'list'], ('T14 list after the hinted WRONGTYPE', got)
        c.must('SET', keys[0], 'before')
        seeded = script.must(*oom_seed)
        assert seeded == 1, ('hint seed', seeded)
        try:
            if oracle:
                assert (got := c.must('DEL', keys[0])) == 1, ('T14 DEL (oracle)', got)
                c.must('CONFIG', 'SET', 'maxmemory', 1)
                oom = script.cmd(*oom_call)
            else:
                # The rival DEL lands inside the READ park and BEFORE maxmemory is lowered:
                # with script intents live, PRE and POST answer a DEL under maxmemory with
                # ERR out of memory (XS-OOM-2, pre-existing), which Redis would not.
                before = stats(c)
                script.send(*oom_call)
                optimistic(c, before, 'T14 OOM')
                wait(lambda: stats(c)['script_stage_owner_tasks'] > before['script_stage_owner_tasks'], 'OOM conflict window absent')
                assert (got := c.must('DEL', keys[0])) == 1, ('T14 DEL inside the READ park', got)
                c.must('CONFIG', 'SET', 'maxmemory', 1)
                oom = script.read()
                after = stats(c)
                # Every script form decides OOM once, at its start (FunctionMemoryScope::admit on
                # the real owner), i.e. in the optimistic RUN, before any conflict is detected:
                # the refused first write is final without escalation (s1pair; EVAL/EVALSHA
                # escalated and met maxmemory at APPLY admission before).
                expected = 0
                assert after['script_escalations'] == before['script_escalations']+expected, (
                    'OOM case escalations', expected, after['script_escalations']-before['script_escalations'])
                assert after['script_escalated_commits'] == before['script_escalated_commits'], 'OOM escalated script committed'
        finally:
            c.must('CONFIG', 'SET', 'maxmemory', 0)
            if not oracle:
                c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 0)
                c.must('DEBUG', 'SCRIPT-ESCALATE-FORCE', 0)
        hinted_message, hinted_suffix = text(oom)
        assert hinted_message.startswith('OOM '), oom
        assert c.must('EXISTS', keys[0]) == 0, 'OOM script wrote despite the error'
    hinted_wrongtype = str(reply)
    # 1.1 claim-first schedule. The list is declared first, so the written string is not on the
    # coordinator and SCRIPT-APPLY-DEFER parks its APPLY with both claims live; a rival INCR of
    # the string waits and lands after the WRONGTYPE: one Lua INCR kept, then the rival's.
    c.must('SET', keys[0], 0)
    cf_call = invocation(c, command, [keys[1], keys[0]],
                         "redis.call('INCR',KEYS[2]); return redis.call('INCR',KEYS[1])")
    cf_oom = invocation(c, command, [keys[1], keys[0]], "return redis.call('SET',KEYS[2],'oom')")
    with contextlib.closing(Conn('127.0.0.1', port, timeout=6)) as script, \
         contextlib.closing(Conn('127.0.0.1', port, timeout=6)) as rival:
        if oracle:
            reply = script.cmd(*cf_call)
            later = rival.must('INCR', keys[0])
        else:
            before = stats(c)
            c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 300000)
            try:
                script.send(*cf_call)
                claim_first(c, before, 'T14 claim-first WRONGTYPE')
                # Lua ran (claims placed on both keys); the only APPLY owner is parked.
                wait(lambda: stats(c)['script_run_attempts'] > before['script_run_attempts'],
                     'claim-first WRONGTYPE script never ran')
            finally:
                c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 0)
            armed = stats(c)
            assert pending(script) and armed['atomic_txn_intents_live'] > 0, (
                'claim-first WRONGTYPE APPLY park not open', armed['atomic_txn_intents_live'])
            rival.send('INCR', keys[0])
            wait(lambda: stats(c)['atomic_txn_writer_waits'] > armed['atomic_txn_writer_waits'],
                 'rival never met the claims of the failing script')
            reply = script.read()
            later = rival.read()
            after = stats(c)
            assert after['script_escalations'] == before['script_escalations'], 'claim-first script escalated'
        assert isinstance(reply, RespError) and str(reply).startswith('WRONGTYPE'), reply
        assert later == 2, ('rival INCR after the failed claim-first script', later)
        kept = c.must('GET', keys[0])
        assert kept == b'2', ('Lua writes before WRONGTYPE were lost or doubled', kept)
        assert (got := c.must('LRANGE', keys[1], 0, -1)) == [b'list'], ('T14 list after the claim-first WRONGTYPE', got)
        c.must('SET', keys[0], 'before')
        assert (got := c.must('DEL', keys[0])) == 1, ('T14 DEL before the claim-first OOM', got)
        before = stats(c)
        try:
            c.must('CONFIG', 'SET', 'maxmemory', 1)
            oom = script.cmd(*cf_oom)
        finally:
            c.must('CONFIG', 'SET', 'maxmemory', 0)
        cf_counters = {}
        if not oracle:
            after = stats(c)
            cf_counters = {k: after[k] - before[k] for k in (
                'script_claim_first_starts', 'script_run_attempts', 'script_claim_first_commits')}
            # One claim-first activation whose Lua ran once and was refused at its first write.
            # (Its decision is counted in script_claim_first_commits, as for any Lua error reply.)
            assert cf_counters['script_claim_first_starts'] == cf_counters['script_run_attempts'] == 1, (
                'claim-first OOM activation', cf_counters)
        message, suffix = text(oom)
        assert message.startswith('OOM '), oom
        assert c.must('EXISTS', keys[0]) == 0, 'OOM script wrote despite the error'
    return dict(wrongtype=str(reply), oom=message, kept=2, oom_script_suffix=suffix,
                hinted_wrongtype=hinted_wrongtype, hinted_oom=hinted_message, hinted_kept=2,
                hinted_oom_script_suffix=hinted_suffix, claim_first_oom_counters=cf_counters)


def drain_messages(sock, quiet=.6, deadline=6):
    """Read pub/sub messages from a raw socket until it stays quiet for `quiet` seconds."""
    data = b''
    end = time.monotonic() + deadline
    sock.settimeout(quiet)
    while time.monotonic() < end:
        try:
            chunk = sock.recv(65536)
        except TimeoutError:
            break
        if not chunk:
            break
        data += chunk
    messages, pos = [], 0
    while pos < len(data):
        assert data.startswith(b'*', pos), data[pos:pos+40]
        eol = data.index(b'\r\n', pos)
        count = int(data[pos+1:eol]); pos = eol + 2
        items = []
        for _ in range(count):
            assert data.startswith(b'$', pos), data[pos:pos+40]
            eol = data.index(b'\r\n', pos)
            size = int(data[pos+1:eol]); pos = eol + 2
            items.append(data[pos:pos+size]); pos += size + 2
        messages.append(items)
    for message in messages:
        assert message[:2] == [b'message', b'__keyevent@0__:incrby'], message
    return messages


def readonly_notifications(c, port, keys, call, command, oracle):
    # XS-NOTIFY-1 belongs to pubtrackfix. Exercise exact event delivery on the
    # established same-shard route; cross-owner read-only admission is below.
    event_keys = [keys[0], same_shard(c, keys[0], oracle)]
    c.must('MSET', event_keys[0], 0, event_keys[1], 0)
    event_call = invocation(c, command, event_keys)
    c.must('CONFIG', 'SET', 'notify-keyspace-events', 'KEA')
    with contextlib.closing(Conn('127.0.0.1', port, timeout=3)) as sub:
        # Redis (and TomoKV) publish INCR as the 'incrby' event.
        assert sub.must('SUBSCRIBE', '__keyevent@0__:incrby')[0] == b'subscribe'
        assert c.must(*event_call) == [1, 1]
        # Drain from the raw socket until it stays quiet: the buffered reader cannot be read again
        # after a timeout, and select() cannot see events it already buffered.
        events = [e[2] for e in drain_messages(sub.sock)]
    assert sorted(events) == sorted(k.encode() for k in event_keys), events
    exact(c, event_keys, [1, 1])
    c.must('CONFIG', 'SET', 'notify-keyspace-events', '')
    c.must('MSET', keys[0], 0, keys[1], 0)
    before = stats(c)
    if command == 'FCALL':
        name = 'at412_readonly'
        c.must('FUNCTION', 'LOAD', 'REPLACE', '#!lua name='+name+'\n'+
            "redis.register_function{function_name='"+name+"',callback=function(KEYS,ARGV) "+READ+
            " end,flags={'no-writes'}}")
        calls = [('FCALL_RO', name, 2, *keys), ('FCALL', name, 2, *keys)]
    else:
        # A '#!lua flags=no-writes' EVAL does not compile on PRE or POST (XS-SHEBANG-1, a
        # pre-existing gap); the read-only body is run as *_RO and as a plain EVAL/EVALSHA.
        source = READ
        arg = c.must('SCRIPT', 'LOAD', source) if command == 'EVALSHA' else source
        calls = [(command+'_RO', arg, 2, *keys), (command, arg, 2, *keys)]
    def writer(conn):
        # Atomic-0 MSET deliberately publishes independent fragments. It cannot
        # be the oracle for equal generations in a cross-owner snapshot. Script
        # writes are atomic in both modes; one writer also leaves escalation
        # counters attributable to the read-only calls under test.
        for n in range(1, 101):
            assert conn.must(*call) == [n, n]
    def reader(conn):
        for invocation_ in calls:
            for _ in range(40):
                r = conn.must(*invocation_)
                assert isinstance(r, list) and len(r) == 2 and r[0] == r[1], r
    parallel(port, [writer, reader])
    exact(c, keys, [100, 100])
    if not oracle:
        assert stats(c)['script_escalations'] == before['script_escalations'], 'read-only script escalated'
    return dict(events=2, script_events=[1, 1], readonly=80, data=[100, 100])


def disconnect_shutdown(c, port, keys, call, command, oracle, mode):
    episode(c, port, keys, call, oracle, disconnect=True)
    # 1.1: the read-only form keeps the cut slots and the FIFO (a cold READ call claims first).
    ro = ro_invocation(c, command, keys, READ)
    clients = [Conn('127.0.0.1', port, timeout=5) for _ in range(4*(8 if mode == '1s' else 6)+1)]
    try:
        before = stats(c)
        if not oracle:
            c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 300000)
        for x in clients:
            x.send(*ro)
        if not oracle:
            wait(lambda: stats(c)['script_crossshard_window_waits'] > before['script_crossshard_window_waits'], 'disconnect FIFO never queued')
    finally:
        for x in clients:
            x.close()
    if not oracle:
        wait(lambda: stats(c)['atomic_inflight'] == 0 and stats(c)['atomic_txn_intents_live'] == 0,
             'disconnect left credits or claims', 6)
        settle(c)
    exact(c, keys, [1, 1])
    assert (got := c.must('PING')) == b'PONG', ('T15 PING after the disconnects', got)
    # Finish every accepted call before SHUTDOWN: XS-SHUT-1 is the independent
    # in-flight teardown defect reproduced by `git show v1.0:tools/archive/tests/at412_diagnostics.py`.
    peers = [Conn('127.0.0.1', port, timeout=5) for _ in range(8)]
    try:
        for x in peers:
            x.send(*call)
        replies = [x.read() for x in peers]
        assert sorted(replies) == [[n, n] for n in range(2, 10)], replies
        exact(c, keys, [9, 9])
        if not oracle:
            wait(lambda: stats(c)['atomic_inflight'] == 0 and stats(c)['atomic_txn_intents_live'] == 0,
                 'accepted shutdown batch did not drain', 6)
            settle(c)
        c.send('SHUTDOWN', 'NOSAVE')
        try:
            reply = c.read()
        except (EOFError, ConnectionError):
            reply = None
        assert reply is None or reply == b'OK', reply
    finally:
        for x in peers:
            x.close()
    return dict(disconnect=[1, 1], accepted=8, data=[9, 9], shutdown=True)


def run_case(args, c, port, oracle, mode, command, atomic=1):
    keys = pair(c, f'at412:{args.case}:{command}', oracle)
    call = invocation(c, command, keys, READ if args.case in ('T2', 'T3') else WRITE)
    if args.case == 'T2':
        call = ro_invocation(c, command, keys, READ)
    if args.case in ('T1', 'T4', 'T5', 'T11a', 'T11b', 'T12'):
        seed, hinted_call = hinted(c, command, keys)
    if args.case in ('T1', 'T12'):
        aof = args.case == 'T12'
        result = dict(optimistic=conflicts(c, port, keys, hinted_call, oracle, aof=aof, seed=seed),
                      claim_first=claimed(c, port, keys, call, oracle, aof=aof))
    elif args.case in ('T2', 'T3'):
        result = window(c, port, keys, call, oracle, mode, mget=args.case == 'T3')
    elif args.case == 'T4':
        result = partial(c, port, keys, call, oracle, seed=seed, hinted_call=hinted_call)
    elif args.case == 'T5':
        result = combined(c, port, keys, hinted_call, command, oracle, mode, seed=seed)
    elif args.case == 'T11a':
        result = save(c, port, keys, call, oracle, seed=seed, hinted_call=hinted_call)
    elif args.case == 'T11b':
        claim_keys = pair(c, f'at412:T11b-claim:{command}', oracle)
        result = snapshot_batches(c, port, keys, hinted_call, oracle, seed=seed, claim_keys=claim_keys,
                                  claim_call=invocation(c, command, claim_keys, WRITE))
    elif args.case == 'T7':
        result = episode(c, port, keys, call, oracle)
    elif args.case == 'T8':
        result = opposite(c, port, keys, call, oracle)
    elif args.case == 'T9':
        result = blind(c, port, keys, command, oracle, atomic)
    elif args.case == 'T13':
        result = crowded(c, port, keys, call, oracle)
    elif args.case == 'T14':
        result = errors(c, port, keys, command, oracle)
    elif args.case == 'T15':
        return disconnect_shutdown(c, port, keys, call, command, oracle, mode)
    elif args.case == 'T16':
        result = readonly_notifications(c, port, keys, call, command, oracle)
    else:
        assert args.case in ('T6', 'T10')
        result = storm(c, port, keys, call, oracle, args.seconds,
                       flip=args.case == 'T10',
                       refusals=[0] if args.pre_control else None)
    if not oracle:
        settle(c)
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--case', choices=[f'T{i}' for i in range(1,17) if i != 11]+['T11a','T11b'], required=True)
    p.add_argument('--modes', nargs='+', default=['1s','2s'])
    p.add_argument('--engines', nargs='+', default=['uring','epoll'])
    p.add_argument('--atomics', nargs='+', type=int, default=[0,1])
    p.add_argument('--commands', nargs='+', default=['EVAL','EVALSHA','FCALL'])
    p.add_argument('--seconds', type=float, default=30)
    p.add_argument('--debug-stacks', action='store_true')
    # PRE controls only: count TRYAGAIN/BUSY script refusals instead of failing on them.
    p.add_argument('--pre-control', action='store_true')
    args = p.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    results = []
    references = {}
    single = args.case in ('T3','T11a')
    for oracle in (True, False):
        cells = [('redis','redis',0)] if oracle else [
            (m,e,a) for m in (['2s'] if single or args.case == 'T10' else args.modes)
            for e in args.engines for a in args.atomics]
        for mode, engine, atomic in cells:
            for command in args.commands:
                label = f'{mode}-{engine}-{atomic}-{command}'
                result = dict(case=args.case, leg=label)
                # PROJECT.md: a window that never opened is re-rolled on fresh state, bounded.
                # Only T6's wound window, T8's claim contention and T9's blind restart window
                # qualify (two extra fresh boots); every attempt asserts its window again, and any
                # other failure, including a torn generation, is never retried.
                unopened = {'T6': WoundNotObserved, 'T8': ContentionNotObserved,
                            'T9': BlindWindowNotOpened}.get(args.case, ())
                attempts = 3 if unopened else 1
                for attempt in range(attempts):
                    leg = label if attempt == 0 else f'{label}-reroll{attempt}'
                    try:
                        with boot(args, args.output/leg, mode, engine, atomic, oracle,
                                  single, args.case == 'T12') as (c, port):
                            result['value'] = run_case(args, c, port, oracle, mode, command, atomic)
                        if args.case == 'T15':
                            exited = json.loads((args.output/leg/'exit.json').read_text())
                            assert exited == dict(rc=0, forced=False), exited
                        if args.case == 'T14':
                            if oracle:
                                references[command] = result['value']
                            else:
                                fields = ('wrongtype', 'oom', 'kept',
                                          'hinted_wrongtype', 'hinted_oom', 'hinted_kept')
                                reference = references[command]
                                assert {f: result['value'][f] for f in fields} == {f: reference[f] for f in fields}, (
                                    result['value'], reference)
                                for f in ('oom_script_suffix', 'hinted_oom_script_suffix'):
                                    if result['value'][f] != reference[f]:
                                        result.setdefault('deviation', []).append(('XS-OOM-1', f))
                        result['pass'] = True
                        break
                    except unopened as unarmed:
                        result.setdefault('unarmed_attempts', []).append([leg, repr(unarmed)])
                        if attempt + 1 == attempts:
                            result.update(pass_=False, error=traceback.format_exc())
                    except Exception:
                        result.update(pass_=False, error=traceback.format_exc())
                        break
                results.append(result)
                print(json.dumps(result), flush=True)
                (args.output/'results.json').write_text(json.dumps(results, indent=2)+'\n')
    return any(not r.get('pass') for r in results)


if __name__ == '__main__':
    raise SystemExit(main())
