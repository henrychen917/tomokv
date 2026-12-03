#!/usr/bin/env python3
"""Cross-lane contracts; run by the complete execfair gate job in all eight legs."""
import contextlib
import json
import select
import sys
import time
import uuid
from _lib import Conn, RespError, encode, stable_key_placement
from at412 import stats, wait, settle


def pair(c, prefix):
    keys = [prefix + str(i) for i in range(256)]
    _, routes = stable_key_placement(c, keys)
    return [keys[0], next(k for k, r in zip(keys, routes) if r[1] != routes[0][1])]


def blocked(c, n):
    wait(lambda: b'blocked_clients:' + str(n).encode() + b'\r\n' in
         c.must('INFO', 'clients'), 'blocking registration/retirement missing')


def exec_wakeup(c, port, keys):
    c.must('DEL', *keys)
    with contextlib.closing(Conn('127.0.0.1', port)) as waiter:
        waiter.send('BLPOP', keys[0], 0)
        blocked(c, 1)
        c.must('MULTI')
        assert c.must('RPUSH', keys[0], 'one') == b'QUEUED'
        assert c.must('RPUSH', keys[0], 'two') == b'QUEUED'
        assert c.must('SET', keys[1], 'cross') == b'QUEUED'
        assert c.must('EXEC') == [1, 2, b'OK']
        assert waiter.read() == [keys[0].encode(), b'one']
        assert c.must('LRANGE', keys[0], 0, -1) == [b'two']
        assert c.must('GET', keys[1]) == b'cross'
    blocked(c, 0)


SOURCE = "local n=redis.call('INCR',KEYS[1]); redis.call('RPUSH',KEYS[2],'one'); " + \
         "redis.call('RPUSH',KEYS[2],'two'); return n"
# 1.1 stale read-only hint form: its 'read' call writes nothing, so the IO keeps a read-only
# hint and the next 'write' call runs optimistically (a cold writing call claims first).
HINTED = "if ARGV[1] == 'read' then return redis.call('EXISTS',KEYS[1]) end " + SOURCE


def escalated_wakeup(c, port, keys):
    # A rival INCR invalidates the lead READ; force escalates that actual conflict.
    # Repeated RPUSH children must publish once after the escalated commit.
    # 1.1: kept on the stale-hint form (claim-first calls never meet a rival in a READ).
    c.must('DEL', *keys)
    c.must('SET', keys[0], 0)
    with contextlib.closing(Conn('127.0.0.1', port)) as waiter, \
         contextlib.closing(Conn('127.0.0.1', port)) as script:
        assert script.must('EVAL', HINTED, 2, *keys, 'read') == 1, 'hint seed'
        waiter.send('BLPOP', keys[1], 0)
        blocked(c, 1)
        before = stats(c)
        c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 300000)
        c.must('DEBUG', 'SCRIPT-ESCALATE-FORCE', 1)
        try:
            script.send('EVAL', HINTED, 2, *keys, 'write')
            wait(lambda: stats(c)['script_stage_owner_tasks'] > before['script_stage_owner_tasks'],
                 'escalation lead READ never ran')
            armed = stats(c)
            path = (armed['script_readonly_hint_uses'] - before['script_readonly_hint_uses'],
                    armed['script_claim_first_starts'] - before['script_claim_first_starts'])
            assert path == (1, 0), ('stale read-only hint not used (hint uses, claim-first starts)', path)
            rival = c.must('INCR', keys[0])
            assert rival == 1, ('rival INCR inside the READ park', rival)
            reply = script.read()
            assert reply == 2, ('escalated script', reply)
            woken = waiter.read()
            assert woken == [keys[1].encode(), b'one'], woken
            rest = c.must('LRANGE', keys[1], 0, -1)
            assert rest == [b'two'], rest
            after = stats(c)
            moved = (after['script_escalations'] - before['script_escalations'],
                     after['script_escalated_commits'] - before['script_escalated_commits'])
            assert moved == (1, 1), ('escalations, escalated commits', moved)
        finally:
            c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 0)
            c.must('DEBUG', 'SCRIPT-ESCALATE-FORCE', 0)
    blocked(c, 0)
    settle(c)


