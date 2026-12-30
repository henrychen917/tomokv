#!/usr/bin/env python3
"""Watch card, live: what WATCH and a refused MULTI cost, and what they leave behind. Starts its own
servers. Every case runs under both IO engines.

  python3 tests/v13_watch_live.py --binary build/tomokv --port 23600 --cores 164-171 --output DIR
"""
from pathlib import Path
import time

from _lib import RespError, cross_owner_pair
from persistfix2 import wait
from v13_live import main, turns

SPIN = "for i = 1, tonumber(ARGV[1]) do end redis.call('SET', KEYS[1], ARGV[2]) return ARGV[2]"


def connected(srv):
    """Open descriptors of the server. connected_clients already leaves out a connection that is
    closing, even one whose close never ends."""
    return len(list(Path(f'/proc/{srv.process.pid}/fd').iterdir()))


def settled(srv, before, what):
    """Every connection of a case is released, not only hung up."""
    try:
        wait(lambda: connected(srv) <= before, what, 10)
    except AssertionError:
        raise AssertionError(f'{what}: {connected(srv) - before} still open') from None


def late_close(srv):
    """Connections vanish while their WATCH waits for an open MSET."""
    work = turns(srv, SPIN, 1.2)
    busy, other = cross_owner_pair(srv.admin, 'late')[:2]
    before = connected(srv)
    spinner, writer = srv.conn(), srv.conn()
    spinner.send('EVAL', SPIN, 1, busy, work, 'x')  # keeps the owner of `busy` away
    time.sleep(.2)
    writer.send('MSET', busy, 'v', other, 'v')  # open until that owner installs its half
    time.sleep(.2)
    for _ in range(24):
        peer = srv.conn()
        peer.send('WATCH', other)
        time.sleep(.005)
        peer.close(reset=True)
    assert spinner.read() == b'x' and writer.read() == b'OK'
    spinner.close()
    writer.close()
    settled(srv, before, 'a closed connection keeps a registration')


