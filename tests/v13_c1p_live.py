"""C1p on a live server: every case runs while DEBUG HANDOFF moves random shards without a pause.

  taskset -c 134-139 python3 tests/v13_c1p_live.py --binary build/tomokv --port 23310 \
      --cores 128-133 --output build/v13-c1p-live

Both IO engines, the default and the strict engine, one and sixteen databases, local reads and the
reordering owner, and a log that is replayed after a kill. Each group ends with its counters: a
group in which no shard moved, or in which nothing had to wait, has tested nothing and fails.
"""
import copy
import random
import signal
import sys
import threading
import time

from _lib import Conn, RespError
from persistfix2 import boot
import v13_live

WORKERS = 6
SHARDS = 16
# What a mover may be told instead of OK. BUSY: some script has run past busy-reply-threshold.
EXPECTED = ('already owns the shard', 'another transition', 'closed after an error', 'BUSY')


class Mover:
    """Forces one transfer after the other. Remembers the slowest and what the server refused."""

    def __init__(self, srv, seed=1, shards=SHARDS, pause=0):
        self.conn, self.rng, self.shards, self.pause = srv.conn(), random.Random(seed), shards, pause
        self.stop, self.asked, self.slowest, self.error = False, 0, 0.0, None
        self.thread = threading.Thread(target=self.run, daemon=True)

    def run(self):
        try:
            while not self.stop:
                begun = time.monotonic()
                reply = self.conn.cmd('DEBUG', 'HANDOFF', str(self.rng.randrange(self.shards)),
                                      str(self.rng.randrange(WORKERS)))
                if isinstance(reply, RespError):
                    assert any(why in str(reply) for why in EXPECTED), reply
                self.asked += 1
                while True:
                    state = self.conn.cmd('DEBUG', 'HANDOFF')
                    if isinstance(state, bytes) and b'stage=idle' in state:
                        break
                    assert isinstance(state, bytes) or 'BUSY' in str(state), state
                    assert time.monotonic() - begun < 20, state
                self.slowest = max(self.slowest, time.monotonic() - begun)
                if self.pause:
                    time.sleep(self.pause)
        except Exception as error:  # noqa: BLE001 - reported by __exit__
            if not self.stop:
                self.error = error

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, kind, value, trace):
        self.stop = True
        self.thread.join(25)
        assert self.error is None, f'mover: {self.error}'
        assert not self.thread.is_alive(), 'a handoff never ended'


def rows(conn, section='all'):
    return dict(line.split(':', 1) for line in conn.must('INFO', section).decode().splitlines()
                if ':' in line)


def together(bodies):
    """Run them at once; the first failure is the result."""
    errors = []

    def guard(body):
        try:
            body()
        except Exception as error:  # noqa: BLE001
            errors.append(error)

    threads = [threading.Thread(target=guard, args=(body,), daemon=True) for body in bodies]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join(50)
        assert not thread.is_alive() or errors, 'a client never finished'
    if errors:
        raise errors[0]


def moving(seconds=4.0, seed=1):
    """Decorator: the case gets a deadline and runs under a mover."""
    def wrap(case):
        def body(srv):
            with Mover(srv, seed):
                case(srv, time.monotonic() + seconds)
        body.__name__ = case.__name__
        return body
    return wrap


# ---- cases ---------------------------------------------------------------------------------------

