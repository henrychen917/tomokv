#!/usr/bin/env python3
"""Defects of server-side commands, each against Redis 7.4; run by gate.sh whole jobs.

tracking-exec  A tracking connection keeps its plain reads tracked after MULTI ... EXEC, and after
               a DISCARD or EXEC that a busy script answered. Every reply and every invalidation
               equals the oracle's.
unsub-order    No message of a channel after the acknowledgement that the connection has left it:
               channels, patterns, shard channels and RESET, and the reply stream of a RESP2
               connection that pipelines a command behind its last UNSUBSCRIBE. Subscribers
               that are reset with a change under way leave no subscription counted.
pause-fence    When CLIENT PAUSE has answered, no write of another connection takes effect any
               more: the one that a transaction held back by a test hook still had to make,
               and those of pipelines and transactions in flight. PAUSE still answers when a
               connection is blocked, waits, has closed, or pauses at the same moment.
acl-fence      When ACL SETUSER, ACL DELUSER or ACL LOAD has answered, no command that a
               connection had under way before takes effect any more. The change still answers
               beside blocked connections and beside other changes.

Each case owns its boots and its port. No timing tolerance decides a verdict: a publisher that
is still publishing, or a transaction that a hook holds back, is what opens a window.
"""
import argparse
import contextlib
import itertools
import json
import os
from pathlib import Path
import threading
import time
import traceback

from _lib import Conn, RespError, encode, info, shards_of
from authfix import Run, Server, clean as base_clean

CASES = ('tracking-exec', 'unsub-order', 'pause-fence', 'acl-fence')

# A script that computes for a while and writes nothing.
SPIN = "local t = 0 for i = 1, tonumber(ARGV[1]) do t = t + i end return 1"
# DEBUG TXN-PLACE-DEFER holds the next transaction back from all but its first shard for this
# long. That is the window of the fence cases: it is as wide as the hook makes it.
DEFER_US = 300000
# The file that the servers of the ACL case boot with. ACL LOAD reads it again.
ACL_FILE = 'user default on nopass ~* &* +@all\n'


def clean(value):
    if isinstance(value, RespError):
        return {'error': str(value)}
    if isinstance(value, (list, tuple)):
        return [clean(item) for item in value]
    return base_clean(value)


def poll(predicate, label, seconds=10):
    end = time.monotonic() + seconds
    while not predicate():
        assert time.monotonic() < end, label
        time.sleep(.002)


class Probe:
    """One boot of one server: connections, and what the cases share."""

    def __init__(self, port, oracle, rows, stack, aclfile=None):
        self.port, self.oracle, self.rows, self.stack = port, oracle, rows, stack
        self.aclfile = aclfile
        self.admin = self.peer()

    def peer(self, proto=2, timeout=30):
        conn = Conn('127.0.0.1', self.port, timeout=timeout)
        self.stack.callback(conn.close)
        if proto == 3:
            assert isinstance(conn.cmd('HELLO', 3), list)
        return conn

    def check(self, label, actual, expected):
        self.rows.append(dict(label=label, actual=clean(actual), expected=clean(expected)))
        assert actual == expected, (label, actual, expected)

    def settled(self):
        # The candidate hands invalidations from worker to worker. None is on its way any more.
        if not self.oracle:
            poll(lambda: not int(info(self.admin)['pubsub_inflight']), 'pushes still in flight')

    def pushes(self, conn, pong):
        """Everything that reaches `conn` before the answer to a PING sent now."""
        self.settled()
        conn.send('PING', 'srvfix-barrier')
        seen = []
        while (item := conn.read()) != pong:
            seen.append(item)
        return seen


# ---- tracking-exec ------------------------------------------------------------------------------

