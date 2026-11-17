#!/usr/bin/env python3
"""Claim-first directed battery; an already running debug-enabled server, HOST PORT."""
import threading
import time
from _lib import Conn, RespError, Report, armed, cross_owner_pair, host_port, info_int, wait_until

HOST, PORT = host_port()
report = Report('XSCRIPT-CLAIMFIRST')

def connect():
    return Conn(HOST, PORT, timeout=15)

def counter(c, name):
    return info_int(c, 'STATS', name)

def require(condition, message):
    if not condition:
        raise AssertionError(message)

def settled(c):
    require(wait_until(lambda: counter(c, 'atomic_txn_intents_live') == 0, 10),
            'live claims did not return to zero')

def writable(c, keys):
    for key in keys:
        require(c.cmd('SET', key, 'released') == b'OK', 'plain write blocked after exit')
    settled(c)

def launch(c, *args):
    replies, errors = [], []
    def run():
        try:
            replies.append(c.cmd(*args))
        except Exception as exc:
            errors.append(repr(exc))
    thread = threading.Thread(target=run, daemon=True)
    thread.start()
    return thread, replies, errors

def joined(job):
    thread, replies, errors = job
    thread.join(15)
    require(not thread.is_alive() and not errors, 'unfinished command: %r' % errors)
    return replies[0]