@moving(6)
def own_writes(srv, end):
    """Each connection predicts every reply to its pipeline from its own model."""
    def client(me):
        rng, conn, model, number = random.Random(me), srv.conn(), {}, 0
        while time.monotonic() < end:
            batch = []
            for _ in range(24):
                key, number = f'own:{me}:{rng.randrange(30)}', number + 1
                value, pick = f'v{number}', rng.random()
                if rng.random() < .03:
                    value = value.ljust(6000, 'z')
                if pick < .25:
                    model[key] = value
                    batch.append((('SET', key, value), b'OK'))
                elif pick < .5:
                    batch.append((('GET', key), model.get(key)))
                elif pick < .6:
                    names = [f'own:{me}:{x}' for x in rng.sample(range(30), 5)]
                    for name in names:
                        model[name] = value
                    batch.append((('MSET', *[w for name in names for w in (name, value)]), b'OK'))
                elif pick < .7:
                    names = [f'own:{me}:{x}' for x in rng.sample(range(30), 5)]
                    batch.append((('MGET', *names), [model.get(name) for name in names]))
                elif pick < .78:
                    model[key] = model.get(key, '') + '+'
                    batch.append((('APPEND', key, '+'), len(model[key])))
                elif pick < .85:
                    batch.append((('DEL', key), int(model.pop(key, None) is not None)))
                elif pick < .9:
                    model[key] = value
                    batch.append((('EVAL', "redis.call('SET',KEYS[1],ARGV[1]) return redis.call('GET',KEYS[1])",
                                   '1', key, value), value))
                elif pick < .95:
                    other = f'own:{me}:{rng.randrange(30)}'
                    batch.append((('MULTI',), b'OK'))
                    model[key] = value
                    model[other] = value + 'b'
                    batch.append((('SET', key, value), b'QUEUED'))
                    batch.append((('SET', other, value + 'b'), b'QUEUED'))
                    batch.append((('EXEC',), [b'OK', b'OK']))
                else:
                    batch.append((('PING',), b'PONG'))
            for words, _ in batch:
                conn.send(*words)
            for words, want in batch:
                got = conn.read()
                want = [w.encode() if isinstance(w, str) else w for w in want] if isinstance(want, list) \
                    else want.encode() if isinstance(want, str) else want
                assert got == want, f'{words[:3]}: {str(got)[:80]} instead of {str(want)[:80]}'
    together([lambda me=me: client(me) for me in range(8)])


@moving(4, seed=2)
def whole_batches(srv, end):
    """A multi-key write is seen whole or not at all, on whatever workers its shards are."""
    names = [f'whole:{i}' for i in range(12)]
    srv.conn().must('MSET', *[w for name in names for w in (name, 'start')])

    def writer(me):
        conn, n = srv.conn(), 0
        while time.monotonic() < end:
            n += 1
            conn.must('MSET', *[w for name in names for w in (name, f'{me}:{n}')])

    def reader():
        conn = srv.conn()
        while time.monotonic() < end:
            assert len(set(conn.must('MGET', *names))) == 1, 'a torn batch'
    together([lambda me=me: writer(me) for me in range(3)] + [reader] * 3)


@moving(5, seed=3)
def blocked_clients(srv, end):
    """Every element that was pushed is delivered once, whichever way its waiter waits."""
    lists = [f'q:{i}' for i in range(6)]
    pushed, got, lock, done = [], [], threading.Lock(), threading.Event()

    def producer(me):
        conn, n = srv.conn(), 0
        while time.monotonic() < end:
            n += 1
            item = f'{me}-{n}'
            conn.must('RPUSH', random.choice(lists), item)
            with lock:
                pushed.append(item.encode())
            if n % 20 == 0:
                time.sleep(.001)

    def consumer(me):
        conn = srv.conn()
        while True:
            some = random.sample(lists, 3)
            if me % 2:
                reply = conn.must('BLPOP', *some, '0.2')
                item = reply and reply[1]
            else:
                item = conn.must('BLMOVE', some[0], f'moved:{me}', 'LEFT', 'RIGHT', '0.2')
            if item:
                with lock:
                    got.append(item)
            elif done.is_set():
                return
    makers = [threading.Thread(target=producer, args=(i,), daemon=True) for i in range(3)]
    for maker in makers:
        maker.start()

    def finish():
        for maker in makers:
            maker.join(30)
        conn, limit = srv.conn(), time.monotonic() + 15
        while any(conn.must('LLEN', name) for name in lists) and time.monotonic() < limit:
            time.sleep(.01)
        done.set()
    together([lambda me=me: consumer(me) for me in range(6)] + [finish])
    assert sorted(got) == sorted(pushed) and len(got) > 200, f'{len(pushed)} pushed, {len(got)} delivered'


