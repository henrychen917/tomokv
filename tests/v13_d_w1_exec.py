#!/usr/bin/env python3
"""Bounded EXEC histories. Check the intermediate push and subsequent foreign write separately.

The mode histories change the tracking mode inside the transaction and compare every reply and
invalidation with Redis 7.4. The histories in flight look for replies that a client may cache and
that no invalidation follows.
"""
import argparse
from contextlib import ExitStack, closing
import hashlib
import itertools
import os
from pathlib import Path
import threading
import time

from _lib import Conn, encode, info
from notify_order import poll
from rlhash_lane import boot
from climonfix4 import directed
from strict_order_lane import oracle


def history(port, name, resp):
    with ExitStack() as stack:
        def connect():
            return stack.enter_context(closing(Conn('127.0.0.1', port)))

        admin, reader = connect(), connect()
        key = f'exec:{name}:{resp}'.encode()
        assert admin.must('SET', key, 'old') == b'OK'
        redirect = []
        if resp == 2:
            receiver = connect()
            redirect = ['REDIRECT', receiver.must('CLIENT', 'ID')]
            assert receiver.must('SUBSCRIBE', '__redis__:invalidate')[0] == b'subscribe'
            push = [b'message', b'__redis__:invalidate', [key]]
            end = [b'pong', b'barrier']
        else:
            reader.must('HELLO', 3)
            receiver = reader
            push = [b'invalidate', [key]]
            end = b'barrier'
        if name != 'inside':
            assert reader.must('CLIENT', 'TRACKING', 'ON', *redirect) == b'OK'
        script = "redis.call('set', KEYS[1], 'v') return redis.call('get', KEYS[1])"
        call = ('EVAL', script, 1, key)
        if name == 'fcall':
            assert admin.must('FUNCTION', 'LOAD', 'REPLACE', '#!lua name=fixture\n'
                              "redis.register_function('change', function(keys,args) "
                              "redis.call('set',keys[1],'v') return redis.call('get',keys[1]) end)") == b'fixture'
            call = ('FCALL', 'change', 1, key)

        children = [('GET', key), call]
        expected = [b'old', b'v']
        intermediate = [push]
        padding = 0
        if name in ('ping', 'large'):
            padding = 1 if name == 'ping' else (1 << 16) - 1
            children, expected, intermediate = [call], [b'v'], []
        if name == 'sets':
            children = [('SET', key, 'a'), ('SET', key, 'b'), call]
            expected, intermediate = [b'OK', b'OK', b'v'], []
        if name == 'inside':
            children = [('CLIENT', 'TRACKING', 'ON', *redirect), ('GET', key)]
            expected, intermediate = [b'OK', b'old'], []
        if name.startswith('arg'):
            index = int(name[3:])
            children = [('GET', key), ('DEL', *(['absent'] * (index - 1)), key)]
            expected = [b'old', 1]
            if index == 4096:
                padding = (1 << 16) - len(children)
        assert reader.must('MULTI') == b'OK'
        if padding:
            reader.raw(encode('PING') * padding)
            for i in range(padding):
                assert reader.read() == b'QUEUED', ('padding', i)
        for child in children:
            assert reader.must(*child) == b'QUEUED', child[0]
        reader.send('EXEC')
        reply = reader.read()
        assert isinstance(reply, list) and len(reply) == padding + len(expected), str(reply)[:160]
        assert reply[:padding] == [b'PONG'] * padding and reply[padding:] == expected, str(reply[-3:])

        def pushes():
            poll(lambda: not int(info(admin)['pubsub_inflight']), 'notification retirement')
            receiver.send('PING', 'barrier')
            observed = []
            while True:
                item = receiver.read()
                if item == end:
                    return observed
                observed.append(item)
        own = pushes()
        assert admin.must('SET', key, 'external') == b'OK'
        other = pushes()
        wanted = (intermediate, [] if name.startswith('arg') else [push])
        assert (own, other) == wanted, (own, other, 'expected', wanted)