def claimed_wakeup(c, port, keys):
    # 1.1 claim-first: the script holds both claims while SCRIPT-APPLY-DEFER parks the list's
    # (non-coordinator) APPLY. The BLPOP waiter must not wake before the decision, a rival INCR
    # waits for the claim, and the repeated RPUSH children publish once after the commit.
    c.must('DEL', *keys)
    c.must('SET', keys[0], 0)
    with contextlib.closing(Conn('127.0.0.1', port)) as waiter, \
         contextlib.closing(Conn('127.0.0.1', port)) as script, \
         contextlib.closing(Conn('127.0.0.1', port)) as rival:
        waiter.send('BLPOP', keys[1], 0)
        blocked(c, 1)
        before = stats(c)
        c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 300000)
        try:
            script.send('EVAL', SOURCE, 2, *keys)
            wait(lambda: stats(c)['script_apply_owner_tasks'] > before['script_apply_owner_tasks'],
                 'claim-first APPLY park never opened')
        finally:
            c.must('DEBUG', 'SCRIPT-APPLY-DEFER', 0)
        armed = stats(c)
        assert armed['script_claim_first_starts'] == before['script_claim_first_starts'] + 1, 'not claim-first'
        assert not select.select([script.sock, waiter.sock], [], [], 0)[0], 'woke or replied inside the APPLY park'
        rival.send('INCR', keys[0])
        wait(lambda: stats(c)['atomic_txn_writer_waits'] > armed['atomic_txn_writer_waits'],
             'rival never met the claim-first claims')
        assert not select.select([waiter.sock], [], [], 0)[0], 'waiter woke before the decision'
        reply = script.read()
        assert reply == 1, ('claim-first script', reply)
        later = rival.read()
        assert later == 2, ('rival after the claim-first script', later)
        woken = waiter.read()
        assert woken == [keys[1].encode(), b'one'], woken
        rest = c.must('LRANGE', keys[1], 0, -1)
        assert rest == [b'two'], rest
        after = stats(c)
        assert after['script_escalations'] == before['script_escalations'], 'claim-first script escalated'
    blocked(c, 0)
    settle(c)


def fifo_pause(c, port, keys):
    for _ in range(8):
        if fifo_pause_attempt(c, port, keys):
            return
    raise AssertionError('four occupied read slots never armed on eight fresh connection sets')