@moving(4, seed=4)
def stream_readers(srv, end):
    """XREAD BLOCK over streams on different shards misses no entry."""
    streams = [f'log:{i}' for i in range(4)]
    counts = dict.fromkeys(streams, 0)

    def writer():
        conn = srv.conn()
        while time.monotonic() < end:
            name = random.choice(streams)
            counts[name] += 1
            conn.must('XADD', name, f'{counts[name]}-1', 'n', str(counts[name]))
            if counts[name] % 10 == 0:
                time.sleep(.001)

    def reader():
        conn, last = srv.conn(), dict.fromkeys(streams, 0)
        while True:
            reply = conn.must('XREAD', 'BLOCK', '200', 'STREAMS', *streams,
                              *[f'{last[name]}-1' for name in streams])
            for name, entries in reply or []:
                for ident, _ in entries:
                    number = int(ident.split(b'-')[0])
                    assert number == last[name.decode()] + 1, f'{name}: {number} after {last[name.decode()]}'
                    last[name.decode()] = number
            if not reply and time.monotonic() > end:
                assert last == counts, f'{last} of {counts}'
                return
    together([writer] + [reader] * 3)
    assert sum(counts.values()) > 200
    # A later case saves. SAVE of a long stream takes quadratic time on this base (v13strsave).
    srv.conn().must('DEL', *streams)


@moving(6, seed=14)
def wide_commands(srv, end):
    """Commands that stop when their turn is used up and go on later, also inside EXEC. A seal waits
    for one that has started and holds back the next. It never takes a shard away half done."""
    fields = [w for i in range(3000) for w in (f'f{i}', str(i))]

    def client(me):
        conn, n = srv.conn(), 0
        names = [f'wide:{me}:{i}' for i in range(1500)]
        while time.monotonic() < end:
            n += 1
            conn.must('MULTI')
            conn.must('MSET', *[w for name in names for w in (name, str(n))])
            conn.must('EXISTS', *names)
            assert conn.must('EXEC') == [b'OK', len(names)]
            assert set(conn.must('MGET', *names)) == {str(n).encode()}, 'a torn EXEC'
            assert conn.must('HSET', f'hash:{me}', *fields) == len(fields) // 2
            assert len(conn.must('HGETALL', f'hash:{me}')) == len(fields)
            conn.must('MULTI')
            conn.must('UNLINK' if n % 2 else 'DEL', *names, f'hash:{me}')
            assert conn.must('EXEC') == [len(names) + 1]
            assert conn.must('EXISTS', *names, f'hash:{me}') == 0
        assert n > 5, n
    together([lambda me=me: client(me) for me in range(4)])


@moving(5, seed=15)
def flushes(srv, end):
    """Flushed data leaves in later turns, and its shard can move meanwhile. What is written behind
    the flush stays, and in the end the memory is free."""
    conn, n = srv.conn(), 0

    def used():
        return int(rows(conn, 'memory')['used_memory'])
    conn.must('FLUSHALL')
    before = used()
    while time.monotonic() < end:
        n += 1
        for i in range(400):
            conn.send('SET', f'flush:{i}', 'x' * 2000)
        for i in range(8):
            conn.send('RPUSH', f'pile:{i}', *(str(x).ljust(100) for x in range(500)))
        for _ in range(408):
            conn.read()
        assert conn.must('FLUSHALL', 'ASYNC' if n % 2 else 'SYNC') == b'OK'
        conn.must('SET', 'kept', str(n))
        assert conn.must('KEYS', '*') == [b'kept'] and conn.must('GET', 'kept') == str(n).encode()
    limit = time.monotonic() + 15
    while used() > before + (4 << 20) and time.monotonic() < limit:
        time.sleep(.02)
    assert used() <= before + (4 << 20), f'{used() - before} bytes more than before'
    assert n > 20, n