# Steps of the tracking connection. Afterwards a foreign connection writes a, b, c and d one by
# one; the invalidations that follow each write are the observation.
HISTORIES = {
    'plain': 'GET a, GET b',
    'exec-then-read': 'MULTI, GET a, EXEC, GET b',
    'read-then-exec': 'GET b, MULTI, GET a, EXEC',
    'exec-then-reads': 'MULTI, GET a, EXEC, GET b, GET c',
    'empty-exec': 'MULTI, EXEC, GET b',
    'write-exec': 'MULTI, SET d x, EXEC, GET b',
    'discard': 'MULTI, GET a, DISCARD, GET b',
    'exec-then-mget': 'MULTI, GET a, GET c, EXEC, MGET b d',
    'two-execs': 'MULTI, GET a, EXEC, MULTI, SET d x, EXEC, GET b, GET c',
    'watch-exec': 'WATCH a, MULTI, GET a, EXEC, GET b',
    'exec-hash': 'MULTI, GET a, EXEC, HGETALL h, EXISTS b',
}
MODES = ('default', 'noloop', 'optout', 'optin', 'redirect')


def tracking_history(p, name, mode, pipelined):
    prefix = f'te:{name}:{mode}:{int(pipelined)}:'
    keys = {k: prefix + k for k in 'abcdh'}
    for k in 'abcd':
        assert p.admin.must('SET', keys[k], '0') == b'OK'
    assert p.admin.must('HSET', keys['h'], 'f', '0') == 1
    reader = p.peer(2 if mode == 'redirect' else 3)
    sink, pong = reader, b'srvfix-barrier'
    option = []
    if mode == 'redirect':
        sink, pong = p.peer(2), [b'pong', b'srvfix-barrier']
        option = ['REDIRECT', sink.must('CLIENT', 'ID')]
        assert sink.must('SUBSCRIBE', '__redis__:invalidate')[0] == b'subscribe'
    elif mode != 'default':
        option = [mode.upper()]
    assert reader.must('CLIENT', 'TRACKING', 'ON', *option) == b'OK'
    steps = [tuple(keys.get(word, word) for word in step.split())
             for step in HISTORIES[name].split(', ')]
    if mode == 'optin':  # every plain read asks to be cached; inside MULTI one request serves all
        asked, inside = [], False
        for step in steps:
            if step[0] in ('GET', 'MGET', 'HGETALL', 'EXISTS') and not inside:
                asked.append(('CLIENT', 'CACHING', 'YES'))
            inside = step[0] == 'MULTI' or (inside and step[0] not in ('EXEC', 'DISCARD'))
            asked.append(step)
        steps = asked
    if pipelined:
        reader.raw(b''.join(encode(*step) for step in steps))
        replies = [reader.read() for _ in steps]
    else:
        replies = [reader.cmd(*step) for step in steps]
    observed = dict(replies=clean(replies), own=clean(p.pushes(sink, pong)), after={})
    for k in 'abcdh':
        if k == 'h':
            assert p.admin.must('HSET', keys[k], 'f', '1') == 0
        else:
            assert p.admin.must('SET', keys[k], '1') == b'OK'
        observed['after'][k] = clean(p.pushes(sink, pong))
    for conn in {reader, sink}:
        conn.close()
    return observed


def busy_history(p, end):
    """MULTI, then DISCARD or EXEC while a script of another connection is past the busy
    threshold, then a plain read. The window is certified: the server answers BUSY to a third
    connection before and after the command under test."""
    key = f'te:busy:{end}'
    assert p.admin.must('CONFIG', 'SET', 'busy-reply-threshold', 20) == b'OK'
    count = 1 << 24
    for attempt in range(8):
        assert p.admin.must('SET', key, '0') == b'OK'
        reader, runner, witness = p.peer(3), p.peer(), p.peer()
        assert reader.must('CLIENT', 'TRACKING', 'ON') == b'OK'
        assert reader.must('MULTI') == b'OK'
        runner.send('EVAL', SPIN, 0, count)

        def busy():
            reply = witness.cmd('PING')
            return isinstance(reply, RespError) and str(reply).startswith('BUSY')
        deadline = time.monotonic() + 30
        while not busy() and time.monotonic() < deadline:
            time.sleep(.002)
        reply = reader.cmd(end)
        certified = busy()
        # SCRIPT KILL keeps the row short; the script had written nothing.
        killed = witness.cmd('SCRIPT', 'KILL')
        ended = runner.read()
        p.rows.append(dict(busy_end=end, attempt=attempt, count=count, certified=certified,
                           killed=clean(killed), script=clean(ended)))
        observed = None
        if certified:
            read = reader.must('GET', key)
            own = p.pushes(reader, b'srvfix-barrier')
            assert p.admin.must('SET', key, '1') == b'OK'
            observed = dict(reply=clean(reply), read=clean(read), own=clean(own),
                            after=clean(p.pushes(reader, b'srvfix-barrier')))
        for conn in (reader, runner, witness):
            conn.close()
        if observed:
            assert p.admin.must('CONFIG', 'SET', 'busy-reply-threshold', 5000) == b'OK'
            return observed
        count *= 2
    raise AssertionError('no busy window was certified in 8 attempts')


