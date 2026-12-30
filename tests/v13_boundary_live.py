#!/usr/bin/env python3
"""Boundary card, live: SWAPDB beside parked waits and client-side caches, on eight busy threads.

The parked waits never end by themselves (or only after minutes), so a swap that answers has passed
them. Connections land on different IO threads, which v13_boundary_unit.cc cannot show.

  python3 tests/v13_boundary_live.py --binary build/tomokv --port 20200 --cores 24-31 --output DIR
"""
import signal
import time

from _lib import RespError, encode
from v13_live import main, stops_server

WAITS = [('WAIT', 1, 0), ('WAIT', 1, 600000), ('WAITAOF', 0, 1, 0), ('WAITAOF', 1, 1, 0)]


def park(srv, *command):
    """A connection whose last command never becomes ready, and its id."""
    conn = srv.conn()
    identity = conn.must('CLIENT', 'ID')
    conn.send(*command)
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        row = [line for line in srv.admin.must('CLIENT', 'LIST').splitlines()
               if line.startswith(b'id=%d ' % identity)]
        if row and b' flags=b ' in row[0]:
            return conn, identity
        time.sleep(.01)
    raise AssertionError(f'{command} did not park: {row}')


def swap_beside(srv, waits, *, exec_=False):
    parked = [park(srv, *command) for command in waits for _ in range(2)]
    swapper, reader = srv.conn(timeout=5), srv.conn(timeout=5)
    try:
        swapper.must('SELECT', 0)
        swapper.must('SET', 'where', 'zero')
        if exec_:
            assert swapper.must('MULTI') == b'OK'
            assert swapper.must('SWAPDB', 0, 1) == b'QUEUED'
            assert swapper.must('EXEC') == [b'OK']
        else:
            assert swapper.must('SWAPDB', 0, 1) == b'OK'
        reader.must('SELECT', 1)
        assert reader.must('GET', 'where') == b'zero', 'the swap moved nothing'
        # The waits go on, and still end the ordinary way.
        for (conn, identity), command in zip(parked, [c for c in waits for _ in range(2)]):
            assert srv.admin.must('CLIENT', 'UNBLOCK', identity) == 1, command
            reply = conn.read()
            replicas = reply[1] if command[0] == 'WAITAOF' else reply  # the first is the local log
            assert replicas == 0, (command, reply)
        assert swapper.must('SWAPDB', 0, 1) == b'OK'  # back to the start
    finally:
        for conn, _ in parked:
            conn.close()
        swapper.close()
        reader.close()


def wait_swap(srv):
    swap_beside(srv, [('WAIT', 1, 0)])


def wait_finite_swap(srv):
    swap_beside(srv, [('WAIT', 1, 600000)])


def waitaof_swap(srv):
    swap_beside(srv, [('WAITAOF', 0, 1, 0)])


def all_waits_exec(srv):
    swap_beside(srv, WAITS, exec_=True)


def deadline_kept(srv):
    """A swap in the middle does not move a wait's deadline."""
    conn = srv.conn()
    try:
        begun = time.monotonic_ns() // 1_000_000
        conn.send('WAIT', 1, 1500)
        time.sleep(.3)
        assert srv.conn(timeout=5).must('SWAPDB', 2, 3) == b'OK'
        assert time.monotonic_ns() // 1_000_000 - begun < 1400, 'the swap waited for the deadline'
        assert conn.read() == 0
        assert time.monotonic_ns() // 1_000_000 - begun >= 1500, 'the wait ended early'
    finally:
        conn.close()


# ---- D03: a swap invalidates client caches -------------------------------------------------------
def tracker(srv, *options):
    conn = srv.conn(timeout=5)
    conn.cmd('HELLO', 3)
    assert conn.must('CLIENT', 'TRACKING', 'ON', *options) == b'OK'
    return conn


FLUSHED = ([b'invalidate', None], [b'message', b'__redis__:invalidate', None])


def flushes(conn, expected):
    """Whole-cache invalidations on this connection. PINGs fence the reads, so nothing times out:
    up to a second of them until the expected push is here, then two more for a push too many."""
    seen, extra = [], 0
    for _ in range(50):
        conn.send('PING')
        while True:
            frame = conn.read()
            if frame in (b'PONG', [b'pong', b'']):
                break
            seen.append(frame)
        if sum(frame in FLUSHED for frame in seen) >= expected:
            extra += 1
            if extra == 3:
                break
        time.sleep(.02)
    return [frame for frame in seen if frame in FLUSHED]