@moving(5, seed=16)
def loans_on_and_off(srv, end):
    """Values on loan to a reply while their shard moves, and a CONFIG that waits for the last loan."""
    value, admin = 'l' * 60000, srv.conn()
    for i in range(16):
        admin.must('SET', f'loan:{i}', value + str(i))

    def reader(me):
        conn = srv.conn()
        while time.monotonic() < end:
            picks = [random.randrange(16) for _ in range(8)]
            for i in picks:
                conn.send('GET', f'loan:{i}')
            for i in picks:
                assert conn.read() == (value + str(i)).encode(), i

    def writer():  # what is on loan is replaced meanwhile
        conn = srv.conn()
        while time.monotonic() < end:
            i = random.randrange(16)
            conn.must('SET', f'loan:{i}', value + str(i))

    def switch():
        conn, n = srv.conn(), 0
        while time.monotonic() < end or n % 2:
            assert conn.must('CONFIG', 'SET', 'zc-min', str(n % 2 * 2048)) == b'OK'
            n += 1
            time.sleep(.01)
        assert n > 20, n
    together([lambda me=me: reader(me) for me in range(4)] + [writer, switch])
    limit = time.monotonic() + 10
    while admin.must('DEBUG', 'BORROWCOUNT') and time.monotonic() < limit:
        time.sleep(.01)
    assert admin.must('DEBUG', 'BORROWCOUNT') == 0, 'a loan never came back'


@moving(4, seed=5)
def optimistic_counters(srv, end):
    """WATCH survives a move, still sees a foreign write and lets nothing through twice."""
    names, done, lost = [f'count:{i}' for i in range(4)], [], []

    def client(me):
        conn = srv.conn()
        while time.monotonic() < end:
            name = random.choice(names)
            conn.must('WATCH', name)
            value = int(conn.must('GET', name) or 0)
            conn.must('MULTI')
            conn.must('SET', name, str(value + 1))
            (done if conn.must('EXEC') is not None else lost).append(name)

    def leaver():  # clients that die with a WATCH in place
        while time.monotonic() < end:
            conn = srv.conn()
            conn.must('WATCH', *names)
            conn.close()
            time.sleep(.002)
    together([lambda me=me: client(me) for me in range(6)] + [leaver])
    total = sum(int(srv.conn().must('GET', name) or 0) for name in names)
    assert total == len(done) and lost, f'{total} counted, {len(done)} committed, {len(lost)} refused'


@moving(4, seed=6)
def invalidations(srv, end):
    """A tracked read is invalidated by the next write, wherever the key lives by then."""
    listener, writer, rounds = srv.conn(), srv.conn(), 0
    listener.must('HELLO', '3')
    listener.must('CLIENT', 'TRACKING', 'ON')
    while time.monotonic() < end:
        name = f'track:{rounds % 40}'
        listener.must('GET', name)
        writer.must('SET', name, str(rounds))
        push = listener.read()
        assert push[0] == b'invalidate' and push[1] == [name.encode()], push
        rounds += 1
    listener.close()
    assert rounds > 100


@moving(4, seed=7)
def events_and_expiry(srv, end):
    """Keyspace events and expiries of a shard go on under each of its owners."""
    conn, sub = srv.conn(), srv.conn(timeout=10)
    conn.must('CONFIG', 'SET', 'notify-keyspace-events', 'KEA')
    # The events wait in the server until the writes are over; a fast writer makes more than 32 MB.
    conn.must('CONFIG', 'SET', 'client-output-buffer-limit', 'pubsub 0 0 0')
    sub.send('PSUBSCRIBE', '__keyevent@0__:*')
    sub.read()
    seen, made = {'set': 0, 'expired': 0}, 0
    while time.monotonic() < end:
        for _ in range(20):
            conn.must('SET', f'brief:{made}', 'x', 'PX', '20')
            made += 1
    # The two kinds take different ways, so on a busy box a key's `set` can come after its `expired`.
    while min(seen['set'], seen['expired']) < made:
        try:
            _, _, channel, _ = sub.read()
        except TimeoutError:
            break
        kind = channel.decode().rsplit(':', 1)[1]
        seen[kind] = seen.get(kind, 0) + 1
    assert seen['set'] == made and seen['expired'] == made, f'{made} keys, {seen}'
    conn.must('CONFIG', 'SET', 'notify-keyspace-events', '')
    assert not conn.must('KEYS', 'brief:*')


