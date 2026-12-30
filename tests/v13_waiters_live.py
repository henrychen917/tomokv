#!/usr/bin/env python3
"""Waiters card, live: blocked commands beside swaps, moves, CLIENT UNBLOCK, ACL changes and closed
connections, on eight busy threads.

Connections land on different IO threads and keys on different owners, which v13_waiters_unit.cc
(one IO loop) cannot show. The unit has every single interleaving. This suite has the numbers.

  python3 tests/v13_waiters_live.py --binary build/tomokv --port 20200 --cores 24-31 --output DIR
"""
import itertools
import random
import re
import threading
import time

from _lib import RespError, encode, shard_of
from v13_live import main


def until(condition, what, seconds=10):
    deadline = time.monotonic() + seconds
    while not condition():
        assert time.monotonic() < deadline, what
        time.sleep(.001)


def blocked(srv):
    return int(re.search(rb'\r\nblocked_clients:(\d+)', srv.admin.must('INFO', 'clients'))[1])


def park(srv, commands):
    """One connection for each command, blocked one after the other."""
    before, conns = blocked(srv), []
    for command in commands:
        conn = srv.conn(timeout=10)
        conn.send(*command)
        conns.append(conn)
        until(lambda: blocked(srv) == before + len(conns), f'{command} did not block')
    return conns


def close(*conns):
    for conn in conns:
        conn.close()