def caches(srv):
    """Ordinary, BCAST and redirected trackers, on several connections (so on several IO threads)."""
    srv.admin.must('SET', 'cached', 'old')
    trackers = [tracker(srv) for _ in range(4)]
    for conn in trackers:
        assert conn.must('GET', 'cached') == b'old' and conn.must('GET', 'absent') is None
    trackers += [tracker(srv, 'BCAST') for _ in range(2)]
    target = srv.conn(timeout=5)
    identity = target.must('CLIENT', 'ID')
    target.must('SUBSCRIBE', '__redis__:invalidate')
    redirected = srv.conn(timeout=5)
    assert redirected.must('CLIENT', 'TRACKING', 'ON', 'REDIRECT', identity) == b'OK'
    assert redirected.must('GET', 'cached') == b'old'
    return trackers, target, redirected


def cache_swap(srv, change, told):
    trackers, target, redirected = caches(srv)
    try:
        change(srv.conn(timeout=5))
        got = [flushes(conn, int(told)) for conn in trackers]
        assert got == [[FLUSHED[0]] if told else []] * len(trackers), got
        message = flushes(target, int(told))
        assert message == ([FLUSHED[1]] if told else []), message
        if told:  # a changed name is tracked again after the next read
            for conn in trackers[:4]:
                assert conn.cmd('GET', 'cached') in (b'old', None)
    finally:
        for conn in [*trackers, target, redirected]:
            conn.close()
        srv.admin.must('FLUSHALL')


def cache_plain(srv):
    cache_swap(srv, lambda c: c.must('SWAPDB', 0, 1), True)


def cache_exec(srv):
    def change(conn):
        conn.must('MULTI')
        conn.must('SWAPDB', 0, 1)
        assert conn.must('EXEC') == [b'OK']
    cache_swap(srv, change, True)


def cache_same(srv):
    cache_swap(srv, lambda c: c.must('SWAPDB', 1, 1), False)


def cache_aborted(srv):
    def change(conn):
        conn.must('SELECT', 5)
        conn.must('WATCH', 'w')
        other = srv.conn()
        other.must('SELECT', 5)
        other.must('SET', 'w', 'x')
        conn.must('MULTI')
        conn.must('SWAPDB', 0, 1)
        assert conn.must('EXEC') is None
    cache_swap(srv, change, False)


def swap_storm(srv):
    """Two hundred swaps beside parked waits, readers and pipelined writers. Nothing is lost."""
    parked = [park(srv, *command)[0] for command in WAITS]
    writers = [srv.conn() for _ in range(6)]
    swapper = srv.conn()
    try:
        for database in (0, 1):
            srv.admin.must('SELECT', database)
            srv.admin.must('SET', 'home', database)
        for number in range(200):
            for i, conn in enumerate(writers):
                conn.raw(encode('INCR', f'storm:{i}') * 5)
            swapper.must('SWAPDB', 0, 1)
            for conn in writers:
                for _ in range(5):
                    reply = conn.read()
                    assert isinstance(reply, int), reply
        total = 0
        for database in (0, 1):
            srv.admin.must('SELECT', database)
            assert srv.admin.must('GET', 'home') == b'%d' % database  # an even number of swaps
            total += sum(int(srv.admin.must('GET', f'storm:{i}') or 0) for i in range(6))
        assert total == 200 * 6 * 5, f'{total} increments of {200 * 6 * 5}'
    finally:
        srv.admin.must('SELECT', 0)
        for conn in [*parked, *writers, swapper]:
            conn.close()


@stops_server
def stop_beside_wait(srv):
    """SIGTERM works while a swap has just passed a parked wait."""
    conn, _ = park(srv, 'WAIT', 1, 0)
    swapper = srv.conn()
    swapper.send('SWAPDB', 0, 1)
    time.sleep(.3)
    srv.process.send_signal(signal.SIGTERM)
    try:
        assert srv.process.wait(timeout=8) == 0
    finally:
        if srv.process.poll() is None:
            srv.process.kill()
        conn.close()


def groups(args):
    databases = ['--databases', '16']
    aof = databases + ['--appendonly', 'yes', '--appendfsync', 'everysec']
    return [('plain', [wait_swap, wait_finite_swap, waitaof_swap, deadline_kept, cache_plain, cache_exec,
                       cache_same, cache_aborted, stop_beside_wait], databases, None),
            ('aof', [all_waits_exec, swap_storm, stop_beside_wait], aof, None)]


if __name__ == '__main__':
    raise SystemExit(main('v13_boundary_live', __doc__, groups))