# CLIENT TRACKING and CLIENT CACHING as children: steps before MULTI, the children, how the
# transaction ends, and the keys a foreign client writes afterwards. The reader also reads `w`
# between the two, which shows the mode that the transaction left behind.
MODES = {
    'on': ('', 'TRACKING ON, GET a', 'EXEC', 'a a'),
    'redirect': ('', 'TRACKING ON, GET a', 'EXEC', 'a a'),
    'off-on': ('TRACKING ON', 'TRACKING OFF, GET a, TRACKING ON, GET b', 'EXEC', 'a b'),
    'on-off': ('', 'TRACKING ON, GET a, TRACKING OFF, GET b', 'EXEC', 'a b'),
    'off': ('TRACKING ON, GET a', 'TRACKING OFF, GET b', 'EXEC', 'a b'),
    'optin': ('', 'TRACKING ON OPTIN, GET a, CACHING YES, GET b, GET c', 'EXEC', 'a b c'),
    'optin-before': ('TRACKING ON OPTIN, CACHING YES', 'GET a, GET b', 'EXEC', 'a b'),
    'optout': ('', 'TRACKING ON OPTOUT, GET a, CACHING NO, GET b, GET c', 'EXEC', 'a b c'),
    'bcast': ('', 'TRACKING ON BCAST PREFIX mode, GET a', 'EXEC', 'a b'),
    'write-after': ('', 'TRACKING ON, GET a, SET a n, GET b', 'EXEC', 'a b'),
    'write-before': ('', 'TRACKING ON, SET a n, GET a', 'EXEC', 'a'),
    'noloop': ('', 'TRACKING ON NOLOOP, GET a, SET a n, GET b', 'EXEC', 'a b'),
    'refused': ('TRACKING ON', 'TRACKING ON BCAST, GET a', 'EXEC', 'a'),
    'aborted': ('WATCH w', 'TRACKING ON, GET a', 'EXEC', 'a'),
    'aborted-optin': ('WATCH w, TRACKING ON OPTIN, CACHING YES', 'GET a', 'EXEC', 'a'),
    'discarded': ('', 'TRACKING ON, GET a', 'DISCARD', 'a'),
    'discarded-optin': ('TRACKING ON OPTIN, CACHING YES', 'GET a', 'DISCARD', 'a'),
    'mget': ('TRACKING ON', 'MGET a b c', 'EXEC', 'a b c'),
    'watched': ('WATCH a, TRACKING ON', 'EVAL a, GET b', 'EXEC', 'a b'),
    'own-write': ('TRACKING ON', 'SET a n, EVAL a b, SET b n', 'EXEC', 'a b'),
    'script-writes': ('TRACKING ON', 'CHANGE a b, EVAL c', 'EXEC', 'a b c'),
    'script-optin': ('TRACKING ON OPTIN', 'EVAL a, CACHING YES, EVAL b, FCALL c', 'EXEC', 'a b c'),
    'script-optin-before': ('TRACKING ON OPTIN, CACHING YES', 'EVAL a, FCALL b', 'EXEC', 'a b'),
    'script-optout': ('TRACKING ON OPTOUT', 'EVAL a, CACHING NO, EVAL b, FCALL c', 'EXEC', 'a b c'),
    'script-noloop': ('TRACKING ON NOLOOP', 'EVAL a, SET a n, EVAL b', 'EXEC', 'a b'),
    'script-on': ('', 'TRACKING ON, EVAL a, TRACKING OFF, EVAL b', 'EXEC', 'a b'),
}
# Every way a child reads through a script, over one key and over several.
SCRIPT = "local r = {} for i, key in ipairs(KEYS) do r[i] = redis.call('get', key) end return r"
SHA = hashlib.sha1(SCRIPT.encode()).hexdigest()
LIBRARY = ("#!lua name=reads\nredis.register_function{function_name='reads', flags={'no-writes'}, "
           "callback=function(KEYS) " + SCRIPT + " end}")
SCRIPTS = {
    'EVAL': SCRIPT, 'EVAL_RO': SCRIPT, 'EVALSHA': SHA, 'EVALSHA_RO': SHA,
    'FCALL': 'reads', 'FCALL_RO': 'reads',
    'CHANGE': "redis.call('set', KEYS[1], 'n') return redis.call('get', KEYS[2])",
}
for verb in list(SCRIPTS)[:-1]:
    MODES[verb.lower()] = ('TRACKING ON', f'{verb} a', 'EXEC', 'a a')
    MODES[verb.lower() + '-keys'] = ('TRACKING ON', f'{verb} a b c, GET a', 'EXEC', 'a b c')