def lanes(count, body):
    """`body(lane)` on that many threads. The first failure is the result."""
    errors = []

    def run(lane):
        try:
            body(lane)
        except Exception as error:  # noqa: BLE001 - reported below
            errors.append(f'lane {lane}: {type(error).__name__}: {error}')
    threads = [threading.Thread(target=run, args=(lane,), daemon=True) for lane in range(count)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    assert not errors, errors[0]


# ---- one order for all waiters -------------------------------------------------------------------
# What waits, what gives element n, what takes one without waiting, and the element in a reply.
KINDS = {
    'list': (lambda who: ('BLPOP', 'key', 0), lambda n: ('RPUSH', 'key', n), ('LPOP', 'key'),
             lambda reply: int(reply[1])),
    'zset': (lambda who: ('BZPOPMIN', 'key', 0), lambda n: ('ZADD', 'key', n, n), ('ZPOPMIN', 'key'),
             lambda reply: int(reply[1])),
    'group': (lambda who: ('XREADGROUP', 'GROUP', 'g', who, 'COUNT', 1, 'BLOCK', 0, 'STREAMS', 'key', '>'),
              lambda n: ('XADD', 'key', f'{n + 1}-0', 'n', n),
              ('XREADGROUP', 'GROUP', 'g', 'late', 'COUNT', 1, 'STREAMS', 'key', '>'),
              lambda reply: int(reply[0][1][0][1][1])),
}


def swap_order(srv, kind, waiters=16):
    """The data is in the other database. A pop behind the swap in one pipeline gets nothing: Redis
    serves everyone who waits first."""
    wait, give, take, element = KINDS[kind]
    for attempt in range(40):
        other, swapper = srv.conn(), srv.conn(timeout=10)
        other.must('SELECT', 1)
        if kind == 'group':
            for conn in (other, swapper):
                conn.must('XGROUP', 'CREATE', 'key', 'g', 0, 'MKSTREAM')
        conns = park(srv, [wait(f'c{i}') for i in range(waiters)])
        try:
            for n in range(waiters):
                other.must(*give(n))
            swapper.raw(encode('SWAPDB', 0, 1) + encode(*take))
            assert swapper.read() == b'OK'
            late = swapper.read()
            assert not late, f'attempt {attempt}: a later pop took {late}'
            got = [element(conn.read()) for conn in conns]
            assert got == list(range(waiters)), f'attempt {attempt}: served out of order: {got}'
        finally:
            close(*conns, other, swapper)
            srv.admin.must('FLUSHALL')


def swap_order_list(srv):
    swap_order(srv, 'list')


def swap_order_zset(srv):
    swap_order(srv, 'zset')


def swap_order_group(srv):
    swap_order(srv, 'group')


def moves_in_order(srv, swap, waiters=12):
    """Moves and pops wait for one list. Each gets the element of its turn, across owners."""
    commands = [('BLPOP', 'key', 0) if i % 2 else ('BLMOVE', 'key', f'to{i}', 'LEFT', 'RIGHT', 0)
                for i in range(waiters)]
    for attempt in range(8):
        conns, giver = park(srv, commands), srv.conn()
        try:
            if swap:
                giver.must('SELECT', 1)
            giver.raw(b''.join(encode('RPUSH', 'key', n) for n in range(waiters)))
            for _ in range(waiters):
                assert isinstance(giver.read(), int)
            if swap:
                assert giver.must('SWAPDB', 0, 1) == b'OK'
            replies = [conn.read() for conn in conns]
            got = [int(reply[1] if isinstance(reply, list) else reply) for reply in replies]
            assert got == list(range(waiters)), f'attempt {attempt}: served out of order: {got}'
            for i in range(0, waiters, 2):
                assert srv.admin.must('LRANGE', f'to{i}', 0, -1) == [b'%d' % i]
        finally:
            close(*conns, giver)
            srv.admin.must('FLUSHALL')


def move_order(srv):
    moves_in_order(srv, swap=False)


def move_order_swap(srv):
    moves_in_order(srv, swap=True)


def swap_parts_keys(srv):
    """A pop waits for two keys that one owner has in one database and two owners in the other one. The swap changes
    who can say which of them is the first that has something (BlockingState::unit)."""
    other, giver, names = srv.conn(), srv.conn(), [f'key{i}' for i in range(200)]
    other.must('SELECT', 1)
    homes = [[shard_of(conn, name) for name in names] for conn in (srv.admin, other)]
    pops = [(lambda a, b: ('BLPOP', a, b, 0), 'RPUSH'), (lambda a, b: ('BLMPOP', 0, 2, a, b, 'LEFT'), 'RPUSH'),
            (lambda a, b: ('BRPOP', a, b, 0), 'RPUSH'), (lambda a, b: ('BZPOPMIN', a, b, 0), 'ZADD'),
            (lambda a, b: ('BZMPOP', 0, 2, a, b, 'MIN'), 'ZADD')]
    for together, both, (wait, give) in itertools.product((True, False), (False, True), pops):
        now, then = homes if together else homes[::-1]
        a, b = next((names[i], names[j]) for i, j in itertools.combinations(range(len(names)), 2)
                    if now[i] == now[j] and then[i] != then[j])
        what = f"{wait(a, b)}, keys {'parted' if together else 'joined'} by the swap, {'both' if both else 'the second'} filled"
        conn, = park(srv, [wait(a, b)])
        try:
            giver.must('SWAPDB', 0, 1)
            homes.reverse()
            giver.raw(b''.join(encode(*command) for command in (
                ('MULTI',), (give, b, 1) + ((b'x',) if give == 'ZADD' else ()),
                *([(give, a, 1) + ((b'x',) if give == 'ZADD' else ())] if both else []), ('EXEC',))))
            for _ in range(4 if both else 3):
                giver.read()
            reply = conn.read()
            assert reply and reply[0] == (a if both else b).encode(), f'{what}: {reply}'
        except (OSError, EOFError) as error:
            raise AssertionError(f'{what}: no reply ({error!r})') from None
        finally:
            close(conn)
            srv.admin.must('FLUSHALL')
    close(other, giver)


def swap_brings_both(srv):
    """Both keys have something in the other database. No owner may take the first one for empty just because it was
    quicker than the owner of that."""
    waiters, other, names = 12, srv.conn(), [f'key{i}' for i in range(24)]
    other.must('SELECT', 1)
    for attempt in range(60):
        pairs = [random.sample(names, 2) for _ in range(waiters)]
        for name in names:
            for n in range(waiters):
                other.raw(encode('RPUSH', name, n))
        for _ in range(waiters * len(names)):
            assert isinstance(other.read(), int)
        conns = park(srv, [('BLPOP', *pair, 0) for pair in pairs])
        try:
            srv.admin.must('SWAPDB', 0, 1)
            got = [conn.read()[0].decode() for conn in conns]
            assert got == [pair[0] for pair in pairs], f'attempt {attempt}: {got} for {pairs}'
        finally:
            close(*conns)
            srv.admin.must('FLUSHALL')
    close(other)


def swap_in_exec(srv):
    """EXEC swaps the databases and pushes. The waiter follows its database to the new data."""
    waiter, giver = park(srv, [('BLPOP', 'key', 0)])[0], srv.conn()
    try:
        for command in (('MULTI',), ('SWAPDB', 0, 1), ('RPUSH', 'key', 'v')):
            giver.must(*command)
        assert giver.must('EXEC') == [b'OK', 1]
        assert waiter.read() == [b'key', b'v']
    finally:
        close(waiter, giver)


def deadline_kept(srv):
    """Swaps do not move a deadline."""
    begun = time.monotonic()
    conns = park(srv, [('BLPOP', 'key', 1.2), ('BZPOPMAX', 'zkey', 1.2), ('XREAD', 'BLOCK', 1200, 'STREAMS', 's', '$')])
    parked = time.monotonic()
    swapper = srv.conn()
    try:
        while time.monotonic() < begun + 1:
            swapper.must('SWAPDB', 0, 1)
        for conn in conns:
            assert conn.read() is None
            assert time.monotonic() >= begun + 1.19, 'a wait ended early'
        assert time.monotonic() < parked + 1.7, 'a wait ended late'
    finally:
        close(*conns, swapper)


# ---- no readiness is lost ------------------------------------------------------------------------
def swaps_beside_pushes(srv):
    """Two databases swap all the time. In a third one, every element finds its waiter although
    nothing else is ever written there."""
    stop = threading.Event()

    def swap():
        conn = srv.conn()
        while not stop.is_set():
            conn.must('SWAPDB', 0, 1)
        conn.close()
    swapper = threading.Thread(target=swap, daemon=True)
    swapper.start()

    def lane(number):
        key, waiter, giver = f'lane{number}', srv.conn(timeout=10), srv.conn(timeout=10)
        waiter.must('SELECT', 5)
        giver.must('SELECT', 5)
        for n in range(250):
            waiter.send('BLPOP', key, 0)
            time.sleep(random.random() * .001)
            giver.must('RPUSH', key, n)
            assert waiter.read() == [key.encode(), b'%d' % n]
        close(waiter, giver)
    try:
        lanes(6, lane)
    finally:
        stop.set()
        swapper.join()


# ---- one winner ----------------------------------------------------------------------------------
def unblock_race(srv):
    """An element and CLIENT UNBLOCK reach a waiter together. Exactly one of them ends the wait, and
    UNBLOCK says which."""
    both = [0, 0]

    def lane(number):
        key = f'lane{number}'
        waiter, giver, admin = (srv.conn(timeout=10) for _ in range(3))
        identity = waiter.must('CLIENT', 'ID')
        for n in range(400):
            waiter.send('BLPOP', key, f'none{number}', 0)
            time.sleep(random.random() * .0006)
            flavor = random.choice(('TIMEOUT', 'ERROR'))
            steps = [(giver, ('RPUSH', key, n)), (admin, ('CLIENT', 'UNBLOCK', identity, flavor))]
            random.shuffle(steps)
            for conn, command in steps:
                conn.send(*command)
            length, ended, reply = giver.read(), admin.read(), waiter.read()
            assert length == 1, length
            if ended:
                right = reply is None if flavor == 'TIMEOUT' else str(reply).startswith('UNBLOCKED')
                assert right, f'UNBLOCK {flavor} said 1, the client got {reply}'
                assert giver.must('LPOP', key) == b'%d' % n, 'the element of an unblocked client is gone'
            else:
                assert reply == [key.encode(), b'%d' % n], f'UNBLOCK said 0, the client got {reply}'
            both[ended] += 1
        close(waiter, giver, admin)
    lanes(6, lane)
    assert min(both) > 20, f'the race always had the same winner: {both}'


def unblock_twice(srv):
    conn = srv.conn()
    try:
        identity = conn.must('CLIENT', 'ID')
        for first, second in (('TIMEOUT', 'ERROR'), ('ERROR', 'TIMEOUT')):
            before = blocked(srv)
            conn.send('BLMOVE', 'key', 'to', 'LEFT', 'RIGHT', 0)
            until(lambda: blocked(srv) == before + 1, 'did not block')
            srv.admin.raw(encode('CLIENT', 'UNBLOCK', identity, first) + encode('CLIENT', 'UNBLOCK', identity, second))
            assert [srv.admin.read(), srv.admin.read()] == [1, 0]
            reply = conn.read()
            assert (reply is None) if first == 'TIMEOUT' else str(reply).startswith('UNBLOCKED'), reply
    finally:
        conn.close()


def revoked(srv):
    """The user loses the key while it waits. A deadline or an UNBLOCK executes nothing, so there is
    nothing to deny. An element would be taken, so that is denied and stays."""
    admin = srv.conn()
    admin.must('ACL', 'SETUSER', 'worker', 'on', 'nopass', '~*', '&*', '+@all')
    conns = [srv.conn() for _ in range(3)]
    try:
        for conn in conns:
            conn.must('AUTH', 'worker', 'x')
        identity = conns[1].must('CLIENT', 'ID')
        before = blocked(srv)
        for conn, command in zip(conns, (('BLPOP', 'a', .5), ('BLPOP', 'b', 0), ('BLPOP', 'c', 0))):
            conn.send(*command)
        until(lambda: blocked(srv) == before + 3, 'did not block')
        admin.must('ACL', 'SETUSER', 'worker', 'resetkeys')
        admin.must('ACL', 'LOG', 'RESET')
        assert conns[0].read() is None
        assert admin.must('CLIENT', 'UNBLOCK', identity) == 1 and conns[1].read() is None
        assert admin.must('ACL', 'LOG') == [], 'a denial for a command that never ran'
        assert admin.must('RPUSH', 'c', 'v') == 1
        reply = conns[2].read()
        assert isinstance(reply, RespError) and str(reply).startswith('NOPERM'), reply
        assert admin.must('LLEN', 'c') == 1 and len(admin.must('ACL', 'LOG')) == 1
    finally:
        close(*conns, admin)
        srv.admin.must('FLUSHALL')


# ---- everything at once --------------------------------------------------------------------------
def storm(srv, seconds=8):
    """Pushes, pops, moves, swaps, unblocks and kills. At the end every element is in one place: with
    one client, or in one list."""
    stop = threading.Event()
    keys = [f'k{i}' for i in range(5)]
    pushed, popped = [], []
    poppers, movers = {}, {}
    refused = [0]

    def push(lane):
        conn = srv.conn()
        conn.must('SELECT', lane % 2)
        for n in range(1 << 30):
            if stop.is_set():
                break
            values = [f'{lane}:{n}:{i}' for i in range(random.randrange(1, 4))]
            conn.must('RPUSH', random.choice(keys), *values)
            pushed.extend(values)
            time.sleep(random.random() * .002)
        conn.close()

    def pop(lane):
        conn = srv.conn()
        conn.must('SELECT', lane % 2)
        poppers[lane] = conn.must('CLIENT', 'ID')
        while not stop.is_set():
            reply = conn.cmd('BLPOP', *random.sample(keys, 3), .2)
            if isinstance(reply, list):
                popped.append(reply[1].decode())
            else:
                assert reply is None or str(reply).startswith('UNBLOCKED'), reply
        conn.close()

    def move(lane):
        while not stop.is_set():
            conn = srv.conn()
            try:
                conn.must('SELECT', lane % 2)
                movers[lane] = conn.must('CLIENT', 'ID')
                while not stop.is_set():
                    conn.must('BLMOVE', random.choice(keys), 'done', 'LEFT', 'RIGHT', .2)
            except (EOFError, OSError):
                pass  # killed
            finally:
                conn.close()

    def swap(_):
        conn = srv.conn()
        while not stop.is_set():
            conn.must('SWAPDB', 0, 1)
            time.sleep(random.random() * .01)
        conn.close()

    def disturb(_):
        conn = srv.conn()
        while not stop.is_set():
            if poppers and random.random() < .8:
                refused[0] += conn.must('CLIENT', 'UNBLOCK', random.choice(list(poppers.values())),
                                        random.choice(('TIMEOUT', 'ERROR')))
            elif movers:
                conn.cmd('CLIENT', 'KILL', 'ID', random.choice(list(movers.values())))
            time.sleep(random.random() * .004)
        conn.close()
    roles = [push] * 4 + [pop] * 6 + [move] * 4 + [swap] + [disturb] * 2
    timer = threading.Timer(seconds, stop.set)
    timer.start()
    try:
        lanes(len(roles), lambda lane: roles[lane](lane))
    finally:
        timer.cancel()
        stop.set()
    until(lambda: blocked(srv) == 0, 'a wait never ended')
    left = []
    for database in (0, 1):
        srv.admin.must('SELECT', database)
        for key in (*keys, 'done'):
            left += [value.decode() for value in srv.admin.must('LRANGE', key, 0, -1)]
    srv.admin.must('SELECT', 0)
    everywhere = popped + left
    lost, twice = set(pushed) - set(everywhere), len(everywhere) - len(set(everywhere))
    assert not lost and not twice, f'{len(lost)} lost, {twice} twice, of {len(pushed)}'
    assert len(pushed) > 1000 and popped and refused[0], (len(pushed), len(popped), refused[0])
    srv.admin.must('FLUSHALL')


def groups(args):
    databases = ['--databases', '16']
    aof = databases + ['--appendonly', 'yes', '--appendfsync', 'everysec']
    cases = [swap_order_list, swap_order_zset, swap_order_group, move_order, move_order_swap, swap_parts_keys,
             swap_brings_both, swap_in_exec,
             deadline_kept, swaps_beside_pushes, unblock_race, unblock_twice, revoked, storm]
    return [('plain', cases, databases, None), ('strict', cases, databases + ['--strict-order', '1'], None),
            ('aof', [swap_order_list, move_order_swap, storm], aof, None)]


if __name__ == '__main__':
    raise SystemExit(main('v13_waiters_live', __doc__, groups))