def bulk(srv):
    """Four times the keys take about four times as long, in WATCH and in EXEC."""
    took = {}
    for count in (4000, 16000):
        peer = srv.conn(timeout=120)
        keys = [b'bulk:%08d:' % i + b'k' * 100 for i in range(count)]
        begun = time.monotonic()
        assert peer.must('WATCH', *keys) == b'OK'
        assert peer.must('WATCH', *keys) == b'OK'
        assert peer.must('MULTI') == b'OK'
        for i in range(0, count, 40):
            assert peer.must('SET', keys[i], 'v') == b'QUEUED'
        assert peer.must('EXEC') == [b'OK'] * (count // 40)
        took[count] = time.monotonic() - begun
        assert b' watch=0 ' in peer.must('CLIENT', 'INFO')
        peer.close()
    print(f'     bulk seconds {took}', flush=True)
    assert took[16000] < 8 * took[4000], f'quadratic: {took}'


def accounting(srv):
    def fields():
        return dict(word.split(b'=', 1) for word in peer.must('CLIENT', 'INFO').split() if b'=' in word)

    peer = srv.conn()
    peer.must('PING')
    before = int(fields()[b'multi-mem'])
    peer.must('WATCH', *[f'acct:{i}' for i in range(1000)])
    held = fields()
    # One record of 48 bytes for each of the 16 namespaces, before names and keys.
    assert held[b'watch'] == b'1000' and int(held[b'multi-mem']) >= before + 1000 * 16 * 48, held
    peer.must('UNWATCH')
    after = fields()
    assert after[b'watch'] == b'0' and int(after[b'multi-mem']) == before, after
    peer.close()


def pause(srv):
    """An EXEC parked by CLIENT PAUSE keeps its watches, and a client that leaves gives them up."""
    before = connected(srv)
    srv.admin.must('SET', 'paused', '0')
    kept, stale, gone = srv.conn(), srv.conn(), srv.conn()
    for peer in (kept, stale, gone):
        assert peer.must('WATCH', 'paused' if peer is not kept else 'quiet') == b'OK'
        assert peer.must('MULTI') == b'OK' and peer.must('SET', 'out', '1') == b'QUEUED'
    srv.admin.must('SET', 'paused', '1')
    srv.admin.must('CLIENT', 'PAUSE', 5000, 'WRITE')
    for peer in (kept, stale, gone):
        peer.send('EXEC')
    time.sleep(.3)
    gone.close(reset=True)
    srv.admin.must('CLIENT', 'UNPAUSE')
    assert kept.read() == [b'OK'] and stale.read() is None
    kept.close()
    stale.close()
    settled(srv, before, 'a parked EXEC keeps its connection')


def swapdb(srv):
    """SWAPDB fails exactly the transactions whose key it changed."""
    srv.admin.must('FLUSHALL')
    first, second, third = srv.conn(), srv.conn(), srv.conn()
    second.must('SELECT', 1)
    third.must('SELECT', 2)
    for present, expect in ((False, [b'PONG']), (True, None)):
        if present:
            first.must('SET', 'swapped', 'v')
        for peer in (first, second, third):
            assert peer.must('WATCH', 'swapped') == b'OK'
        srv.admin.must('SWAPDB', 0, 1)
        for peer in (first, second, third):
            assert peer.must('MULTI') == b'OK' and peer.must('PING') == b'QUEUED'
        assert [peer.must('EXEC') for peer in (first, second)] == [expect] * 2
        assert third.must('EXEC') == [b'PONG']
    for peer in (first, second, third):
        peer.close()


def exits(srv):
    """Each way out releases the connection."""
    before = connected(srv)
    for way in ('unwatch', 'discard', 'exec', 'reset', 'quit', 'fin', 'rst'):
        peer = srv.conn()
        assert peer.must('WATCH', 'exit:a', 'exit:b', 'exit:a') == b'OK'
        if way in ('discard', 'exec', 'quit', 'rst'):
            assert peer.must('MULTI') == b'OK' and peer.must('SET', 'exit:a', way) == b'QUEUED'
        if way in ('unwatch', 'discard', 'reset', 'quit'):
            peer.must(way.upper())
        elif way == 'exec':
            assert peer.must('EXEC') == [b'OK']
        if way in ('unwatch', 'discard', 'exec', 'reset'):
            assert b' watch=0 ' in peer.must('CLIENT', 'INFO'), way
            srv.admin.must('SET', 'exit:a', 'later')
            assert peer.must('MULTI') == b'OK' and peer.must('EXEC') == [], way
        peer.close(reset=way == 'rst')
        settled(srv, before, f'{way} leaves its connection behind')


def refused_copies(srv):
    """maxmemory refuses 200 commands of 1 MB each inside one MULTI."""
    def resident():
        status = Path(f'/proc/{srv.process.pid}/status').read_text()
        return int(status.split('VmRSS:')[1].split()[0]) >> 10

    for i in range(2000):  # every one of the 16 shards well above its share
        srv.admin.must('SET', f'full:{i}', b'x' * 10_000)
    srv.admin.must('CONFIG', 'SET', 'maxmemory', '1mb')
    peer = srv.conn()
    # The arena starts afresh while nothing is queued, so one command has to be accepted first.
    assert peer.must('MULTI') == b'OK' and peer.must('PING') == b'QUEUED'
    big = b'v' * (1 << 20)
    before = resident()
    for i in range(200):
        peer.send('SET', f'refused:{i}', big)
        reply = peer.read()
        assert isinstance(reply, RespError) and reply.message.startswith(b'OOM '), reply
    grown = resident() - before
    print(f'     refused_copies grew {grown} MB', flush=True)
    peer.send('EXEC')
    reply = peer.read()
    assert isinstance(reply, RespError) and reply.message.startswith(b'EXECABORT'), reply
    peer.close()
    assert grown < 50, f'{grown} MB kept for refused commands'


def groups(args):
    several = ['--databases', '16', '--atomic', '1']
    # `bulk` comes last: on a server where it is quadratic it keeps a worker busy for minutes.
    return [('watch', [late_close, accounting, pause, swapdb, exits, bulk], several, None),
            ('strict', [late_close, pause, swapdb, exits], several + ['--strict-order', '1'], None),
            ('memory', [refused_copies], several, None)]


if __name__ == '__main__':
    raise SystemExit(main('v13_watch_live', __doc__, groups))