def tracking_exec(p, wanted):
    observed = {}
    for name, mode, pipelined in itertools.product(HISTORIES, MODES, (False, True)):
        observed[f'{name}/{mode}/{int(pipelined)}'] = tracking_history(p, name, mode, pipelined)
    for end in ('DISCARD', 'EXEC'):
        observed['busy/' + end] = busy_history(p, end)
    # The oracle's own answers must show what the row is about, or the row proves nothing.
    p.check('a read after EXEC is invalidated',
            len(observed['exec-then-read/default/0']['after']['b']), 1)
    p.check('a read after a busy DISCARD is invalidated', len(observed['busy/DISCARD']['after']), 1)
    for label, want in (wanted or {}).items():
        p.check(label, observed[label], want)
    return observed


# ---- unsub-order --------------------------------------------------------------------------------

ITERATIONS = 400
KINDS = {
    'channel': ('SUBSCRIBE', 'UNSUBSCRIBE', b'subscribe', b'unsubscribe', b'message',
                'PUBLISH', 'uo:c', 'uo:c'),
    'pattern': ('PSUBSCRIBE', 'PUNSUBSCRIBE', b'psubscribe', b'punsubscribe', b'pmessage',
                'PUBLISH', 'uo:p:*', 'uo:p:1'),
    'shard': ('SSUBSCRIBE', 'SUNSUBSCRIBE', b'ssubscribe', b'sunsubscribe', b'smessage',
              'SPUBLISH', 'uo:s', 'uo:s'),
}


def flood(port, stop, verb, channel, counts):
    conn = Conn('127.0.0.1', port, timeout=30)
    batch = encode(verb, channel, 'flood') * 32
    try:
        while not stop.is_set():
            conn.raw(batch)
            for _ in range(32):
                delivered = conn.read()
                assert isinstance(delivered, int), delivered
                counts[0] += 1
                counts[1] += delivered
    finally:
        conn.close()


def kept_subscription(port, proto, kind, result):
    """Subscribe, unsubscribe, PING, with another subscription kept: after the acknowledgement of
    the unsubscribe and before the answer to the PING nothing of that kind may arrive."""
    sub, unsub, ack, unack, message, _, name, _ = KINDS[kind]
    conn = Conn('127.0.0.1', port, timeout=30)
    try:
        if proto == 3:
            conn.cmd('HELLO', 3)
        assert conn.cmd('SUBSCRIBE', 'uo:keep')[0] == b'subscribe'
        stale = received = 0
        pong = b'fence' if proto == 3 else [b'pong', b'fence']
        for _ in range(ITERATIONS):
            conn.send(sub, name)
            while conn.read()[0] != ack:
                pass
            conn.send(unsub, name)
            while True:
                item = conn.read()
                if item[0] == unack:
                    break
                received += item[0] == message
            conn.send('PING', 'fence')
            while (item := conn.read()) != pong:
                stale += isinstance(item, list) and item[0] == message
        result[f'kept/{kind}/resp{proto}'] = dict(stale=stale, received_before_ack=received)
    finally:
        conn.close()


