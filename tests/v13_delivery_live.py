#!/usr/bin/env python3
"""B.B30: a stuck subscriber must slow its publisher, not fill the server.

The worker that serves one subscriber runs a long script. Meanwhile one connection publishes in a
single pipeline. The server may queue about one pubsub limit for the stuck worker, no more.
Every message then arrives in order, every PUBLISH is answered, and the subscriber, which reads as
fast as it can, is not closed for a backlog it did not cause. Another subscriber is served
throughout.

A burst that is larger than the limit reaches a subscriber that reads it, wherever its publisher and its
channel are.

The lines of MONITOR use the same room as the messages. Everybody gets a turn there, also when each line and each
message is larger than the room. So do the writers of a worker whose queue of keyspace events is full.
"""
import argparse
from contextlib import ExitStack, closing
from pathlib import Path
import select
import socket
from threading import Event, Thread
import time
import traceback

from _lib import Conn, encode, info, landed, owner_buckets, topology
from notify_order import poll
from rlhash_lane import boot

LIMIT, SIZE = 1 << 20, 1000
PUBLISHED, SMALL = 120, 20
SCRIPT = "for i = 1, ARGV[1] do end return redis.call('EXISTS', KEYS[1])"


def connections(stack, admin, port, workers):
    """One connection on each of the wanted workers."""
    connect = lambda: stack.enter_context(closing(Conn('127.0.0.1', port)))
    thread = lambda conn: conn.must('DEBUG', 'IO-THREAD')
    return {worker: landed(connect, thread, worker) for worker in workers}


def rss(proc):
    line = next(l for l in Path(f'/proc/{proc.pid}/status').read_text().splitlines()
                if l.startswith('VmRSS'))
    return int(line.split()[1]) * 1024


def stalled(proc, port, stall):
    """False when the script ended before the measurement."""
    with ExitStack() as stack:
        connect = lambda: stack.enter_context(closing(Conn('127.0.0.1', port)))
        admin, driver = connect(), connect()
        admin.must('CONFIG', 'SET', 'client-output-buffer-limit', f'pubsub {LIMIT} 0 0')
        buckets = owner_buckets(admin, 'stall', want_owners=2)
        stuck, other = sorted(buckets)[:2]
        by_worker = connections(stack, admin, port, {stuck, other})
        slow, live = by_worker[stuck], by_worker[other]
        names = [b'stall:%d' % i for i in range(16)]
        slow.send('SUBSCRIBE', *names)
        live.send('SUBSCRIBE', *(b'live:' + name for name in names))
        for conn in (slow, live):
            for _ in names:
                conn.read()

        started = time.monotonic()
        assert driver.must('EVAL', SCRIPT, 1, buckets[stuck][0], 10 ** 7) == 0
        per_second = 10 ** 7 / (time.monotonic() - started)
        block = lambda seconds: driver.send('EVAL', SCRIPT, 1, buckets[stuck][0],
                                            int(per_second * seconds))

        # A channel homed on the stuck worker is no witness: its publisher waits there anyway.
        readable = lambda conns: select.select([c.sock for c in conns], [], [], 0)[0]
        probes = [connections(stack, admin, port, {other})[other] for _ in names]
        block(stall)
        time.sleep(.1)
        for probe, name in zip(probes, names):
            probe.send('PUBLISH', b'live:' + name, 'probe')
        time.sleep(stall / 4)
        answers = readable(probes)
        if readable([driver]):
            return False
        homes = [name for probe, name in zip(probes, names) if probe.sock in answers]
        assert homes, 'every channel is homed on the stuck worker'
        assert driver.read() == 0 and [probe.read() for probe in probes] == [1] * len(names)
        for _ in names:
            assert live.read()[0] == b'message'
        channel = b'live:' + homes[0]
        slow.must('SUBSCRIBE', channel)
        live.must('UNSUBSCRIBE', channel)
        second = b'live:' + homes[-1] if len(homes) > 1 else None

        publisher, bystander = (connections(stack, admin, port, {other})[other] for _ in range(2))
        # Offer as much as the server takes for the length of the stall, and little beyond it.
        publisher.sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 16)
        message = lambda i: b'%08d:' % i + b'x' * SIZE
        offered, answered, open_end = 0, 0, Event()

        def offer():
            nonlocal offered
            while not open_end.is_set() and offered < 2500:  # the subscriber reads later, and with more it is closed at its limit
                chunk = range(offered, offered + 100)
                publisher.raw(b''.join(encode('PUBLISH', channel, message(i)) for i in chunk))
                offered += len(chunk)
            publisher.send('PING')

        def read_replies():
            nonlocal answered
            while (reply := publisher.read()) != b'PONG':
                assert reply == 1
                answered += 1

        offering, reading = Thread(target=offer, daemon=True), Thread(target=read_replies, daemon=True)
        before = rss(proc)
        block(stall)
        time.sleep(.1)
        offering.start()
        reading.start()
        started = time.monotonic()
        if second:
            assert bystander.must('PUBLISH', second, 'on') == 1
            replied = time.monotonic() - started
            assert live.read()[2] == b'on'
            waited = time.monotonic() - started
            assert waited < stall / 2, ('another subscriber waited as well', replied, waited, homes)
        time.sleep(stall / 2)
        grown, early = rss(proc) - before, answered
        stuck_until_now = not readable([driver])
        open_end.set()
        assert driver.read() == 0
        offering.join(20)
        received = [slow.read()[2] for _ in range(offered)]
        reading.join(20)
        print(f'  stalled: +{grown >> 10} KB, {early} answered; in all {offered} offered, '
              f'{answered} answered, {len(received)} received')
        assert received == [message(i) for i in range(offered)], 'lost or reordered'
        assert answered == offered, 'unanswered'
        if not stuck_until_now:
            return False
        # An answered PUBLISH has its place in the stuck worker's inbox.
        assert early * SIZE <= LIMIT, ('queued beyond the limit', early * SIZE)
        poll(lambda: info(admin)['pubsub_inflight'] == '0', 'nothing in flight')
        return True


