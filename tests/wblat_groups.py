#!/usr/bin/env python3
"""Endpoint-only policy-2 witnesses; caller owns the loopback test listener.

Bounded fresh attempts require a real group/owner-busy window. No throughput
measurement, server startup, tolerance widening, or skipped window.
"""
import argparse
from contextlib import closing
import select
import time

import _lib
from wb_complete_wait import reply_order


def wait_until(predicate, message, seconds=3):
    end = time.monotonic() + seconds
    while not predicate():
        assert time.monotonic() < end, message
        time.sleep(.0001)


def away(port, *owners):
    misses = []
    try:
        for _ in range(128):
            c = _lib.Conn('127.0.0.1', port, timeout=5)
            if c.must('DEBUG', 'IO-THREAD') not in owners:
                return c
            misses.append(c)
        raise AssertionError('could not place IO away from the slow owner')
    finally:
        for c in misses:
            c.close()


def normal_tail(admin, port):
    key = 'wblat2:held:value'
    admin.must('SET', key, 'v')
    left, right, left_owner, right_owner = _lib.cross_owner_pair(admin, 'wblat2:held:tail')
    value_owner = admin.must('DEBUG', 'SHARDS', key)[0][1]
    # INFO is Heavy: observing on an unfinished owner's IO would legitimately
    # release this prefix through the owner-busy escape, not a timer.
    with closing(away(port, value_owner, left_owner, right_owner)) as observer:
        witnessed = False
        for attempt in range(8):
            before = int(_lib.info(observer, 'WRITEBACK')['wb_holds_started'])
            observer.must('DEBUG', 'ATOMIC-COMMIT-HOLD', 1)
            with closing(_lib.Conn('127.0.0.1', port, timeout=5)) as c:
                try:
                    c.raw(_lib.encode('GET', key) * 15 + _lib.encode('MSET', left, 'a', right, 'b'))
                    wait_until(lambda: int(_lib.info(observer, 'stats')['atomic_inflight']) > 0,
                               'normal tail never entered the held atomic window')
                    # Small TCP deliveries can be split into distinct IF/ID groups.
                    # Re-arm on fresh state until this attempt really holds a prefix.
                    deadline = time.monotonic() + .1
                    while time.monotonic() < deadline:
                        holds = int(_lib.info(observer, 'WRITEBACK')['wb_holds_started'])
                        if holds > before:
                            witnessed = True
                            break
                        if select.select([c.sock], [], [], 0)[0]:
                            break
                        time.sleep(.0001)
                    if witnessed:
                        assert not select.select([c.sock], [], [], .02)[0], 'normal group acquired a timer/loop escape'
                        # A later parse pass cannot alter the earlier held group's cut.
                        c.raw(_lib.encode('ECHO', 'later-group'))
                        assert not select.select([c.sock], [], [], .01)[0], 'later arrivals released the old normal group'
                finally:
                    observer.must('DEBUG', 'ATOMIC-COMMIT-HOLD', 0)
                assert [c.read() for _ in range(16)] == [b'v'] * 15 + [b'OK']
                if witnessed:
                    assert c.read() == b'later-group'
                    assert c.must('PING') == b'PONG'
                    break
        assert witnessed, 'normal same-pass group hold never opened in eight fresh attempts'
    admin.must('DEL', key, left, right)
    print('PASS policy-2 normal held-tail release and later-pass ordering', flush=True)


def held_disconnect(admin, port):
    key = 'wblat3:close:value'
    left, right, _, _ = _lib.cross_owner_pair(admin, 'wblat3:close:tail')
    admin.must('SET', key, 'v')
    baseline = int(_lib.info(admin, 'clients')['connected_clients'])
    witnessed = False
    for _ in range(8):
        before = int(_lib.info(admin, 'WRITEBACK')['wb_dormant_starts'])
        admin.must('DEBUG', 'ATOMIC-COMMIT-HOLD', 1)
        with closing(_lib.Conn('127.0.0.1', port, timeout=5)) as c:
            try:
                c.raw(_lib.encode('GET', key) * 15 + _lib.encode('MSET', left, 'a', right, 'b'))
                wait_until(lambda: int(_lib.info(admin, 'stats')['atomic_inflight']) > 0,
                           'disconnect tail never entered the held atomic window')
                deadline = time.monotonic() + .1
                while time.monotonic() < deadline:
                    if int(_lib.info(admin, 'WRITEBACK')['wb_dormant_starts']) > before:
                        witnessed = True
                        break
                    if select.select([c.sock], [], [], 0)[0]:
                        break
                    time.sleep(.0001)
                c.close()
            finally:
                admin.must('DEBUG', 'ATOMIC-COMMIT-HOLD', 0)
        wait_until(lambda: int(_lib.info(admin, 'stats')['atomic_inflight']) == 0,
                   'disconnected accepted work did not finish')
        wait_until(lambda: int(_lib.info(admin, 'clients')['connected_clients']) <= baseline,
                   'dormant lifetime pin survived disconnect and completion')
        if witnessed:
            break
    assert witnessed, 'disconnect never caught a dormant connection in eight fresh attempts'
    # Reuse the freed slot, then let the following owner-busy test change words
    # that used to name the disconnected client's subscription.
    with closing(_lib.Conn('127.0.0.1', port, timeout=5)) as c:
        assert c.must('GET', key) == b'v'
    assert admin.must('MGET', left, right) == [b'a', b'b']
    admin.must('DEL', key, left, right)
    print('PASS policy-2 dormant disconnect, accepted writes, and ready-slot reuse', flush=True)