@moving(5, seed=8)
def snapshots_and_config(srv, end):
    """SAVE, BGSAVE and CONFIG withdraw a seal or wait for the claim. None is refused."""
    conn, other = srv.conn(), srv.conn()
    saves = 0
    while time.monotonic() < end:
        for i in range(50):
            conn.send('SET', f'saved:{i}', f'{saves}:{i}')
        for i in range(50):
            assert conn.read() == b'OK'
        reply = conn.cmd('SAVE' if saves % 2 else 'BGSAVE')
        assert not isinstance(reply, RespError) or 'already in progress' in str(reply), reply
        assert other.must('CONFIG', 'SET', 'maxmemory', str(0 if saves % 2 else 10 ** 9)) == b'OK'
        other.must('CONFIG', 'SET', 'maxmemory-samples', str(5 + saves % 3))
        saves += 1
        time.sleep(.005)
    other.must('CONFIG', 'SET', 'maxmemory', '0')
    while rows(conn, 'persistence').get('rdb_bgsave_in_progress') == '1':
        time.sleep(.01)
    conn.must('DEBUG', 'RELOAD')
    for i in range(50):
        assert conn.must('GET', f'saved:{i}') == f'{saves - 1}:{i}'.encode()
    assert saves > 20, saves


@moving(4, seed=12)
def other_wakes(srv, end):
    """A key can become ready without a push: by RENAME and by RESTORE. A deleted stream ends the
    wait of its group's readers."""
    waiter, other, rounds = srv.conn(), srv.conn(), 0
    while time.monotonic() < end:
        source, dest, stream = f'src:{rounds}', f'dest:{rounds}', f'st:{rounds}'
        waiter.send('BLPOP', dest, '8')
        other.must('RPUSH', source, str(rounds))
        if rounds % 2:
            other.must('RENAME', source, dest)
        else:
            other.must('RESTORE', dest, '0', other.must('DUMP', source))
        assert waiter.read() == [dest.encode(), str(rounds).encode()], dest
        other.must('XGROUP', 'CREATE', stream, 'g', '$', 'MKSTREAM')
        waiter.send('XREADGROUP', 'GROUP', 'g', 'me', 'BLOCK', '8000', 'STREAMS', stream, '>')
        if rounds % 3:
            time.sleep(.001)
        other.must('DEL', stream)
        reply = waiter.read()
        assert isinstance(reply, RespError) and ('NOGROUP' in str(reply) or 'UNBLOCKED' in str(reply)), reply
        rounds += 1
    assert rounds > 100, rounds


@moving(6, seed=13)
def long_scripts(srv, end):
    """A worker inside a long command answers late. The seal is lifted, unrelated clients go on, and
    between the commands shards still move."""
    begin = rows(srv.conn())
    loops = v13_live.turns(srv, "for i=1,tonumber(ARGV[1]) do end return ARGV[2]", .008)

    def script():
        conn = srv.conn()
        while time.monotonic() < end:
            assert conn.must('EVAL', "for i=1,tonumber(ARGV[1]) do end return ARGV[2]", '1', 'turns',
                             str(loops), 'x') == b'x'
            time.sleep(.006)

    def bystander(me):
        conn, n = srv.conn(), 0
        while time.monotonic() < end:
            n += 1
            conn.must('SET', f'by:{me}', str(n))
            assert conn.must('GET', f'by:{me}') == str(n).encode()
    together([script] + [lambda me=me: bystander(me) for me in range(3)])
    now = rows(srv.conn())
    lifted, moved = (int(now[k]) - int(begin.get(k, 0)) for k in ('handoff_lifted_deadline', 'handoff_moved'))
    assert lifted > 10 and moved > 100, f'lifted {lifted}, moved {moved}'