def left_mode(port, follow, label, result):
    """RESP2: the last UNSUBSCRIBE with a command pipelined behind it. Once the connection has left
    subscriber mode the next two frames are the replies of that command and of ECHO."""
    conn = Conn('127.0.0.1', port, timeout=30)
    try:
        out_of_step = 0
        for i in range(ITERATIONS):
            fence = b'fence%d' % i
            if follow[0] == 'RESET':
                assert conn.cmd('SUBSCRIBE', 'uo:c')[0] == b'subscribe'
                conn.raw(encode('RESET') + encode('PUBLISH', 'uo:none', 'x') + encode('ECHO', fence))
                while conn.read() != b'RESET':
                    pass
            else:
                assert conn.cmd('SUBSCRIBE', 'uo:c')[0] == b'subscribe'
                conn.raw(encode('UNSUBSCRIBE', 'uo:c') + encode(*follow) + encode('ECHO', fence))
                while True:
                    item = conn.read()
                    if isinstance(item, list) and item[0] == b'unsubscribe':
                        assert item[2] == 0, item
                        break
            first, second = conn.read(), conn.read()
            if second != fence or (isinstance(first, list) and first and first[0] == b'message'):
                out_of_step += 1
                while second != fence:
                    second = conn.read()
        result['left/' + label] = dict(out_of_step=out_of_step)
    finally:
        conn.close()


def vanishing(port, result):
    """Subscribers that are reset with a change of subscription under way. The worker of each
    channel answers the change and the close in the order it got them: no count stays behind."""
    for i in range(ITERATIONS):
        conn = Conn('127.0.0.1', port, timeout=30)
        for verb, ack in (('SSUBSCRIBE', b'ssubscribe'), ('SUBSCRIBE', b'subscribe')):
            conn.send(verb, 'uo:s' if verb[0:2] == 'SS' else 'uo:c')
            while conn.read()[0] != ack:  # publications of the first channel come in between
                pass
        conn.raw(encode('SSUBSCRIBE', f'uo:gone:{i % 7}') + encode('PSUBSCRIBE', 'uo:p:*'))
        conn.close(reset=True)
    result['vanished'] = ITERATIONS


# Subscriptions and channels that the server counts, all zero once every subscriber has gone.
GAUGES = ('pubsub_channels', 'pubsub_patterns', 'pubsubshard_channels')
OWN_GAUGES = ('pubsub_subscriptions', 'pubsubshard_subscriptions', 'pubsub_home_entries',
              'pubsub_pending_commands', 'pubsub_inflight')


def unsub_order(p, wanted):
    stop = threading.Event()
    counts = {kind: [0, 0] for kind in KINDS}
    result, errors = {}, []

    def guarded(function, *args):
        try:
            function(*args)
        except Exception:
            errors.append(traceback.format_exc())
            stop.set()

    floods = [threading.Thread(target=guarded, args=(flood, p.port, stop, KINDS[kind][5],
                                                      KINDS[kind][7], counts[kind]))
              for kind in KINDS]
    workers = [threading.Thread(target=guarded, args=(kept_subscription, p.port, proto, kind, result))
               for kind in KINDS for proto in (2, 3)]
    workers += [threading.Thread(target=guarded, args=(left_mode, p.port, follow, label, result))
                for label, follow in (('publish', ('PUBLISH', 'uo:c', 'bye')),
                                      ('numsub', ('PUBSUB', 'NUMSUB', 'uo:c')),
                                      ('reset', ('RESET',)))]
    workers.append(threading.Thread(target=guarded, args=(vanishing, p.port, result)))
    for thread in floods + workers:
        thread.start()
    for thread in workers:
        thread.join()
    stop.set()
    for thread in floods:
        thread.join()
    assert not errors, errors[0]
    p.rows.append(dict(result=result, published={k: v[0] for k, v in counts.items()},
                       delivered={k: v[1] for k, v in counts.items()}))
    # A row in which no message ever reached a toggling connection would prove nothing.
    for kind in KINDS:
        p.check(f'{kind}: publications reached the subscribers', counts[kind][1] > ITERATIONS, True)
    for label in sorted(result):
        if label.startswith('kept/'):
            p.check(label + ': no message after the acknowledgement', result[label]['stale'], 0)
        elif label.startswith('left/'):
            p.check(label + ': replies in step', result[label]['out_of_step'], 0)
    p.check('all variants ran', len(result), 10)
    # Closes are served in the background: the counts reach zero, or the row fails here.
    gauges = GAUGES + (() if p.oracle else OWN_GAUGES)
    counted = {}

    def idle():
        counted.update({name: info(p.admin)[name] for name in gauges})
        return set(counted.values()) == {'0'}
    try:
        poll(idle, 'counts of subscriptions')
    except AssertionError:
        pass
    p.check('nothing is counted once all subscribers are gone', counted,
            dict.fromkeys(gauges, '0'))
    return None