def owner_busy(admin, port):
    list_key = 'wblat2:slow:list'
    admin.must('DEL', list_key)
    for _ in range(300):
        admin.must('RPUSH', list_key, *(['payload'] * 10000))
    owner = admin.must('DEBUG', 'SHARDS', list_key)[0][1]
    with closing(away(port, owner)) as observer, closing(away(port, owner)) as blocker:
        busy_key = None
        for i in range(4096):
            candidate = f'wblat2:owner:{i}'
            if observer.must('DEBUG', 'SHARDS', candidate)[0][1] == owner:
                busy_key = candidate
                break
        assert busy_key is not None, 'no ordinary key on the list owner'
        observer.must('SET', busy_key, 'owned')
        won = False
        for attempt in range(8):
            with closing(away(port, owner)) as victim:
                before = int(_lib.info(observer, 'WRITEBACK')['wb_partial_owner_busy'])
                blocker.raw(_lib.encode('LPOS', list_key, 'absent'))
                wait_until(lambda: _lib.info(observer, 'WRITEBACK')[f'wb_thread_{owner}_running_slow'] == '1'
                           or select.select([blocker.sock], [], [], 0)[0],
                           'LPOS start/completion missing')
                if select.select([blocker.sock], [], [], 0)[0]:
                    assert blocker.read() is None
                    continue
                victim.raw(_lib.encode('PING') + _lib.encode('GET', busy_key))
                assert victim.read() == b'PONG'
                before_tail = not select.select([blocker.sock], [], [], 0)[0]
                assert blocker.read() is None
                assert victim.read() == b'owned'
                wait_until(lambda: int(_lib.info(observer, 'WRITEBACK')['wb_sends']) > 0,
                           'writeback counters did not publish')
                after = int(_lib.info(observer, 'WRITEBACK')['wb_partial_owner_busy'])
                if before_tail and after > before:
                    won = True
                    break
        assert won, 'owner-busy partial-send window never opened in eight fresh attempts'
        observer.must('DEL', busy_key, list_key)
    print('PASS policy-2 ordinary prefix released while its owner runs another client\'s LPOS', flush=True)



def script_word(admin, port):
    left, right, left_owner, right_owner = _lib.cross_owner_pair(admin, 'wblat2:script')
    split = _lib.info(admin, 'SERVER')['thread_mode'] == '2s'
    body = ("local n=0; for i=1,12000000 do n=n+i end; "
            "redis.call('SET',KEYS[1],'a'); redis.call('SET',KEYS[2],'b'); return n")
    witnessed = False
    with closing(_lib.Conn('127.0.0.1', port, timeout=5)) as script:
        io = script.must('DEBUG', 'IO-THREAD')
        blocked = {io, left_owner, right_owner}
        observers = []
        try:
            for _ in range(128):
                observer = _lib.Conn('127.0.0.1', port, timeout=5)
                observers.append(observer)
                observer_io = observer.must('DEBUG', 'IO-THREAD')
                if observer_io not in blocked:
                    break
            else:
                raise AssertionError('no independent script-word observer')
            # INFO is itself ConfigRoute/Heavy. Its own IO word is armed while
            # it reads WRITEBACK, so it can neither witness the script starting
            # nor be required to clear inside that same INFO invocation.
            observer_word = f'wb_thread_{observer_io}_running_slow'
            def script_words():
                row = _lib.info(observer, 'WRITEBACK')
                assert row[observer_word] == '1', 'INFO observer did not arm its own slow word'
                words = {k: v for k, v in row.items()
                         if k.endswith('_running_slow') and k != observer_word}
                assert words, 'script-word observer has no independent owners'
                return words
            wait_until(lambda: all(v == '0' for v in script_words().values()),
                       'script owners were not idle before arming')
            front_before = int(_lib.info(observer, 'stats')['script_front_runs'])
            for _ in range(8):
                script.raw(_lib.encode('EVAL', body, 2, left, right))
                while not select.select([script.sock], [], [], 0)[0]:
                    row = script_words()
                    running = ([row[f'wb_thread_{io}_running_slow']] if split else
                               list(row.values()))
                    witnessed |= '1' in running
                assert script.read() == 12000000 * 12000001 // 2
                if witnessed:
                    break
            assert witnessed, 'script slow-owner publication never appeared in eight fresh executions'
            if split:
                assert int(_lib.info(observer, 'stats')['script_front_runs']) > front_before, 'split IO RUN did not execute'
            wait_until(lambda: all(v == '0' for v in script_words().values()),
                       'script left its slow word armed')
        finally:
            for observer in observers:
                observer.close()
    admin.must('DEL', left, right)
    print('PASS policy-2 slow word brackets script RUN and clears after completion', flush=True)


