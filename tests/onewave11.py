#!/usr/bin/env python3
"""onewave11: liveness of one-wave claim placement (AUD-A A1, TomoKV 1.1).

Usage: onewave11.py HOST PORT

A server booted with --enable-debug-command yes --key-lb 0 --client-lb 0, eight fused workers,
either atomic setting. Every schedule holds one owner with a long single-key script, queues the
contenders behind it in a chosen producer-lane order (connections placed with DEBUG IO-THREAD,
keys with DEBUG SHARDS) and requires every reply within HANG_S seconds of the script's reply. A
missing reply is a deadlock: the row fails with the INFO counters that kept moving.

  park-set   C1 pipelines SET ga and MULTI; SET ex; SET eb; EXEC (eb on ga's shard); C2 sends the
             claim-first EVAL on {ga, ex}. With one-wave EXEC placement (fused 1.1) the EXEC claims
             ex in its first invocation; its other fragment parks at dispatch behind C1's own SET,
             which is refused by the script's started claim on ga; the script waits for ex.
  park-mset  The same with C1's first command MSET ga gb (a blind atomic group); atomic 1 only.
  three-party  X (MULTI SET a SET b EXEC or claim-first EVAL) on {a,b}, younger EVAL U
             on {a,b}, plain SET b W, owner(b) busy, lanes U,W < X on owner(b). AUD-A's inbox-gate
             cycle; it does not close (a refused writer re-parks after one pass) and must complete.
Each schedule also proves that its window opened (vacuous-validation rule): the script outlived
the sends, and the mechanism's counter moved (dispatch park, refused writer or partial placement)."""

import os
from v13_r0_ow44 import cases, expect as serial_expect, require
import select
import sys
import time

import _lib
import exec_dispatch
from _lib import Conn, encode

HANG_S = 10.0
HOLD_S = 0.6
TWO_KEY = "redis.call('SET',KEYS[1],ARGV[1]) redis.call('SET',KEYS[2],ARGV[1]) return ARGV[1]"
FIELDS = ('atomic_txn_writer_waits', 'atomic_deferred_polls', 'atomic_deferred_tasks',
          'atomic_exec_order_holds', 'atomic_txn_place_waits', 'atomic_txn_wounds',
          'atomic_group_wounds', 'atomic_txn_dooms', 'atomic_group_dooms',
          'script_onewave_wounds', 'script_onewave_wait_polls', 'exec_onewave_invocations',
          'script_onewave_place_invocations', 'script_claim_first_commits', 'script_claim_first_starts')


class Hang(Exception):
    pass


def counters(conn):
    table = _lib.info(conn, 'all')
    return {k: int(table[k]) for k in FIELDS if k in table}


def delta(after, before):
    return {k: after[k] - before.get(k, 0) for k in after if after[k] != before.get(k, 0)}


class Geometry:
    def __init__(self, host, port):
        self.host, self.port = host, port
        self.ctl = Conn(host, port, timeout=60)
        self.topo = _lib.topology(self.ctl)
        self.mode = self.topo.mode
        self.rows = []
        self.used = set()
        self.rounds = 0
        self.spare = []

    def conn_on(self, tid):
        for _ in range(800):
            c = Conn(self.host, self.port, timeout=60)
            got = c.cmd('DEBUG', 'IO-THREAD')
            if got == tid:
                return c
            self.spare.append(c)
            if len(self.spare) > 64:
                for s in self.spare:
                    s.close()
                self.spare = []
        raise AssertionError('no connection landed on IO thread %r' % tid)

    def keys(self, prefix, limit=4000):
        names = ['%s:%d' % (prefix, i) for i in range(limit)]
        _, rows = _lib.stable_key_placement(self.ctl, names, self.topo)
        return [(k, s, o) for k, (s, o) in zip(names, rows)]

    def pick(self, rows, pred, avoid=()):
        for k, s, o in rows:
            if k not in self.used and k not in avoid and pred(s, o):
                self.used.add(k)
                return k, s
        raise AssertionError('no key with the required placement')

    def busy_key(self, rows, owner, avoid_shards):
        """A key on another shard of `owner`; a script on it holds the owner for HOLD_S."""
        k, _ = self.pick(rows, lambda s, o: o == owner and s not in avoid_shards)
        if not self.rounds:
            self.rounds = _lib.hold_loops(self.ctl, k, HOLD_S)
        return k

    def exs(self):
        return sorted(self.topo.owners)