# ---- pause-fence --------------------------------------------------------------------------------

def far_key(p, first, names):
    """A key that another worker owns than `first`, or at least another shard. The hook holds a
    transaction back from every shard but its first, and a worker that owns both runs them in
    one step."""
    if p.oracle:
        return next(names)
    (home, owner), = shards_of(p.admin, [first])
    spare = None
    for name in itertools.islice(names, 256):
        (shard, there), = shards_of(p.admin, [name])
        if there != owner:
            return name
        if shard != home and spare is None:
            spare = name
    assert spare, 'every key is on one shard'
    return spare


def fenced(p, label, command, expected=b'OK', prepare=None, closes=False, cleanup=None):
    """Send `command` on the admin connection while a transaction of another connection is under
    way, and require its write to be there when the command has answered.

    The transaction increments two keys of two shards. The candidate has accepted it, and
    DEBUG TXN-PLACE-DEFER keeps it from its second shard for DEFER_US: that write is still to
    come, and a read of that key is not kept waiting. No clock decides the verdict. The key
    had its old value just before the command went out and has the new one at the answer: the
    command waited. If it still has the old one, either the transaction had not been accepted
    yet (the command then holds or refuses it, and the attempt is repeated), or the write
    arrives after the answer, which is the defect. Redis runs one command at a time and
    cannot show the window: there only the replies are compared.
    """
    first = f'sf:{label}:first'
    names = (f'sf:{label}:{i}' for i in itertools.count())
    for attempt in range(8):
        last = far_key(p, first, names)
        assert p.admin.must('MSET', first, 0, last, 0) == b'OK'
        writer = p.peer()
        if prepare:
            prepare(writer)
        if not p.oracle:
            assert p.admin.must('DEBUG', 'TXN-PLACE-DEFER', DEFER_US) == b'OK'
        writer.raw(encode('MULTI') + encode('INCR', first) + encode('INCR', last) + encode('EXEC'))
        queued = [writer.read() for _ in range(3)]
        if closes:  # the connection goes away with its transaction under way
            writer.close(reset=True)
        outstanding = p.admin.must('GET', last) == b'0'
        reply = p.admin.cmd(*command)
        at_answer = p.admin.must('GET', last)
        late = False
        if at_answer == b'0' and not p.oracle:
            # Held or refused, unless the write still arrives: the hook lets it go at DEFER_US.
            end = time.monotonic() + 3e-6 * DEFER_US
            while not late and time.monotonic() < end:
                time.sleep(.005)
                late = p.admin.must('GET', last) != b'0'
        if cleanup:
            cleanup()
        result = None
        if not closes:
            try:
                result = clean(writer.read())
            except (EOFError, OSError):
                result = 'closed'
            writer.close()
        if not p.oracle:
            assert p.admin.must('DEBUG', 'TXN-PLACE-DEFER', 0) == b'OK'
        p.rows.append(dict(fenced=label, attempt=attempt, queued=clean(queued),
                           outstanding=outstanding, reply=clean(reply),
                           at_answer=clean(at_answer), late=late, exec=result))
        p.check(label + ': queued', queued, [b'OK', b'QUEUED', b'QUEUED'])
        p.check(label + ': reply', reply, expected)
        p.check(label + ': no write after the answer', late, False)
        if p.oracle or (outstanding and at_answer == b'1'):
            return
    raise AssertionError(label + ': no window was certified in 8 attempts')