@moving(4, seed=9)
def database_swaps(srv, end):
    """SWAPDB against moving shards: both databases stay whole."""
    a, b = srv.conn(), srv.conn()
    b.must('SELECT', '1')
    names = [f'swap:{i}' for i in range(20)]
    a.must('MSET', *[w for name in names for w in (name, 'zero')])
    b.must('MSET', *[w for name in names for w in (name, 'one')])
    swaps = 0
    while time.monotonic() < end:
        assert srv.conn().must('SWAPDB', '0', '1') == b'OK'
        swaps += 1
        left, right = set(a.must('MGET', *names)), set(b.must('MGET', *names))
        assert (left, right) == (({b'one'}, {b'zero'}) if swaps % 2 else ({b'zero'}, {b'one'})), (left, right)
    if swaps % 2:
        a.must('SWAPDB', '0', '1')
    assert swaps > 10, swaps


def counters(srv):
    """Runs last in its group. The group must have moved shards and must have made somebody wait."""
    got = rows(srv.conn())
    print('      ' + ' '.join(f'{k[8:]}={v}' for k, v in got.items() if k.startswith('handoff_') and v != '0'))
    assert int(got['handoff_moved']) > 1000, got['handoff_moved']
    assert int(got['handoff_frames_held']) > 0, 'no frame ever met a seal'
    assert int(got['handoff_lifted_log']) == int(got['handoff_lifted_room']) == 0
    assert int(got['handoff_moved']) + sum(int(v) for k, v in got.items() if k.startswith('handoff_lifted_')) \
        == int(got['handoff_started']), 'a handoff ended twice or not at all'


EVERYDAY = [own_writes, whole_batches, wide_commands, blocked_clients, stream_readers, other_wakes,
            optimistic_counters, invalidations, events_and_expiry, loans_on_and_off, flushes, long_scripts,
            snapshots_and_config, counters]


def groups(args):
    return [
        ('default', EVERYDAY, [], None),
        ('read-local', EVERYDAY, ['--read-local', '1'], None),
        ('reorder', [own_writes, whole_batches, optimistic_counters, counters], ['--reorder', '1'], None),
        ('strict', EVERYDAY, ['--strict-order', '1'], None),
        ('databases', [own_writes, database_swaps, blocked_clients, counters], ['--databases', '16'], None),
    ]


# ---- the log -------------------------------------------------------------------------------------

def replay(args, engine, policy, strict, failures):
    """O.P01 + C.C13. Few keys, many moves: every key's records come from many producers. After a
    kill the log has to give back the last acknowledged value of each."""
    leg = copy.copy(args)
    leg.engine, leg.mode, leg.oracle = engine, '1s', None
    name = f'{engine}-log-{policy}{"-strict" if strict else ""}'
    extra = ['--appendonly', 'yes', '--appendfsync', policy] + (['--strict-order', '1'] if strict else [])
    want, note = {}, ''
    try:
        with boot(leg, name, extra) as (process, admin, data):
            srv = v13_live.Server(leg, process, admin, data)
            end = time.monotonic() + 5

            def client(me):
                conn, n = srv.conn(), 0
                while time.monotonic() < end:
                    batch = [(f'log:{me}:{random.randrange(6)}', f'{n + i}') for i in range(16)]
                    n += 16
                    for key, value in batch:
                        conn.send('SET', key, value)
                    for key, value in batch:
                        assert conn.read() == b'OK'
                        want[key] = value
                    conn.must('MSET', f'pair:{me}:a', str(n), f'pair:{me}:b', str(n))
                    want[f'pair:{me}:a'] = want[f'pair:{me}:b'] = str(n)
            with Mover(srv, 11) as mover:
                together([lambda me=me: client(me) for me in range(6)])
            got = rows(admin)
            note = f'moved={got["handoff_moved"]} log_waits={got["handoff_log_waits"]} ' \
                   f'log_wakes={got["handoff_log_wakes"]} slowest={mover.slowest * 1000:.0f}ms'
            assert int(got['handoff_moved']) > 200, note
            if policy != 'always':
                time.sleep(2.2)  # the promise of everysec is a second
            process.send_signal(signal.SIGKILL)
            process.wait()
        with boot(leg, name + '-again', extra, existing_data=data) as (process, admin, _):
            wrong = [(k, v, admin.must('GET', k)) for k, v in want.items() if admin.must('GET', k) != v.encode()]
            assert not wrong, f'{len(wrong)} of {len(want)} keys, first {wrong[:3]}'
        print(f'PASS {engine:5} {name:32} {note}', flush=True)
    except Exception as error:  # noqa: BLE001
        failures.append(name)
        print(f'FAIL {engine:5} {name:32} {note} {type(error).__name__}: {error}', flush=True)