def one_shard(admin, *keys):
    admin.must('MULTI')
    admin.must('EVAL', 'return 1', len(keys), *keys)
    return admin.must('EXEC') == [1]


def mode_history(port, target, name, resp):
    before, children, end, written = MODES[name]
    with ExitStack() as stack:
        def connect():
            return stack.enter_context(closing(Conn('127.0.0.1', port)))

        def steps(text):
            for step in filter(None, text.split(', ')):
                verb, *rest = step.split()
                if verb in ('TRACKING', 'CACHING'):
                    yield ('CLIENT', *step.split(), *(redirect if rest[0] == 'ON' else ()))
                elif verb in SCRIPTS:
                    yield ('EVAL' if verb == 'CHANGE' else verb, SCRIPTS[verb], len(rest),
                           *(keys[word] for word in rest))
                else:
                    yield (verb, *(keys.get(word, word) for word in rest))

        def pushes():
            if target:
                poll(lambda: not int(info(admin)['pubsub_inflight']), 'notification retirement')
            receiver.send('PING', 'barrier')
            seen = []
            while (item := receiver.read()) not in (b'barrier', [b'pong', b'barrier']):
                seen.append(plain(item))
            return seen

        def plain(item):
            if isinstance(item, list):
                return [plain(part) for part in item]
            return next((letter for letter, key in keys.items() if key.encode() == item), item)

        admin, reader = connect(), connect()
        keys = {k: f'mode:{name}:{resp}:{k}' for k in 'abcw'}
        if target:  # a script in EXEC needs its keys on one shard
            for letter in 'bc':
                while not one_shard(admin, keys['a'], keys[letter]):
                    keys[letter] += '+'
        for key in keys.values():
            admin.must('SET', key, 'old')
        admin.must('SCRIPT', 'LOAD', SCRIPT)
        admin.must('FUNCTION', 'LOAD', 'REPLACE', LIBRARY)
        receiver, redirect = reader, ()
        if resp == 3:
            reader.must('HELLO', 3)
        if resp == 2 or name == 'redirect':
            receiver = connect()
            if resp == 3:
                receiver.must('HELLO', 3)
            redirect = ('REDIRECT', receiver.must('CLIENT', 'ID'))
            if resp == 2:
                receiver.must('SUBSCRIBE', '__redis__:invalidate')
        for step in steps(before):
            reader.must(*step)
        if name.startswith('aborted'):
            admin.must('SET', keys['w'], 'changed')
        reader.must('MULTI')
        for step in steps(children):
            assert reader.must(*step) == b'QUEUED', step
        reader.send(end)
        reply = reader.read()
        observed = {'reply': [str(item) for item in reply] if isinstance(reply, list) else reply,
                    'own': pushes()}
        flags = reader.must('CLIENT', 'TRACKINGINFO')
        observed['flags'] = sorted(flags[b'flags'] if isinstance(flags, dict) else flags[1])
        reader.must('GET', keys['w'])
        for key in (written + ' w').split():
            admin.must('SET', keys[key], 'external')
            observed.setdefault('writes', []).append(pushes())
        return observed


