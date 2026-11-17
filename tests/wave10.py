#!/usr/bin/env python3
"""Scripting compatibility across real optimistic retries and escalation.

The execfair gate job supplies all mode/engine/atomic legs and owns the server.
Reuse at412's witnessed nine-conflict schedule; no absent window can pass.
1.1: a writing cross-owner script claims first, so the schedule runs each shape on the stale
read-only hint form (its 'read' call teaches the IO a read-only hint; its 'write' call then
retries and escalates as in v1.0). Each shape also runs at412's claim-first schedule.
"""
import contextlib
import json
import sys
from _lib import Conn
from at412 import claimed, conflicts, invocation, pair, settle


def shaped(admin, shape, keys, body, name):
    """`body` invoked in one compatibility shape: shebang flags, an upper-case EVALSHA digest,
    or FCALL of a mixed-case function through an upper-case name."""
    if shape == 'header':
        return ('EVAL', '#!lua flags=allow-oom\n' + body, 2, *keys)
    if shape == 'sha-case':
        call = list(invocation(admin, 'EVALSHA', keys, body))
        call[1] = call[1].upper()
        return tuple(call)
    admin.must('FUNCTION', 'LOAD', 'REPLACE',
        '#!lua name=' + name.lower() + '\nredis.register_function{' +
        "function_name='" + name + "',callback=function(KEYS,ARGV) " + body + ' end}')
    return ('FCALL', name.upper(), 2, *keys)


def main(port):
    results = []
    with contextlib.closing(Conn('127.0.0.1', port, timeout=5)) as admin:
        # Numeric command arguments stay rooted through the complete child call.
        # Registration happens under the restricted initialization environment;
        # the retained callback gains its runtime redis API before invocation.
        body = "return {redis.call('INCRBY',KEYS[1],1),redis.call('INCRBY',KEYS[2],1)}"
        hinted = ("if ARGV[1] == 'read' then return {redis.call('GET',KEYS[1]),"
                  "redis.call('GET',KEYS[2])} end " + body)
        for shape in ('header', 'sha-case', 'function-case'):
            keys = pair(admin, 'wave10:' + shape, False)
            call = shaped(admin, shape, keys, hinted, 'Wave10Case')
            optimistic = conflicts(admin, port, keys, call + ('write',), False, seed=call + ('read',))
            settle(admin)
            claim_keys = pair(admin, 'wave10-claim:' + shape, False)
            claim_first = claimed(admin, port, claim_keys,
                                  shaped(admin, shape, claim_keys, body, 'Wave10Plain'), False)
            settle(admin)
            results.append(dict(shape=shape, optimistic=optimistic, claim_first=claim_first))
    print(json.dumps(dict(passed=True, witnesses=results)), flush=True)


if __name__ == '__main__':
    main(int(sys.argv[1]))