def stop_and_load(args, engine, by_signal, failures):
    """The server is told to save and stop while shards move and clients write. It exits cleanly, and
    the image holds what it had acknowledged."""
    leg = copy.copy(args)
    leg.engine, leg.mode, leg.oracle = engine, '1s', None
    name = f'{engine}-stop-{"sigterm" if by_signal else "shutdown"}'
    extra = ['--save', '900 1000000'] if by_signal else []
    acked, tried, note = {}, {}, ''
    try:
        with boot(leg, name, extra) as (process, admin, data):
            srv = v13_live.Server(leg, process, admin, data)

            def client(me):
                conn, n = srv.conn(), 0
                try:
                    while True:
                        n += 1
                        key = f'stop:{me}:{n % 50}'
                        tried[key] = str(n)
                        conn.must('SET', key, str(n))
                        acked[key] = str(n)
                except (OSError, EOFError, RespError):
                    pass  # the server is gone
            mover = Mover(srv, 17)
            mover.thread.start()
            writers = [threading.Thread(target=client, args=(me,), daemon=True) for me in range(5)]
            for writer in writers:
                writer.start()
            time.sleep(2)
            note = f'moved={rows(admin)["handoff_moved"]}'
            if by_signal:
                process.send_signal(signal.SIGTERM)
            else:
                admin.send('SHUTDOWN', 'SAVE')
            code = process.wait(20)
            mover.stop = True
            for writer in writers:
                writer.join(10)
            assert code == 0, f'exit code {code}'
        with boot(leg, name + '-again', extra, existing_data=data) as (process, admin, _):
            wrong = [(k, v, tried[k], admin.must('GET', k)) for k, v in acked.items()
                     if admin.must('GET', k) not in (v.encode(), tried[k].encode())]
            assert acked and not wrong, f'{len(wrong)} of {len(acked)} keys, first {wrong[:3]}'
        print(f'PASS {engine:5} {name:32} {note} keys={len(acked)}', flush=True)
    except Exception as error:  # noqa: BLE001
        failures.append(name)
        print(f'FAIL {engine:5} {name:32} {note} {type(error).__name__}: {error}', flush=True)


def main():
    bad = v13_live.main('v13_c1p_live', __doc__, groups)
    import argparse
    from pathlib import Path
    p = argparse.ArgumentParser(add_help=False)
    p.add_argument('--binary', type=Path)
    p.add_argument('--output', type=Path)
    p.add_argument('--port', type=int)
    p.add_argument('--cores')
    p.add_argument('--engine')
    p.add_argument('--only')
    args, _ = p.parse_known_args()
    failures = []
    if not args.only or 'log' in args.only:
        for engine in [args.engine] if args.engine else ['uring', 'epoll']:
            for policy, strict in (('always', False), ('everysec', False), ('always', True)):
                replay(args, engine, policy, strict, failures)
    if not args.only or 'stop' in args.only:
        for engine in [args.engine] if args.engine else ['uring', 'epoll']:
            for by_signal in (False, True):
                stop_and_load(args, engine, by_signal, failures)
    print('v13_c1p_live log and stop:', f'FAIL {len(failures)}' if failures else 'PASS')
    return bad or bool(failures)


if __name__ == '__main__':
    sys.exit(main())
