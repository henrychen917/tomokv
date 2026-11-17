#!/usr/bin/env python3
"""CONFIG transitions while EXEC/script fragments are demonstrably pending.

1.1: 'exec' arms on await_parked_exec (fused EXEC has no arrival fast polls); 'script' runs
on the stale read-only hint form, the only writing-script form with an optimistic READ park and
an OCC replay; 'claim' is the claim-first script, held at APPLY by SCRIPT-APPLY-DEFER. It runs
last, so a failure there cannot hide the WAIT transition checks.
"""
from concurrent.futures import ThreadPoolExecutor
import sys
import time
import uuid
from authfix import Resp
from _lib import encode
from latencyfix import histogram
from wave8 import await_counter, await_parked_exec, counters, queue_exec

SCRIPT = "return {redis.call('INCRBY',KEYS[1],1),redis.call('INCRBY',KEYS[2],1)}"
HINTED = ("if ARGV[1] == 'read' then return {redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])} end "
          + SCRIPT)


def pending_case(admin, port, case):
    for attempt in range(3):
        names = ['wave8b:' + uuid.uuid4().hex + ':' + str(i) for i in range(256)]
        routes = admin.cmd('DEBUG', 'SHARDS', *names)
        keys = [names[0], next(k for k, r in zip(names, routes) if r[1] != routes[0][1])]
        assert admin.cmd('MSET', keys[0], 0, keys[1], 0) == b'OK'
        assert admin.cmd('CONFIG', 'SET', 'latency-tracking', 'yes') == b'OK'
        debug = dict(exec='TXN-PLACE-DEFER', script='SCRIPT-STAGE-DEFER',
                     claim='SCRIPT-APPLY-DEFER')[case]
        with Resp(port) as client, ThreadPoolExecutor(1) as pool:
            if case == 'script':
                seeded = client.cmd('EVAL', HINTED, 2, *keys, 'read')
                assert seeded == [b'0', b'0'], seeded
            assert admin.cmd('CONFIG', 'RESETSTAT') == b'OK'
            before = counters(admin)
            assert admin.cmd('DEBUG', debug, 400000) == b'OK'
            try:
                if case == 'exec':
                    queue_exec(client, keys)
                elif case == 'script':
                    client.sock.sendall(encode('EVAL', HINTED, 2, *keys, 'write'))
                else:
                    client.sock.sendall(encode('EVAL', SCRIPT, 2, *keys))
                pending = pool.submit(client.read)
                if case == 'exec':
                    await_parked_exec(admin, before)
                else:
                    armed = await_counter(admin, before, 'script_stage_owner_tasks'
                                          if case == 'script' else 'script_apply_owner_tasks')
                    path = (armed['script_readonly_hint_uses'] - before['script_readonly_hint_uses'],
                            armed['script_claim_first_starts'] - before['script_claim_first_starts'])
                    assert path == ((1, 0) if case == 'script' else (0, 1)), (
                        case, 'path (hint uses, claim-first starts)', path)
                assert admin.cmd('CONFIG', 'SET', 'latency-tracking', 'no') == b'OK'
                off_pending = not pending.done()
                if case == 'script':
                    # Change versions during the parked activation; equal values keep
                    # the reply oracle fixed while the retry counter proves replay.
                    for key in keys:
                        assert admin.cmd('SET', key, 0) == b'OK'
                assert admin.cmd('CONFIG', 'SET', 'latency-tracking', 'yes') == b'OK'
                on_pending = not pending.done()
                result = pending.result(timeout=10)
                expected = [1, 1, [b'1', b'1']] if case == 'exec' else [1, 1]
                assert result == expected, (case, result)
            finally:
                assert admin.cmd('DEBUG', debug, 0) == b'OK'
        retried = case != 'script' or counters(admin)['script_group_occ_retries'] > before['script_group_occ_retries']
        if off_pending and on_pending and retried:
            if case == 'script':
                samples = dict(histogram(admin, 'eval', 'incrby'))
                assert samples == dict(eval=1, incrby=2), (case, 'samples after the transition', samples)
            elif case == 'claim':
                # The claim-first script ran Lua before its APPLY park, i.e. before both
                # transitions, and completed after them. Any serial order of the script and
                # the two CONFIG SETs records the EVAL with both INCRBY children, or nothing.
                samples = dict(histogram(admin, 'eval', 'incrby'))
                assert samples in ({}, dict(eval=1, incrby=2)), (
                    case, 'samples after the transition are not those of a serial order', samples)
            break
    else:
        raise AssertionError((case, 'no pending CONFIG transition on three fresh states'))

    # Completed off traffic cannot publish anything, even with old stores.
    assert admin.cmd('CONFIG', 'SET', 'latency-tracking', 'no') == b'OK'
    assert admin.cmd('CONFIG', 'RESETSTAT') == b'OK'
    with Resp(port) as client:
        queue_exec(client, keys)
        assert client.read() == [2, 2, [b'2', b'2']]
        assert client.cmd('EVAL', SCRIPT, 2, *keys) == [3, 3]
    assert dict(histogram(admin, 'exec', 'incr', 'eval', 'incrby', 'mget')) == {}
    assert admin.cmd('CONFIG', 'SET', 'latency-tracking', 'yes') == b'OK'
    with Resp(port) as client:
        queue_exec(client, keys)
        assert client.read() == [4, 4, [b'4', b'4']]
        assert client.cmd('EVAL', SCRIPT, 2, *keys) == [5, 5]
    actual = dict(histogram(admin, 'exec', 'incr', 'eval', 'incrby', 'mget'))
    assert actual == dict(exec=1, incr=2, eval=1, incrby=2, mget=1), actual
    print('PASS wave8b pending', case, 'CONFIG no/yes; exact off/on samples', actual, flush=True)
    assert admin.cmd('CONFIG', 'SET', 'latency-tracking', 'no') == b'OK'


def run(port):
    with Resp(port) as admin:
        for case in ('exec', 'script'):
            pending_case(admin, port, case)

        for enabled_at_wake in (False, True):
            for attempt in range(3):
                assert admin.cmd('CONFIG', 'SET', 'latency-tracking', 'yes') == b'OK'
                assert admin.cmd('CONFIG', 'RESETSTAT') == b'OK'
                with Resp(port) as client, ThreadPoolExecutor(1) as pool:
                    client.sock.sendall(encode('WAIT', 1, 500))
                    pending = pool.submit(client.read)
                    deadline = time.monotonic() + 1
                    blocked = False
                    while not pending.done() and time.monotonic() < deadline:
                        fields = dict(line.split(':', 1) for line in
                                      admin.cmd('INFO', 'clients').decode().splitlines() if ':' in line)
                        if int(fields['blocked_clients']) > 0:
                            blocked = True
                            break
                        time.sleep(.001)
                    assert admin.cmd('CONFIG', 'SET', 'latency-tracking', 'no') == b'OK'
                    if enabled_at_wake:
                        assert admin.cmd('CONFIG', 'SET', 'latency-tracking', 'yes') == b'OK'
                    switched_pending = not pending.done()
                    assert pending.result(timeout=3) == 0
                if blocked and switched_pending:
                    expected = dict(wait=1) if enabled_at_wake else {}
                    assert dict(histogram(admin, 'wait')) == expected
                    break
            else:
                raise AssertionError('WAIT transition window absent on three fresh connections')
            print('PASS wave8b WAIT pending CONFIG transition, enabled at wake', enabled_at_wake)
        assert admin.cmd('CONFIG', 'SET', 'latency-tracking', 'no') == b'OK'

        pending_case(admin, port, 'claim')


if __name__ == '__main__':
    run(int(sys.argv[1]))