def loaded(p, label, command, undo, rounds, prepare=None, keys=16, setup=None, expected=b'OK'):
    """Pipelines and transactions of INCRs on four connections, and `command` in the middle of
    them. After its answer the counters are read twice. They must not move in between."""
    names = [f'sf:{label}:{i}' for i in range(keys)]
    plain = b''.join(encode('INCR', name) for name in names) * 2, 2 * keys
    exec_ = b''.join(encode('MULTI') + encode('INCR', a) + encode('INCR', b) + encode('EXEC')
                     for a, b in zip(names[::2], names[1::2])), 2 * keys
    stop = threading.Event()
    errors, late, running = [], 0, []

    def load(index):
        conn = Conn('127.0.0.1', p.port, timeout=30)
        try:
            if prepare:
                prepare(conn)
            batch, replies = exec_ if index % 2 else plain
            while not stop.is_set():
                conn.raw(batch)
                for _ in range(replies):
                    conn.read()
                running.append(index)
        except (EOFError, OSError):
            pass  # the command under test may close the connection
        except Exception:
            errors.append(traceback.format_exc())
        finally:
            conn.close()

    for round_ in range(rounds):
        stop.clear()
        if setup:
            setup(round_)
        threads = [threading.Thread(target=load, args=(i,)) for i in range(4)]
        for thread in threads:
            thread.start()
        del running[:]
        # All four have a batch behind them before the command goes out.
        poll(lambda: len(set(running)) == 4 or errors, 'the load never started')
        assert not errors, errors[0]
        p.check(f'{label}: reply {round_}', p.admin.cmd(*command(round_)), expected)
        first = p.admin.must('MGET', *names)
        time.sleep(.02)
        second = p.admin.must('MGET', *names)
        late += first != second
        stop.set()
        undo(round_)
        for thread in threads:
            thread.join()
        assert not errors, errors[0]
        p.admin.must('DEL', *names)
    p.rows.append(dict(loaded=label, rounds=rounds, late=late))
    p.check(label + ': rounds with an effect after the answer', late, 0)


def alive(p, label, action, expected=b'OK'):
    """`action` answers. A reply that never comes ends in the timeout of the connection."""
    try:
        p.check(label, action(), expected)
    except (TimeoutError, OSError) as error:
        raise AssertionError(f'{label}: no answer ({error!r})')


def pause_fence(p, wanted):
    unpause = lambda *_: p.check('unpause', p.admin.cmd('CLIENT', 'UNPAUSE'), b'OK')
    fenced(p, 'pause-write', ('CLIENT', 'PAUSE', 60000, 'WRITE'), cleanup=unpause)
    fenced(p, 'pause-write-closed', ('CLIENT', 'PAUSE', 60000, 'WRITE'), closes=True,
           cleanup=unpause)
    loaded(p, 'pause-load', lambda r: ('CLIENT', 'PAUSE', 60000, 'WRITE'), unpause, rounds=12)

    # Connections that wait for something else do not keep the answer back.
    blocked, waiting, queued, subscriber = p.peer(), p.peer(), p.peer(), p.peer()
    blocked.send('BLPOP', 'sf:list', 0)
    waiting.send('WAIT', 1, 0)
    assert queued.must('MULTI') == b'OK' and queued.must('SET', 'sf:queued', 1) == b'QUEUED'
    assert subscriber.must('SUBSCRIBE', 'sf:channel')[0] == b'subscribe'
    if not p.oracle:
        poll(lambda: int(info(p.admin, 'clients')['blocked_clients']) >= 2, 'two blocked clients')
    for mode in ('WRITE', 'ALL'):
        alive(p, f'pause {mode} beside waiting connections',
              lambda: p.admin.cmd('CLIENT', 'PAUSE', 30, mode))
        alive(p, f'unpause after {mode}', lambda: p.admin.cmd('CLIENT', 'UNPAUSE'))
    alive(p, 'the blocked connection is served afterwards',
          lambda: (p.admin.must('RPUSH', 'sf:list', 'v'), blocked.read())[1], [b'sf:list', b'v'])
    alive(p, 'the queued transaction runs afterwards', lambda: queued.cmd('EXEC'), [b'OK'])

    # Two connections that pause at the same moment do not wait for each other.
    pair = [p.peer(), p.peer()]
    for round_ in range(50):
        for conn in pair:
            conn.send('CLIENT', 'PAUSE', 10, 'WRITE')
        for conn in pair:
            alive(p, f'simultaneous pause {round_}', conn.read)
    alive(p, 'unpause after simultaneous pauses', lambda: p.admin.cmd('CLIENT', 'UNPAUSE'))

    # Program order on the pausing connection itself, with a write of its own before the pause.
    p.admin.raw(encode('SET', 'sf:own', 'v') + encode('CLIENT', 'PAUSE', 10, 'WRITE') +
                encode('GET', 'sf:own') + encode('CLIENT', 'UNPAUSE'))
    alive(p, 'pipeline around a pause', lambda: [p.admin.read() for _ in range(4)],
          [b'OK', b'OK', b'v', b'OK'])
    return None