def bursts(port):
    with ExitStack() as stack:
        admin = stack.enter_context(closing(Conn('127.0.0.1', port)))
        admin.must('CONFIG', 'SET', 'client-output-buffer-limit', f'pubsub {LIMIT // 4} 0 0')
        home, other = sorted(owner_buckets(admin, 'burst', want_owners=2))[:2]
        slow = connections(stack, admin, port, {home})[home]
        for where in home, other:
            publisher = connections(stack, admin, port, {where})[where]
            for size in 1000, 20000:
                for i in range(8):
                    channel = b'burst:%d:%d:%d' % (where, size, i)
                    slow.must('SUBSCRIBE', channel)
                    sent = [b'%08d:' % n + b'x' * size for n in range(LIMIT * 3 // 2 // size)]
                    publisher.raw(b''.join(encode('PUBLISH', channel, one) for one in sent))
                    answers = [publisher.read() for _ in sent]
                    assert answers == [1] * len(sent), ('closed at message', answers.index(0), 'of', len(sent), size,
                                                        'same worker' if where == home else 'another worker')
                    assert [slow.read()[2] for _ in sent] == sent, 'lost or reordered'
                    slow.must('UNSUBSCRIBE', channel)


def monitored(port):
    """A monitor and a subscriber on one worker. On each of up to three others a connection publishes without a pause,
    and beside the first of these a client has a few small commands. The monitor shows who got a turn."""
    with ExitStack() as stack:
        admin = stack.enter_context(closing(Conn('127.0.0.1', port)))
        # A soft limit for an hour: it bounds the room, and nobody is closed because this script is slow.
        admin.must('CONFIG', 'SET', 'client-output-buffer-limit', f'pubsub 0 {LIMIT} 3600')
        home, *others = sorted(topology(admin).owners)[:4]
        on = lambda worker: connections(stack, admin, port, {worker})[worker]
        subscriber, monitor, publishers = on(home), on(home), [on(worker) for worker in others]
        small = on(others[0])  # behind the publisher in the list of its worker
        subscriber.must('SUBSCRIBE', 'watched')
        assert monitor.must('MONITOR') == b'OK'
        turns, errors, started, messages = [], [], Event(), 0

        def watched(work, *args):
            def run():
                try:
                    work(*args)
                except Exception as error:
                    errors.append(f'{work.__name__}: {error!r}')
            thread = Thread(target=run, daemon=True)
            thread.start()
            return thread

        def flood(conn, letter):
            message = encode('PUBLISH', 'watched', letter.encode() * (LIMIT * 6 // 10))
            watched(conn.raw, message * PUBLISHED)  # its worker always finds the next one
            for _ in range(PUBLISHED):
                assert conn.read() == 1, 'the subscriber was closed'
                started.set()

        def commands():
            started.wait(20)
            small.raw(encode('INCR', 'watched:n') * SMALL)
            assert [small.read() for _ in range(SMALL)] == list(range(1, SMALL + 1))

        def listen():
            nonlocal messages
            while subscriber.read()[2] != b'over':
                messages += 1

        def lines():
            while turns[-1:] != ['"over"']:
                line = monitor.read()[:80].decode().split(None, 3)[3].split()
                turns.append(line[0] if line[0] != '"PUBLISH"' else line[2] if line[2] == '"over"' else line[2][1])

        readers = [watched(listen), watched(lines)]
        for thread in [watched(flood, *one) for one in zip(publishers, 'abc')] + [watched(commands)]:
            thread.join(40)
        admin.must('PUBLISH', 'watched', 'over')
        for thread in readers:
            thread.join(20)
        assert not errors, errors
        count = {turn: turns.count(turn) for turn in set(turns)}
        ahead = turns[turns.index('"INCR"'):len(turns) - turns[::-1].index('"INCR"')].count('a')
        print(f'  monitored: {messages} messages, lines {count}; {ahead} messages of its worker beside the {SMALL} commands')
        assert messages == PUBLISHED * len(publishers) == sum(count.get(letter, 0) for letter in 'abc'), 'lost'
        assert count['"INCR"'] == SMALL and 'a' in turns[-turns[::-1].index('"INCR"'):], (
            'the small commands had to wait for the end of the flood')


def gated(port):
    """Eight writers of one worker, whose events fill the queue again and again, and behind them in its list a client that
    only reads, so nothing holds it. Who was held keeps its turn: all of them get about the same."""
    with ExitStack() as stack:
        connect = lambda: stack.enter_context(closing(Conn('127.0.0.1', port)))
        admin = connect()
        admin.must('CONFIG', 'SET', 'client-output-buffer-limit', f'pubsub {LIMIT} 0 0')
        home, other = sorted(topology(admin).owners)[:2]
        thread = lambda conn: conn.must('DEBUG', 'IO-THREAD')
        listener, (*writers, reader) = landed(connect, thread, other), landed(connect, thread, home, 9)
        admin.must('CONFIG', 'SET', 'notify-keyspace-events', 'KEA')
        listener.must('PSUBSCRIBE', '__key*')
        done, errors, over = [0] * len(writers), [], Event()

        def work(what, *args):
            def run():
                try:
                    what(*args)
                except Exception as error:
                    errors.append(f'{what.__name__}: {error!r}')
            thread = Thread(target=run, daemon=True)
            thread.start()
            return thread

        def write(n):
            batch = encode('SET', b'%0*d' % (LIMIT // 50, n), 'x') * 50
            while not over.is_set():
                writers[n].raw(batch)
                assert [writers[n].read() for _ in range(50)] == [b'OK'] * 50
                done[n] += 50

        def look():
            while not over.is_set():
                reader.must('GET', 'none')

        def listen():
            while listener.sock.recv(1 << 20):
                pass

        work(listen)
        threads = [work(write, n) for n in range(len(writers))] + [work(look)]
        time.sleep(1.5)
        over.set()
        for one in threads:
            one.join(20)
        assert not errors and not any(one.is_alive() for one in threads), errors or 'somebody has no answer'
        print(f'  gated: {min(done)} to {max(done)} answers for each of {len(writers)} writers')
        assert 4 * min(done) > max(done), 'some had to wait for the others'


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cores', required=True)
    p.add_argument('--port', type=int, required=True)
    p.add_argument('--only', help='one label, such as uring-strict0-db1')
    args = p.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    failures = 0
    for engine in ('epoll', 'uring'):
        for strict in (0, 1):
            for db in (1, 16):
                label = f'{engine}-strict{strict}-db{db}'
                if args.only not in (None, label):
                    continue
                try:
                    with boot(args.binary, args.port, args.cores, args.output / label, engine=engine,
                              extra=('--strict-order', str(strict), '--databases', str(db),
                                     '--bind', '127.0.0.1')) as proc:
                        assert any(stalled(proc, args.port, stall) for stall in (1.5, 3, 6)), (
                            'the worker was never stuck for long enough')
                        bursts(args.port)
                        monitored(args.port)
                        gated(args.port)
                    print('PASS', label, flush=True)
                except Exception as error:
                    failures += 1
                    line = [f.lineno for f in traceback.extract_tb(error.__traceback__)
                            if f.filename == __file__][-1]
                    print('FAIL', label, 'line', line, repr(error)[:300], flush=True)
    return int(bool(failures))


if __name__ == '__main__':
    raise SystemExit(main())