def continuation_wakes(admin, port):
    """Finished prefixes and IO-resumed tails, with an observed blocking window."""
    for atomic in (0, 1):
        admin.must('CONFIG', 'SET', 'atomic', atomic)
        for verb in ('BLMOVE', 'BRPOPLPUSH'):
            source, middle, _, _ = _lib.cross_owner_pair(admin, f'integfix:{atomic}:{verb}')
            target = middle + ':destination'
            admin.must('DEL', source, middle, target)
            with closing(_lib.Conn('127.0.0.1', port, timeout=3)) as first, \
                 closing(_lib.Conn('127.0.0.1', port, timeout=3)) as second:
                def move(left, right):
                    return ((verb, left, right, 'LEFT', 'RIGHT', 0) if verb == 'BLMOVE'
                            else (verb, left, right, 0))
                for c, left, right in ((first, source, middle), (second, middle, target)):
                    c.raw(_lib.encode('ECHO', 'prefix') + _lib.encode(*move(left, right)) +
                          _lib.encode('ECHO', 'suffix'))
                    assert c.read() == b'prefix', 'finished prefix waited for a blocking tail'
                wait_until(lambda: int(_lib.info(admin, 'clients')['blocked_clients']) == 2,
                           'publication-chain waiters never registered')
                # Script publication wakes one move, whose publication must wake
                # the next. Both continuations happen before their Op is Done.
                assert admin.must('EVAL', "return redis.call('LPUSH',KEYS[1],'value')", 1, source) == 1
                for c in (first, second):
                    assert [c.read(), c.read()] == [b'value', b'suffix']
                    assert c.must('PING') == b'PONG'
            assert admin.must('LRANGE', target, 0, -1) == [b'value']
            admin.must('DEL', source, middle, target)
        for resp in (2, 3):
            for group in (False, True):
                key = f'integfix:stream:{atomic}:{resp}:{group}'
                admin.must('DEL', key)
                admin.must('XADD', key, '1-0', 'f', 'old')
                if group: admin.must('XGROUP', 'CREATE', key, 'g', '$')
                with closing(_lib.Conn('127.0.0.1', port, timeout=3)) as c:
                    c.must('HELLO', resp)
                    command = (('XREADGROUP', 'GROUP', 'g', 'c') if group else ('XREAD',))
                    command += ('BLOCK', 0, 'STREAMS', key, '>' if group else '$')
                    c.raw(_lib.encode('ECHO', 'prefix') + _lib.encode(*command) +
                          _lib.encode('ECHO', 'suffix'))
                    assert c.read() == b'prefix'
                    wait_until(lambda: int(_lib.info(admin, 'clients')['blocked_clients']) == 1,
                               'stream continuation never registered')
                    admin.must('XADD', key, '2-0', 'f', 'wake')
                    expected = [key.encode(), [[b'2-0', [b'f', b'wake']]]]
                    assert c.read() == ([expected] if resp == 2 else expected)
                    assert c.read() == b'suffix'
                    assert c.must('PING') == b'PONG'
                admin.must('DEL', key)
    print('PASS policy-2 blocking prefixes, script publication chains, XREAD/XREADGROUP continuations', flush=True)


def run(port):
    with closing(_lib.Conn('127.0.0.1', port, timeout=5)) as admin:
        assert admin.must('CONFIG', 'GET', 'wb-policy') == [b'wb-policy', b'2']
        reply_order(admin, port)
        normal_tail(admin, port)
        held_disconnect(admin, port)
        owner_busy(admin, port)
        script_word(admin, port)
        continuation_wakes(admin, port)
    print('PASS policy-2 live groups: ordered depth 129, held tail, later arrivals, owner busy', flush=True)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--port', type=int, required=True)
    run(p.parse_args().port)