admin = connect()
try:
    a, b, _, _ = cross_owner_pair(admin, 'claimfirst:r3')
    keys = [a, b]
    starts = 'script_claim_first_starts'
    commits = 'script_claim_first_commits'
    runs = 'script_run_attempts'
    body = ("local r={redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}; "
            "redis.call('SET',KEYS[1],'S'); redis.call('SET',KEYS[2],'S'); return r")
    admin.must('MSET', a, 'pre', b, 'pre')
    before = [counter(admin, n) for n in (starts, commits, runs)]
    reply = admin.cmd('EVAL', body, 2, *keys)
    require(reply == [b'pre', b'pre'], repr(reply))
    require([counter(admin, n) - v for n, v in zip((starts, commits, runs), before)] == [1, 1, 1],
            'uncontended script did not start/commit/run exactly once')
    report.ok('writing two-owner script: one claim commit, one Lua run')

    admin.must('MSET', a, 'pre', b, 'pre')
    runner, left, right = connect(), connect(), connect()
    try:
        mark = counter(admin, runs)
        waits = counter(admin, 'atomic_txn_writer_waits')
        with armed(admin, 'SCRIPT-APPLY-DEFER', 1000000):
            job = launch(runner, 'EVAL', body, 2, *keys)
            require(wait_until(lambda: counter(admin, runs) == mark + 1 and
                               counter(admin, 'atomic_txn_intents_live') > 0, 5),
                    'no held claim-first activation')
            require(job[0].is_alive(), 'APPLY window already expired')
            writers = [launch(left, 'SET', a, 'post'), launch(right, 'SET', b, 'post')]
            require(wait_until(lambda: counter(admin, 'atomic_txn_writer_waits') > waits, 5),
                    'plain writer did not encounter held claims')
            observed = joined(job)
            require(all(joined(w) == b'OK' for w in writers), 'plain writer failed')
        final = admin.cmd('MGET', *keys)
        serial = {((x, y), (b'S' if x == b'post' else b'post',
                              b'S' if y == b'post' else b'post'))
                  for x in (b'pre', b'post') for y in (b'pre', b'post')}
        require((tuple(observed), tuple(final)) in serial,
                'nonserial result %r -> %r' % (observed, final))
        settled(admin)
        report.ok('plain writers wait and produce exactly a serial outcome')
    finally:
        runner.close()
        left.close()
        right.close()

    # A retirement that did not write (an error included) teaches a read-only hint for that
    # identity, which would send the next run of the same source down the optimistic path. Each
    # exit is a source new to this server (trailing comment), so it claims on every battery run.
    nonce = ' -- claimfirst %d' % time.time_ns()
    exits = [('runtime error', "redis.call('SET',KEYS[1],'kept'); error('boom')" + nonce, b'boom'),
             ('explicit kill', "redis.call('GET',KEYS[1]); while true do end" + nonce,
              b'Script killed by user'),
             ('undeclared key', "return redis.call('GET','claimfirst:undeclared')" + nonce,
              b'undeclared key')]
    for label, source, error in exits:
        mark = counter(admin, starts)
        if label == 'explicit kill':
            old_limit = admin.cmd('CONFIG', 'GET', 'busy-reply-threshold')[1]
            require(admin.cmd('CONFIG', 'SET', 'busy-reply-threshold', 50) == b'OK', 'threshold')
            runner = connect()
            try:
                job = launch(runner, 'EVAL', source, 2, *keys)
                time.sleep(.1)
                require(admin.cmd('SCRIPT', 'KILL') == b'OK', 'kill accepted')
                result = joined(job)
            finally:
                runner.close()
                require(admin.cmd('CONFIG', 'SET', 'busy-reply-threshold', old_limit) == b'OK', 'restore threshold')
        else:
            result = admin.cmd('EVAL', source, 2, *keys)
        require(isinstance(result, RespError) and error in result.message, repr(result))
        require(counter(admin, starts) == mark + 1, 'exit did not use claims')
        writable(admin, keys)
        report.ok('claims released: ' + label)

    dropper = connect()
    try:
        mark = counter(admin, runs)
        committed = counter(admin, commits)
        with armed(admin, 'SCRIPT-APPLY-DEFER', 1000000):
            dropper.send('EVAL', body, 2, *keys)
            require(wait_until(lambda: counter(admin, runs) == mark + 1 and
                               counter(admin, 'atomic_txn_intents_live') > 0, 5),
                    'disconnect missed live activation')
            # No reply may have retired: APPLY's other owner is still parked.
            require(counter(admin, commits) == committed,
                    'disconnect missed APPLY window')
            dropper.close(reset=True)
        writable(admin, keys)
        report.ok('claims released: client gone during APPLY')
    finally:
        dropper.close()

    ro = "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}"
    sha = admin.must('SCRIPT', 'LOAD', ro)
    declared = '#!lua flags=no-writes\n' + ro
    declared_sha = admin.must('SCRIPT', 'LOAD', declared)
    admin.must('FUNCTION', 'LOAD', 'REPLACE',
               "#!lua name=claimfirst_r3\nredis.register_function{function_name='claimfirst_ro',"
               "callback=function(keys,args) return {redis.call('GET',keys[1]),"
               "redis.call('GET',keys[2])} end,flags={'no-writes'}}")
    for form, source in [('EVAL_RO', ro), ('EVALSHA_RO', sha), ('FCALL_RO', 'claimfirst_ro'),
                         ('EVAL', declared), ('EVALSHA', declared_sha), ('FCALL', 'claimfirst_ro')]:
        names = (starts, commits, 'script_group_commits', 'script_readonly_hint_uses')
        before = [counter(admin, n) for n in names]
        result = admin.cmd(form, source, 2, *keys)
        require(result == [b'released', b'released'], repr(result))
        require([counter(admin, n) for n in names] == before, 'readonly drew ticket/claim/hint')
        report.ok(form + ' guaranteed readonly bypasses claims and hints')

    conditional = ("if ARGV[1]=='write' then redis.call('SET',KEYS[1],'A'); "
                   "redis.call('SET',KEYS[2],'B') end return 7")
    require(admin.cmd('EVAL', conditional, 2, *keys, 'read') == 7, 'hint seed failed')
    hint = counter(admin, 'script_readonly_hint_uses')
    mark = counter(admin, starts)
    require(admin.cmd('EVAL', conditional, 2, *keys, 'write') == 7, 'hinted writer failed')
    require(counter(admin, 'script_readonly_hint_uses') == hint + 1 and
            counter(admin, starts) == mark, 'readonly hint was not used')
    require(admin.cmd('EVAL', conditional, 2, *keys, 'write') == 7 and
            counter(admin, starts) == mark + 1 and
            admin.cmd('MGET', *keys) == [b'A', b'B'], 'write hint was not corrected')
    settled(admin)
    report.ok('readonly hint writes correctly and corrects its next dispatch')
except Exception as exc:
    report.bad('directed battery', repr(exc))
finally:
    admin.close()
report.finish()