# ---- acl-fence ----------------------------------------------------------------------------------

def acl_user(p, name):
    """A user with every right, and the login of a connection as that user."""
    assert p.admin.must('ACL', 'SETUSER', name, 'reset', 'on', '>pw', '+@all', '~*', '&*') == b'OK'
    return lambda conn: p.check(name + ': login', conn.cmd('AUTH', name, 'pw'), b'OK')


def acl_fence(p, wanted):
    def fresh(name):  # every attempt starts from all rights again
        return lambda conn: acl_user(p, name)(conn)
    # The transaction of the user was admitted with all rights. The change takes away what it
    # needs.
    for label, rules in (('command', ('-incr',)), ('keys', ('resetkeys',)), ('all', ('-@all',))):
        name = 'sf-' + label
        fenced(p, 'acl-setuser-' + label, ('ACL', 'SETUSER', name, *rules), prepare=fresh(name))
    fenced(p, 'acl-deluser', ('ACL', 'DELUSER', 'sf-gone'), expected=1, prepare=fresh('sf-gone'))
    fenced(p, 'acl-setuser-closed', ('ACL', 'SETUSER', 'sf-closed', '-incr'), closes=True,
           prepare=fresh('sf-closed'))

    # ACL LOAD takes the right away through the file. It also drops every user that the file
    # does not name; the parts below make their own. These windows come first, on a server
    # that has seen no load yet: the hook holds one transaction, and after aborted ones a
    # first attempt that is refused takes the hold with it.
    def by_file(conn):
        fresh('sf-file')(conn)
        p.aclfile.write_text(ACL_FILE + 'user sf-file on >pw ~* &* +@all -incr\n')
    fenced(p, 'acl-file', ('ACL', 'LOAD'), prepare=by_file)
    p.check('the file is in force', p.admin.cmd('ACL', 'USERS'), [b'default', b'sf-file'])

    login = acl_user(p, 'sf-load')
    for label, rule, back in (('command', '-incr', '+incr'), ('keys', 'resetkeys', '~*')):
        loaded(p, 'acl-load-' + label, lambda r: ('ACL', 'SETUSER', 'sf-load', rule),
               lambda r: p.check('rights back', p.admin.cmd('ACL', 'SETUSER', 'sf-load', back),
                                 b'OK'), rounds=12, prepare=login)
    loaded(p, 'acl-load-deluser', lambda r: ('ACL', 'DELUSER', 'sf-load'), lambda r: None,
           rounds=12, prepare=login, setup=lambda r: acl_user(p, 'sf-load'), expected=1)

    # A blocked connection of the user does not keep the answer back, and is asked again when
    # it is served: the reply is the oracle's.
    observed = {}
    blocked = p.peer()
    acl_user(p, 'sf-blocked')(blocked)
    blocked.send('BLPOP', 'sf:acl-list', 0)
    if not p.oracle:
        poll(lambda: int(info(p.admin, 'clients')['blocked_clients']) >= 1, 'a blocked client')
    alive(p, 'a change beside a blocked connection of the user',
          lambda: p.admin.cmd('ACL', 'SETUSER', 'sf-blocked', '-blpop'))
    alive(p, 'data for the blocked connection', lambda: p.admin.cmd('RPUSH', 'sf:acl-list', 'v'), 1)
    alive(p, 'the blocked connection answers', lambda: observed.setdefault(
        'blocked after the change', clean(blocked.read())) is not None, True)
    observed['list after the change'] = clean(p.admin.must('LRANGE', 'sf:acl-list', 0, -1))

    # Changes at the same moment do not wait for each other, nor does a pause beside a change.
    acl_user(p, 'sf-one')
    acl_user(p, 'sf-two')
    pair = [p.peer(), p.peer()]
    for round_ in range(50):
        pair[0].send('ACL', 'SETUSER', 'sf-one', '-get' if round_ % 2 else '+get')
        pair[1].send(*(('ACL', 'SETUSER', 'sf-two', '-get' if round_ % 2 else '+get')
                       if round_ % 4 < 2 else ('CLIENT', 'PAUSE', 5, 'WRITE')))
        for conn in pair:
            alive(p, f'simultaneous change {round_}', conn.read)
    alive(p, 'unpause', lambda: p.admin.cmd('CLIENT', 'UNPAUSE'))

    # Replies of the changing connection stay in order, also for a change inside a transaction.
    p.admin.raw(encode('SET', 'sf:acl-own', 'v') + encode('ACL', 'SETUSER', 'sf-one', '-set') +
                encode('GET', 'sf:acl-own') + encode('MULTI') +
                encode('ACL', 'SETUSER', 'sf-one', '+set') + encode('EXEC') +
                encode('ACL', 'DELUSER', 'sf-one', 'sf-two', 'sf-none') +
                encode('ACL', 'SETUSER', 'sf-new', 'on'))
    alive(p, 'pipeline around changes', lambda: [p.admin.read() for _ in range(8)],
          [b'OK', b'OK', b'v', b'OK', b'QUEUED', [b'OK'], 2, b'OK'])
    for label, want in (wanted or {}).items():
        p.check(label, observed[label], want)

    return observed


