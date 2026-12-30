#!/usr/bin/env python3
"""C.C14, L.L08 over real sockets: connections with live deliveries move between workers.

Needs a server built with -DTOMO_TEST_CLIENT_MOVE. DEBUG CLIENT-LB <client id> then moves that
connection to the worker of the connection that asks. A subscriber that is also a REDIRECT target,
a tracking client, the tracking client that redirects, and a publisher keep moving. The publisher
waits for each reply before its next message. The subscriber must get every message once and in
order, and every key written after it was cached must be invalidated exactly once.
"""
import argparse
from collections import Counter
from contextlib import ExitStack, closing
from pathlib import Path
import queue
import random
from threading import Event, Thread
import time
import traceback

from _lib import Conn, info, lbsignals
from notify_order import poll
from rlhash_lane import boot
from v13_delivery_live import connections

CHANNELS, KEYS = 16, 64


def moving(port, wanted):
    with ExitStack() as stack:
        connect = lambda: stack.enter_context(closing(Conn('127.0.0.1', port)))
        admin = connect()
        askers = connections(stack, admin, port, {t.tid for t in lbsignals(admin).threads})
        roles = {name: connect() for name in ('subscriber', 'publisher', 'reader', 'source')}
        subscriber, publisher, reader, source = roles.values()
        writer = connect()
        ids = {name: conn.must('CLIENT', 'ID') for name, conn in roles.items()}
        reader.must('HELLO', 3)
        reader.must('CLIENT', 'TRACKING', 'ON')
        source.must('CLIENT', 'TRACKING', 'ON', 'REDIRECT', ids['subscriber'])
        names = [b'live:%d' % i for i in range(CHANNELS)]
        subscriber.send('SUBSCRIBE', b'__redis__:invalidate', *names)
        for _ in range(CHANNELS + 1):
            assert subscriber.read()[0] == b'subscribe'

        errors, redirected = [], queue.Queue()
        stop, rounds, published, received = Event(), 0, 0, 0

        def cache():
            nonlocal rounds
            last = {}
            while not stop.is_set():
                key, other = (b'%s:%d' % (kind, rounds % KEYS) for kind in (b'direct', b'redirect'))
                assert reader.must('GET', key) == last.get(key), 'a stale or wrong value'
                assert source.must('GET', other) == last.get(other), 'a stale or wrong value'
                last[key] = last[other] = b'%d' % rounds
                writer.must('MSET', key, rounds, other, rounds)
                assert reader.read() == [b'invalidate', [key]], 'direct invalidation'
                assert redirected.get(timeout=30) == [other], 'redirected invalidation'
                rounds += 1

        def publish():
            nonlocal published
            while not stop.is_set():
                assert publisher.must('PUBLISH', names[published % CHANNELS], published) == 1
                published += 1

        def receive():
            nonlocal received
            while (message := subscriber.read())[2] != b'end':
                kind, channel, data = message
                assert kind == b'message', message
                if channel == b'__redis__:invalidate':
                    redirected.put(data)
                    continue
                expected = names[received % CHANNELS], b'%d' % received
                assert (channel, data) == expected, ('lost, repeated or overtaken', expected, data)
                received += 1

        def guarded(work):
            try:
                work()
            except BaseException as error:
                errors.append(f'{work.__name__}: {error!r}')
                stop.set()

        threads = {work: Thread(target=guarded, args=(work,), daemon=True)
                   for work in (cache, publish, receive)}
        for thread in threads.values():
            thread.start()

        # The balancer knows a client by the observation of its worker, once per second.
        outcome = lambda: tuple(int(info(admin, 'LB')['tomokv_clientlb_' + name])
                                for name in ('moves', 'refused'))
        moves, asked, deadline = Counter(dict.fromkeys(roles, 0)), Counter(), time.monotonic() + 60
        while min(moves.values()) < wanted and not errors:
            assert time.monotonic() < deadline, ('too few moves', moves, asked)
            role, before = min(moves, key=moves.get), outcome()
            asker = random.choice(list(askers.values()))
            asker.send('DEBUG', 'CLIENT-LB', ids[role])
            reply = asker.read()
            if reply != b'OK':
                asked[str(reply)] += 1
                time.sleep(.005)
                continue
            poll(lambda: outcome() != before, 'a decision about the move')
            moves[role] += outcome()[0] > before[0]
            asked['refused'] += outcome()[1] > before[1]
        stop.set()
        for work in (cache, publish):
            threads[work].join(30)
        writer.must('PUBLISH', names[0], 'end')
        threads[receive].join(30)
        assert not errors, errors
        assert not any(thread.is_alive() for thread in threads.values()), 'a reply is missing'
        assert received == published, (received, published)
        poll(lambda: info(admin)['pubsub_inflight'] == '0', 'nothing in flight')
        assert reader.must('PING') == b'PONG' and redirected.empty(), 'a repeated invalidation'
        print(f'  moved {dict(moves)}, refused {asked["refused"]}; {published} messages, '
              f'{rounds} keys each way')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--moves', type=int, default=50, help='of each connection')
    p.add_argument('--strict', type=int, nargs='+', default=[0, 1],
                   help='0 alone for an image without the strict engine')
    p.add_argument('--only', help='one label, such as uring-strict0-db1')
    args = p.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    failures = 0
    for engine in ('epoll', 'uring'):
        for strict in args.strict:
            for db in (1, 16):
                label = f'{engine}-strict{strict}-db{db}'
                if args.only not in (None, label):
                    continue
                try:
                    with boot(args.binary, args.port, args.cores, args.output / label, engine=engine,
                              extra=('--strict-order', str(strict), '--databases', str(db),
                                     '--client-lb', '1', '--bind', '127.0.0.1')):
                        moving(args.port, args.moves)
                    print('PASS', label, flush=True)
                except Exception as error:
                    failures += 1
                    line = [f.lineno for f in traceback.extract_tb(error.__traceback__)
                            if f.filename == __file__][-1]
                    print('FAIL', label, 'line', line, repr(error)[:600], flush=True)
    return int(bool(failures))


if __name__ == '__main__':
    raise SystemExit(main())