def await_replies(conns, deadline):
    """{name: [replies]} or raise Hang({name: replies so far})."""
    got, pending = {}, []
    for name, conn, n in conns:
        out = []
        try:
            for _ in range(n):
                left = deadline - time.monotonic()
                if left <= 0:
                    raise TimeoutError
                conn.sock.settimeout(left)
                out.append(conn.read())
        except (TimeoutError, OSError):
            pending.append(name)
        got[name] = out
    if pending:
        raise Hang({'pending': pending, 'got': got})
    return got


def run_schedule(g, rep, name, setup, send, expect, witness):
    """setup() -> context; send(ctx) -> [(name, conn, n_replies)]; expect(ctx, replies) -> str|None;
    witness(delta) -> str|None (None = the window opened)."""
    ctx = setup()
    before = counters(g.ctl)
    t0 = time.monotonic()
    ctx['busy'].send('EVAL', _lib.HOLD, '1', ctx['busy_key'], g.rounds)
    time.sleep(0.03)
    waits = send(ctx)
    # No read on this connection since sending the script. Check readiness at the
    # last send, before the blocking read can make the timing test tautological.
    already_ready = bool(select.select([ctx['busy'].sock], [], [], 0)[0])
    t_sent = time.monotonic() - t0
    try:
        held = await_replies([('script', ctx['busy'], 1)], time.monotonic() + 30)
        t_held = time.monotonic() - t0
        replies = await_replies(waits, time.monotonic() + HANG_S)
    except Hang as hang:
        moved = [delta(counters(g.ctl), before)]
        time.sleep(2)
        moved.append(delta(counters(g.ctl), before))
        probe = Conn(g.host, g.port, timeout=10)
        try:
            alive = probe.cmd('PING')
        except Exception as exc:  # noqa: BLE001
            alive = repr(exc)
        rep.bad(name, 'DEADLOCK: no reply within %ss: %r; PING %r; counters %r then %r' % (
            HANG_S, hang.args[0], alive, moved[0], moved[1]))
        return False
    d = delta(counters(g.ctl), before)
    if held['script'] != [0]:
        raise AssertionError(('reply of the script', held))
    if already_ready or t_held <= t_sent:
        rep.bad(name, 'window did not open: the script had already ended (read %.3fs, sends %.3fs)' %
                (t_held, t_sent))
        return False
    problem = expect(ctx, replies)
    if problem:
        rep.bad(name, 'wrong replies: %s (%r)' % (problem, replies))
        return False
    missing = witness(d)
    if missing:
        rep.bad(name, 'window did not open: %s (counters %r)' % (missing, d))
        return False
    rep.ok(name, 'held %.3fs, all replies %.3fs later; %r' % (
        t_held, time.monotonic() - t0 - t_held, {k: d[k] for k in sorted(d)}))
    return True