def fifo_pause_attempt(c, port, keys):
    c.must('MSET', keys[0], 0, keys[1], 0)
    clients = []
    try:
        owner = None
        # Hold the misses open until five share the owner: balanced accept (1.1.1
        # default) places each new connection on a least-loaded IO, so closing them
        # would never return to the first owner. They are closed before the case runs.
        spare = []
        try:
            for _ in range(256):
                x = Conn('127.0.0.1', port, timeout=6)
                current = x.must('DEBUG', 'IO-THREAD')
                if owner is None: owner = current
                if current == owner: clients.append(x)
                else: spare.append(x)
                if len(clients) == 5: break
        finally:
            for x in spare: x.close()
        assert len(clients) == 5, 'five connections on one IO required'
        read = "return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])}"
        write = "return {redis.call('INCR',KEYS[1]),redis.call('INCR',KEYS[2])}"
        # 1.1: a cold writing EVAL claims first and takes no cut slot, so the FIFO case runs
        # the fifth script on the stale read-only hint form: an optimistic writer that queues.
        hinted = "if ARGV[1] == 'read' then " + read + " end " + write
        assert clients[4].must('EVAL', hinted, 2, *keys, 'read') == [b'0', b'0'], 'hint seed'
        before = stats(c)
        c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 1000000)
        # Arrival order across sockets does not establish execution order. The
        # writer must be fifth in the cut window, not merely fifth in send().
        for x in clients[:4]:
            c.must('DEBUG', 'SCRIPT-STAGE-WATCH', x.must('CLIENT', 'ID'))
            x.send('EVAL_RO', read, 2, *keys)
            wait(lambda: stats(c)['script_stage_watch_tasks'] == 1,
                 'reader never pinned its cut and entered READ')
        c.must('DEBUG', 'SCRIPT-STAGE-WATCH', 0)
        if select.select([x.sock for x in clients[:4]], [], [], 0)[0]:
            # The debug window elapsed while arming; consume and verify this
            # attempt, then re-arm on fresh connections rather than skipping.
            for x in clients[:4]: assert x.read() == [b'0', b'0']
            return False
        clients[4].send('EVAL', hinted, 2, *keys, 'write')
        wait(lambda: stats(c)['script_crossshard_window_waits'] >
             before['script_crossshard_window_waits'], 'fifth script never entered FIFO')
        c.must('CLIENT', 'PAUSE', 10000, 'WRITE')
        for x in clients[:4]: assert x.read() == [b'0', b'0']
        assert c.must('MGET', *keys) == [b'0', b'0'], 'paused FIFO head wrote'
        assert not select.select([clients[4].sock], [], [], .05)[0], 'paused script retired'
        c.must('CLIENT', 'UNPAUSE')
        assert clients[4].read() == [1, 1]
        assert c.must('MGET', *keys) == [b'1', b'1']
        after = stats(c)
        assert after['script_crossshard_window_refusals'] == 0
        path = (after['script_readonly_hint_uses'] - before['script_readonly_hint_uses'],
                after['script_claim_first_starts'] - before['script_claim_first_starts'])
        assert path == (1, 0), ('FIFO writer did not run from its read-only hint', path)
        c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 0)
        # 1.1 claim-first writer: it never waits in the FIFO, so PAUSE WRITE itself must hold it.
        c.must('CLIENT', 'PAUSE', 10000, 'WRITE')
        clients[0].send('EVAL', write, 2, *keys)
        assert not select.select([clients[0].sock], [], [], .2)[0], 'claim-first script ran during PAUSE WRITE'
        assert c.must('MGET', *keys) == [b'1', b'1'], 'claim-first script wrote during PAUSE WRITE'
        c.must('CLIENT', 'UNPAUSE')
        assert clients[0].read() == [2, 2]
        resumed = stats(c)
        started = resumed['script_claim_first_starts'] - after['script_claim_first_starts']
        assert started == 1, ('the paused writer did not run claim-first', started)
    finally:
        c.must('CLIENT', 'UNPAUSE')
        c.must('DEBUG', 'SCRIPT-STAGE-DEFER', 0)
        c.must('DEBUG', 'SCRIPT-STAGE-WATCH', 0)
        for x in clients: x.close()
        settle(c)
    return True


def trimmed_stream_removal(c, port, key):
    # Trim real node accounting before removing a stream with a registered group
    # reader. Sequential DEL only: the parked wave-10 pipelined boundary is separate.
    key += '\r\nstream'
    group = 'wave9\r\ngroup'
    c.must('DEL', key)
    for i in range(1, 241): c.must('XADD', key, str(i)+'-0', 'f', 'v')
    removed = c.must('XTRIM', key, 'MAXLEN', '~', 20)
    assert removed > 0 and c.must('XLEN', key) == 240 - removed
    c.must('XGROUP', 'CREATE', key, group, '$')
    with contextlib.closing(Conn('127.0.0.1', port)) as reader:
        reader.send('XREADGROUP', 'GROUP', group, 'consumer', 'BLOCK', 0, 'STREAMS', key, '>')
        blocked(c, 1)
        assert c.must('DEL', key) == 1
        error = reader.read()
        assert isinstance(error, RespError) and str(error).startswith('NOGROUP'), error
        assert '\r' not in str(error) and '\n' not in str(error), error
        assert reader.must('PING') == b'PONG', 'sanitized removal reply broke framing'
    blocked(c, 0)


def run(port):
    with contextlib.closing(Conn('127.0.0.1', port, timeout=8)) as c:
        keys = pair(c, 'wave9:' + uuid.uuid4().hex + ':')
        exec_wakeup(c, port, keys)
        escalated_wakeup(c, port, keys)
        claimed_wakeup(c, port, keys)
        fifo_pause(c, port, keys)
        trimmed_stream_removal(c, port, keys[0])
        print(json.dumps(dict(wave9='PASS', contracts=['EXEC repeated-key wakeup',
            'escalated script commit wakeup (stale-hint form)', 'claim-first script commit wakeup',
            'FIFO PAUSE WRITE (stale-hint form)', 'claim-first PAUSE WRITE',
            'trim accounting/removal/sanitized NOGROUP'])), flush=True)

if __name__ == '__main__': run(int(sys.argv[1]))
