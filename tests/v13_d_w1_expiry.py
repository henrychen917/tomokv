#!/usr/bin/env python3
"""Observe real lazy reaps, a subsequent foreign invalidation, and a root over the old count cap."""
import argparse
from contextlib import ExitStack, closing
from pathlib import Path
from threading import Thread
from time import sleep

from _lib import Conn, encode, info
from notify_order import barrier, poll
from rlhash_lane import boot


def settled(admin):
    poll(lambda: not int(info(admin)['pubsub_inflight']), 'pending publications')


def expiry(admin, port, verb):
    key = f'lazy:{verb}'.encode()
    with closing(Conn('127.0.0.1', port)) as reader:
        reader.must('HELLO', 3)
        assert reader.must('CLIENT', 'TRACKING', 'ON', 'NOLOOP') == b'OK'
        if verb == 'HGETALL':
            assert admin.must('HSET', key, 'field', 'v') == 1
        else:
            assert admin.must('SET', key, 'v') == b'OK'
        assert admin.must('PEXPIRE', key, 50) == 1
        sleep(.08)
        assert isinstance(admin.must('MEMORY', 'USAGE', key), int), 'elapsed key not resident'
        before = int(info(admin)['expired_keys'])
        expected = {'GET': None, 'MGET': [None], 'HGETALL': []}[verb]
        assert reader.must(verb, key) == expected, 'expired read'
        assert int(info(admin)['expired_keys']) == before + 1, 'read must physically delete one'
        settled(admin)
        assert reader.must('PING') == b'PONG', 'NOLOOP self invalidation'
        assert admin.must('SET', key, 'changed') == b'OK'
        settled(admin)
        result = reader.must('PING')
        assert result == [b'invalidate', [key]], ('missing external invalidation', result)
        assert reader.read() == b'PONG', 'duplicate invalidation'


def reregister(admin, port):
    key = b'y{t}'
    with closing(Conn('127.0.0.1', port)) as reader:
        reader.must('HELLO', 3)
        assert reader.must('CLIENT', 'TRACKING', 'ON') == b'OK'
        assert reader.must('MULTI') == b'OK'
        for cmd in [('MSET', 'x{t}', '1', key, '2'), ('PEXPIRE', key, 100), ('GET', key)]:
            assert reader.must(*cmd) == b'QUEUED'
        assert reader.must('EXEC') == [b'OK', 1, b'2']
        sleep(.11)
        assert isinstance(admin.must('MEMORY', 'USAGE', key), int), 'elapsed key not resident'
        assert reader.must('MGET', 'x{t}', key) == [b'1', None]

        def drain():
            settled(admin)
            reader.send('PING')
            frames = []
            while True:
                item = reader.read()
                if item == b'PONG':
                    return frames
                frames.append(item)

        first = drain()
        assert admin.must('SET', key, 'new') == b'OK'
        second = drain()
        assert first == second == [[b'invalidate', [key]]], ('old GET, fresh MGET', first, second)


def unlimited(admin, port):
    assert admin.must('CONFIG', 'SET', 'client-output-buffer-limit', 'pubsub 0 0 0') == b'OK'
    assert admin.must('CONFIG', 'SET', 'notify-keyspace-events', 'E$') == b'OK'
    channel = b'__keyevent@0__:set'
    with closing(Conn('127.0.0.1', port)) as subscriber:
        assert subscriber.must('SUBSCRIBE', channel) == [b'subscribe', channel, 1]
        before = int(info(admin)['notify_events_dropped'])
        keys = [f'root:{i}'.encode() for i in range(1025)]
        admin.raw(encode('MULTI') + b''.join(encode('SET', key, 'v') for key in keys) + encode('EXEC'))
        assert admin.read() == b'OK'
        for i in range(len(keys)):
            assert admin.read() == b'QUEUED', i
        assert admin.read() == [b'OK'] * len(keys)
        settled(admin)
        frames = barrier(subscriber)
        delta = int(info(admin)['notify_events_dropped']) - before
        assert frames == [[b'message', channel, key] for key in keys] and not delta, (
            'unlimited root lost or reordered events', len(frames), delta)


def held(admin, port, writers=4, each=5000):
    """Writers that outrun a small limit wait. Their events arrive in order and none is lost."""
    assert admin.must('CONFIG', 'SET', 'client-output-buffer-limit', 'pubsub 65536 0 0') == b'OK'
    assert admin.must('CONFIG', 'SET', 'notify-keyspace-events', 'E$') == b'OK'
    channel = b'__keyevent@0__:set'
    keys = [[b'held:%d:%05d:' % (w, i) + b'x' * 64 for i in range(each)] for w in range(writers)]
    before = int(info(admin)['notify_events_dropped'])
    with ExitStack() as stack:
        subscriber, *drivers = [stack.enter_context(closing(Conn('127.0.0.1', port)))
                                for _ in range(1 + writers)]
        assert subscriber.must('SUBSCRIBE', channel) == [b'subscribe', channel, 1]
        senders = [Thread(target=driver.raw, daemon=True,
                          args=(b''.join(encode('SET', key, 'v') for key in batch),))
                   for driver, batch in zip(drivers, keys)]
        for sender in senders:
            sender.start()
        frames = [subscriber.read() for _ in range(writers * each)]
        for w, batch in enumerate(keys):
            got = [frame[2] for frame in frames if frame[2].startswith(b'held:%d:' % w)]
            assert got == batch, ('writer', w, 'lost or reordered', len(got))
            assert [drivers[w].read() for _ in batch] == [b'OK'] * each
        for sender in senders:
            sender.join(10)
        assert int(info(admin)['notify_events_dropped']) == before


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--port', type=int, required=True)
    cases = ('GET', 'HGETALL', 'MGET', 'unlimited', 'held', 'reregister')
    p.add_argument('--only', choices=cases, nargs='+')
    args = p.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    failures = 0
    for strict in (0, 1):
        for db in (1, 16):
            for rl in (0, 1):
                label = f'strict{strict}-db{db}-rl{rl}'
                with boot(args.binary, args.port, args.cores, args.output / label, read_local=rl,
                          extra=('--strict-order', str(strict), '--databases', str(db),
                                 '--bind', '127.0.0.1')), closing(Conn('127.0.0.1', args.port)) as admin:
                    assert admin.must('DEBUG', 'SET-ACTIVE-EXPIRE', 0) == b'OK'
                    for case in (args.only or cases):
                        try:
                            if case == 'reregister':
                                reregister(admin, args.port)
                            elif case == 'unlimited':
                                unlimited(admin, args.port)
                            elif case == 'held':
                                held(admin, args.port)
                            else:
                                expiry(admin, args.port, case)
                            print('PASS', label, case, flush=True)
                        except Exception as error:
                            failures += 1
                            print('FAIL', label, case, repr(error)[:256], flush=True)
    return int(bool(failures))


if __name__ == '__main__':
    raise SystemExit(main())