def park_schedule(g, rep, variant, perm):
    """perm = (C2 io, C1 io, A1 owner, A2 owner); all are fused workers."""
    w2, w1, wa1, wa2 = perm
    label = 'park-%s %s C2=%d C1=%d A1=%d A2=%d' % (variant, g.mode, w2, w1, wa1, wa2)

    def setup():
        rows = g.keys('ow11p-%s-%d%d%d%d' % (variant, w2, w1, wa1, wa2))
        ga, sga = g.pick(rows, lambda s, o: o == wa1)
        ex, sex = g.pick(rows, lambda s, o: o == wa2)
        if variant == 'set':
            eb, _ = g.pick(rows, lambda s, o: s == sga)
            gb = None
        else:
            gb, sgb = g.pick(rows, lambda s, o: o not in (wa1, wa2))
            eb, _ = g.pick(rows, lambda s, o: s == sgb)
        busy_key = g.busy_key(rows, wa1, {sga})
        busy_io = wa1
        for k in (ga, ex, eb, gb):
            if k:
                g.ctl.must('SET', k, '0')
        return {'ga': ga, 'gb': gb, 'ex': ex, 'eb': eb, 'busy_key': busy_key,
                'busy': g.conn_on(busy_io), 'c1': g.conn_on(w1), 'c2': g.conn_on(w2),
                'observer': g.conn_on(w2)}

    held_witness = False

    def send(ctx):
        nonlocal held_witness
        before_exec = exec_dispatch.calls(ctx['observer'].cmd)
        first = (encode('SET', ctx['ga'], 'g') if variant == 'set' else
                 encode('MSET', ctx['ga'], 'g', ctx['gb'], 'g'))
        ctx['c1'].raw(first + encode('MULTI') + encode('SET', ctx['ex'], 'e') +
                      encode('SET', ctx['eb'], 'e') + encode('EXEC'))
        time.sleep(0.02)
        if variant == 'mset':
            held_witness = exec_dispatch.held(ctx['observer'].cmd, ctx['c1'].sock, before_exec)
        ctx['c2'].send('EVAL', TWO_KEY, 2, ctx['ga'], ctx['ex'], 'u')
        return [('c1', ctx['c1'], 5), ('c2', ctx['c2'], 1)]

    def expect(ctx, replies):
        keys = ('ga', 'ex', 'eb') + (('gb',) if variant == 'mset' else ())
        final = [g.ctl.cmd('GET', ctx[k]) for k in keys]
        serial_expect('park-' + variant, replies, final)

    def witness(d):
        if variant == 'mset' and not held_witness:
            return 'EXEC dispatched or replied while its blind MSET predecessor was held'
        if variant == 'set' and d.get('atomic_txn_writer_waits', 0) <= 0:
            return "C1's SET was never refused by the script's claim"
        return None

    if variant == 'mset':
        exec_dispatch.control(g.host, g.port)
    return run_schedule(g, rep, label, setup, send, expect, witness)


def three_party(g, rep, tu, tx, ta, tb, x_exec=True):
    label = 'three-party %s X=%s U,W@%d X@%d a@%d b@%d' % (
        g.mode, 'EXEC' if x_exec else 'EVAL', tu, tx, ta, tb)

    def setup():
        rows = g.keys('ow11t-%d%d%d%d' % (tu, tx, ta, tb))
        a, _ = g.pick(rows, lambda s, o: o == ta)
        b, sb = g.pick(rows, lambda s, o: o == tb)
        busy_key = g.busy_key(rows, tb, {sb})
        g.ctl.must('SET', a, '0')
        g.ctl.must('SET', b, '0')
        return {'a': a, 'b': b, 'busy_key': busy_key,
                'busy': g.conn_on(tb),
                'x': g.conn_on(tx), 'u': g.conn_on(tu), 'w': g.conn_on(tu)}

    def send(ctx):
        if x_exec:
            ctx['x'].raw(encode('MULTI') + encode('SET', ctx['a'], 'x') +
                         encode('SET', ctx['b'], 'x') + encode('EXEC'))
        else:
            ctx['x'].send('EVAL', TWO_KEY, 2, ctx['a'], ctx['b'], 'x')
        time.sleep(0.01)
        ctx['u'].send('EVAL', TWO_KEY, 2, ctx['a'], ctx['b'], 'u')
        time.sleep(0.005)
        ctx['w'].send('SET', ctx['b'], 'w')
        return [('x', ctx['x'], 4 if x_exec else 1), ('u', ctx['u'], 1), ('w', ctx['w'], 1)]

    def expect(ctx, replies):
        kind = 'exec-eval-set' if x_exec else 'eval-eval-set'
        serial_expect(kind, replies, [g.ctl.cmd('GET', ctx[k]) for k in ('a', 'b')])

    def witness(d):
        if not x_exec:
            if d.get('script_claim_first_starts', 0) != 2 or d.get('script_claim_first_commits', 0) != 2:
                return 'both EVAL claims must start and commit'
            if not d.get('atomic_txn_writer_waits', 0):
                return 'W did not encounter a claim'
            if not (d.get('atomic_txn_place_waits', 0) or d.get('script_onewave_wait_polls', 0)):
                return 'scripts did not contend for placement'
        if d.get('atomic_txn_writer_waits', 0) + d.get('atomic_txn_place_waits', 0) <= 0:
            return 'no unit or writer ever waited'
        return None

    return run_schedule(g, rep, label, setup, send, expect, witness)