def probe(case, port, rows, oracle, wanted, aclfile):
    with contextlib.ExitStack() as stack:
        p = Probe(port, oracle, rows, stack, aclfile)
        return dict(zip(CASES, (tracking_exec, unsub_order, pause_fence, acl_fence)))[case](p, wanted)


def main():
    os.environ['LC_ALL'] = 'C'
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--case', choices=CASES, required=True)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--oracle', required=True)
    parser.add_argument('--cores', required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    failed = 0
    wanted = None
    for binary, oracle in ((args.oracle, True), (args.binary, False)):
        run = Run(args, binary, oracle)
        legs = [('redis', 'oracle', 16, 0)] if oracle else itertools.product(
            ('1s',), ('uring', 'epoll'), (1, 16), (0, 1))
        for mode, engine, databases, strict in legs:
            label = f'{mode}-{engine}-db{databases}-strict{strict}'
            extra = ['--enable-debug-command', 'yes']
            aclfile = None
            if args.case == 'acl-fence':
                aclfile = run.path / (label + '.acl')
                aclfile.write_text(ACL_FILE)
                extra += ['--aclfile', str(aclfile)]
            if not oracle:
                extra += ['--net-io', engine, '--databases', str(databases),
                          '--strict-order', str(strict)]
            rows = []
            try:
                with Server(run, label, mode, extra=extra):
                    observed = probe(args.case, args.port, rows, oracle, wanted, aclfile)
                if oracle:
                    wanted = observed
                run.check(label, True, True)
            except Exception:
                traceback.print_exc()
                run.check(label, False, True)
            (run.path / (label + '.json')).write_text(json.dumps(rows, indent=2) + '\n')
        failed += run.finish()
    return int(failed != 0)


if __name__ == '__main__':
    raise SystemExit(main())