def in_flight(port, rounds=300):
    """Replies in flight while their key changes, beside multi-key writes that make the owners'
    stamps lower bounds. A reply that is out of date needs an invalidation behind it."""
    stop, lost = threading.Event(), {}

    def noise():
        with closing(Conn('127.0.0.1', port)) as c:
            for turn in itertools.takewhile(lambda _: not stop.is_set(), itertools.count()):
                c.raw(b''.join(encode('MSET', *(word for i in range(8)
                                                for word in (f'noise{(turn + i) % 64}', turn)))
                               for _ in range(8)))
                for _ in range(8):
                    c.read()

    def cached(reader, key, commands):
        reader.raw(commands + encode('PING'))
        value = None
        while (item := reader.read()) != b'PONG':
            if isinstance(item, list) and item and item[0] == b'invalidate':
                if item[1] is None or key in item[1]:
                    value = None
            else:
                value = item
        return value

    def stale(reader, key):  # the invalidation is on its way: give it time before judging
        for wait in (0, .005, .05, .5):
            time.sleep(wait)
            seen = []
            reader.send('PING')
            while (item := reader.read()) != b'PONG':
                seen.append(item)
            if any(item[1] is None or key in item[1] for item in seen):
                return False
        return True

    threads = [threading.Thread(target=noise) for _ in range(3)]
    for thread in threads:
        thread.start()
    try:
        with ExitStack() as stack:
            def connect(*tracking):
                c = stack.enter_context(closing(Conn('127.0.0.1', port)))
                if tracking:
                    c.must('HELLO', 3)
                    c.must('CLIENT', 'TRACKING', 'ON', *tracking[1:])
                return c
            writer, looped, silent = connect(), connect('ON'), connect('ON', 'NOLOOP')
            own = {'set': lambda key: encode('SET', key, 'own'),
                   'mset': lambda key: encode('MSET', key, 'own', key + b'2', 'a', key + b'3', 'b')}
            reads = {'get': lambda key: encode('GET', key),
                     'exec': lambda key: encode('MULTI') + encode('GET', key) + encode('EXEC'),
                     'eval': lambda key: encode('EVAL', SCRIPT, 1, key)}
            # Under NOLOOP nobody hears of the client's own write. The read behind it stays enrolled.
            for (first, write), (second, read) in itertools.product(own.items(), reads.items()):
                for i in range(rounds):
                    key = f'silent{i % 64}'.encode()
                    value = cached(silent, key, write(key) + read(key))
                    writer.must('SET', key, 'foreign')
                    if value is not None and stale(silent, key):
                        lost[first, second] = i
                        break
            # Overlapping reads share one claim on the key. An invalidation in front of a read's
            # reply does not cover that reply.
            for i in range(rounds * 10):
                key = f'hot{i % 16}'.encode()
                writer.must('SET', key, 'first')
                for _ in range(12):
                    looped.raw(encode('GET', key) * 2)
                writer.send('SET', key, 'second')
                for _ in range(12):
                    looped.raw(encode('GET', key) * 2)
                writer.read()
                writer.must('SET', key, 'last')
                if cached(looped, key, b'') not in (None, b'last') and stale(looped, key):
                    lost['overlap'] = i
                    break
    finally:
        stop.set()
        for thread in threads:
            thread.join()
    assert not lost, f'stale reply without an invalidation, in round: {lost}'


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--oracle', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--port', type=int, required=True)
    args = p.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    os.environ['STRICTORDER_REDIS'] = str(args.oracle.resolve())
    with oracle(args.port + 1, args.cores, args.output):
        wanted = {(name, resp): mode_history(args.port + 1, False, name, resp)
                  for name in MODES for resp in (2, 3)}
    failures = 0
    for strict in (0, 1):
        for db in (1, 16):
            label = f'strict{strict}-db{db}'
            with boot(args.binary, args.port, args.cores, args.output / label,
                      extra=('--strict-order', str(strict), '--databases', str(db),
                             '--bind', '127.0.0.1')):
                for name in ('eval', 'fcall', 'ping', 'sets', 'arg4095', 'arg4096', 'arg4098',
                             'large', 'inside', 'monitor'):
                    for resp in ((3,) if name == 'monitor' else (2, 3)):
                        try:
                            if name == 'monitor':
                                directed('127.0.0.1', args.port, 'MONITOR-SCRIPT-CMDS')
                            else:
                                history(args.port, name, resp)
                            print('PASS', label, name, resp, flush=True)
                        except Exception as error:
                            failures += 1
                            print('FAIL', label, name, resp, repr(error)[:256], flush=True)
                for atomic in (1,) if strict else (1, 0):
                    try:
                        with closing(Conn('127.0.0.1', args.port)) as c:
                            c.must('CONFIG', 'SET', 'atomic', atomic)
                        in_flight(args.port)
                        print('PASS', label, 'in flight, atomic', atomic, flush=True)
                    except Exception as error:
                        failures += 1
                        print('FAIL', label, 'in flight, atomic', atomic, repr(error)[:400], flush=True)
                for (name, resp), want in wanted.items():
                    try:
                        got = mode_history(args.port, True, name, resp)
                        assert got == want, f'got {got} expected {want}'
                        print('PASS', label, 'mode', name, resp, flush=True)
                    except Exception as error:
                        failures += 1
                        print('FAIL', label, 'mode', name, resp, str(error)[:700], flush=True)
    return int(bool(failures))


if __name__ == '__main__':
    raise SystemExit(main())