def between_place(g, rep, lo, mid, first, second):
    """Run on an assertion-enabled image. Only W can advance WriterWaits."""
    require(first == second, 'same owner required')
    rows = g.keys('ow44-partial')
    k1, s1 = g.pick(rows, lambda s, o: o == first)
    k2, s2 = g.pick(rows, lambda s, o: o == second and s != s1)
    if s2 < s1:
        k1, k2 = k2, k1
    producer, writer = g.conn_on(mid), g.conn_on(lo)
    observer = g.conn_on(4)
    before = counters(observer)
    producer.send('EVAL', TWO_KEY + ' -- ow44-partial', 2, k1, k2, 'x')
    end = time.monotonic() + 3
    while time.monotonic() < end:
        d = delta(counters(observer), before)
        if d.get('script_onewave_place_invocations', 0) == 1 and not d.get('script_claim_first_commits'):
            break
    else:
        raise AssertionError(('partial placement never witnessed', d))
    writer.send('SET', k1, 'w')
    got = await_replies([('x', producer, 1), ('w', writer, 1)], time.monotonic() + HANG_S)
    d = delta(counters(observer), before)
    require(got == {'x': [b'x'], 'w': [b'OK']} and d.get('atomic_txn_writer_waits', 0) > 0
            and d.get('script_onewave_place_invocations', 0) >= 2
            and d.get('script_claim_first_commits') == 1, (got, d))
    require([g.ctl.cmd('GET', k) for k in (k1, k2)] == [b'w', b'x'], 'partial placement final')
    rep.ok('between-place', str(d))


def effective_settings(conn):
    reply = conn.cmd('CONFIG', 'GET', 'atomic')
    if not isinstance(reply, list) or len(reply) != 2:
        raise AssertionError('CONFIG GET atomic: %r' % (reply,))
    atomic = int(reply[1])
    actual = _lib.info(conn, 'SERVER')
    for field, expected in {'key_lb': '0', 'client_lb': '0', 'shards': '16',
                            'thread_mode': '1s', 'fused_threads': '8'}.items():
        require(actual.get(field) == expected, (field, actual.get(field)))
    for name, value in (('databases', b'1'), ('save', b'')):
        require(conn.cmd('CONFIG', 'GET', name) == [name.encode(), value], name)
    print('ow44 settings verified', {key: actual[key] for key in
          ('key_lb', 'client_lb', 'shards', 'thread_mode', 'fused_threads')}, flush=True)
    return atomic


def main():
    host, port = _lib.host_port()
    rep = _lib.Report('ONEWAVE11')
    g = Geometry(host, port)
    atomic = effective_settings(g.ctl)
    print('mode %s atomic %d owners %r roles %r' % (g.mode, atomic, g.topo.owners, g.topo.roles),
          flush=True)
    require(g.mode == '1s' and g.topo.roles == dict.fromkeys(range(8), 'fused')
            and len(g.topo.shard_owner) == 16, 'expected eight workers and 16 shards')
    baseline, extra = cases(g.exs(), atomic)
    extended = os.environ.get('OW44_ASSERTION_IMAGE') == '1'
    for kind, *lanes in baseline + (extra if extended else []):
        if kind.startswith('park-'):
            park_schedule(g, rep, kind[5:], lanes)
        elif kind == 'between-place':
            between_place(g, rep, *lanes)
        else:
            three_party(g, rep, *lanes, x_exec=kind == 'exec-eval-set')
    rep.finish()


if __name__ == '__main__':
    main()
