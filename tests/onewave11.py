#!/usr/bin/env python3
"""onewave11: liveness of one-wave claim placement (AUD-A A1, TomoKV 1.1).

Usage: onewave11.py HOST PORT

A server booted with --enable-debug-command yes --key-lb 0 --client-lb 0, either thread mode,
either atomic setting. Every schedule occupies one owner with a long single-key SORT, queues the
contenders behind it in a chosen producer-lane order (connections placed with DEBUG IO-THREAD,
keys with DEBUG SHARDS) and requires every reply within HANG_S seconds of the SORT's reply. A
missing reply is a deadlock: the row fails with the INFO counters that kept moving.

  park-set   C1 pipelines SET ga and MULTI; SET ex; SET eb; EXEC (eb on ga's shard); C2 sends the
             claim-first EVAL on {ga, ex}. With one-wave EXEC placement (fused 1.1) the EXEC claims
             ex in its first invocation; its other fragment parks at dispatch behind C1's own SET,
             which is refused by the script's started claim on ga; the script waits for ex.
  park-mset  The same with C1's first command MSET ga gb (a blind atomic group); atomic 1 only.
  three-party  X (fused: MULTI SET a SET b EXEC, split: claim-first EVAL) on {a,b}, younger EVAL U
             on {a,b}, plain SET b W, owner(b) busy, lanes U,W < X on owner(b). AUD-A's inbox-gate
             cycle; it does not close (a refused writer re-parks after one pass) and must complete.
  split-cap  split only: cap-2 or cap-1 GETs and a claim-first EVAL on two shards of one executor from
             one IO, SET of the first key from another IO: the producer cap falls between
             the two PLACE tasks. Must complete.

Each schedule also proves that its window opened (vacuous-validation rule): the SORT outlived the
sends, and the mechanism's counter moved (dispatch park, refused writer or capped drain)."""

import os
from pathlib import Path
import random
import re
import sys
import time

import _lib
import exec_dispatch
from _lib import Conn, encode

HANG_S = 10.0
SORT_N = 1000000
TWO_KEY = "redis.call('SET',KEYS[1],ARGV[1]) redis.call('SET',KEYS[2],ARGV[1]) return ARGV[1]"
FIELDS = ('atomic_txn_writer_waits', 'atomic_deferred_polls', 'atomic_deferred_tasks',
          'atomic_exec_order_holds', 'atomic_txn_place_waits', 'atomic_txn_wounds',
          'atomic_group_wounds', 'atomic_txn_dooms', 'atomic_group_dooms',
          'script_onewave_wounds', 'script_onewave_wait_polls', 'exec_onewave_invocations',
          'split_drains_bounded', 'script_claim_first_starts')


def split_drain_cap():
    # Study invocations export the same definition used to build the candidate.
    # Ordinary gate jobs derive the default from its single production definition.
    header = (Path(__file__).resolve().parents[1] / 'src/core/thread.h').read_text()
    default = re.search(r'^#define TOMO_SPLIT_DRAIN_CAP (\d+)$', header, re.M)
    assert default, 'missing production split drain cap'
    cap = int(os.environ.get('TOMO_SPLIT_DRAIN_CAP', default[1]))
    assert 32 <= cap <= 4096 and cap % 32 == 0, 'invalid study split drain cap'
    return cap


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
        self.big = {}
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
        """A big list on another shard of `owner`; SORT on it occupies the owner."""
        for (o, s), k in self.big.items():
            if o == owner and s not in avoid_shards:
                return k
        k, s = self.pick(rows, lambda s, o: o == owner and s not in avoid_shards)
        rnd = random.Random(11)
        for _ in range(0, SORT_N, 4000):
            self.ctl.must('RPUSH', k, *[rnd.randrange(10 ** 9) for _ in range(4000)])
        self.big[(owner, s)] = k
        return k

    def ios(self):
        return sorted(t for t, r in self.topo.roles.items() if r in ('io', 'fused'))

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
    ctx['busy'].send('SORT', ctx['busy_key'], 'LIMIT', '0', '1')
    time.sleep(0.03)
    waits = send(ctx)
    t_sent = time.monotonic() - t0
    try:
        sort_reply = await_replies([('sort', ctx['busy'], 1)], time.monotonic() + 30)
        t_sort = time.monotonic() - t0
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
    if t_sort <= t_sent:
        rep.bad(name, 'window did not open: SORT answered after %.3fs, sends took %.3fs' %
                (t_sort, t_sent))
        return False
    problem = expect(ctx, replies)
    if problem:
        rep.bad(name, 'wrong replies: %s (%r)' % (problem, replies))
        return False
    missing = witness(d)
    if missing:
        rep.bad(name, 'window did not open: %s (counters %r)' % (missing, d))
        return False
    rep.ok(name, 'sort %.3fs, all replies %.3fs later; %r' % (
        t_sort, time.monotonic() - t0 - t_sort, {k: d[k] for k in sorted(d)}))
    return True


def park_schedule(g, rep, variant, perm):
    """perm = (C2 io, C1 io, A1 owner, A2 owner); fused: all are workers; split: IOs and EXs."""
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
            # gb on a third owner when there is one (split has two executors: then another
            # shard of A2's owner); eb shares gb's shard, so E's fragment there meets G.
            try:
                gb, sgb = g.pick(rows, lambda s, o: o not in (wa1, wa2))
            except AssertionError:
                gb, sgb = g.pick(rows, lambda s, o: o != wa1 and s != sex)
            eb, _ = g.pick(rows, lambda s, o: s == sgb)
        busy_key = g.busy_key(rows, wa1, {sga})
        busy_io = wa1 if g.mode == '1s' else w2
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
        if replies['c1'][:4] != [b'OK', b'OK', b'QUEUED', b'QUEUED'] or \
                replies['c1'][4] != [b'OK', b'OK']:
            return 'C1 pipeline'
        if replies['c2'] != [b'u']:
            return 'C2 EVAL'
        final = [g.ctl.cmd('GET', ctx[k]) for k in ('ga', 'ex', 'eb')]
        if final[2] != b'e' or final[0] not in (b'g', b'u') or final[1] not in (b'e', b'u'):
            return 'final values %r' % (final,)
        return None

    def witness(d):
        if variant == 'mset' and not held_witness:
            return 'EXEC dispatched or replied while its blind MSET predecessor was held'
        if variant == 'set' and d.get('atomic_txn_writer_waits', 0) <= 0:
            return "C1's SET was never refused by the script's claim"
        return None

    if variant == 'mset':
        exec_dispatch.control(g.host, g.port)
    return run_schedule(g, rep, label, setup, send, expect, witness)


def three_party(g, rep, tu, tx, ta, tb):
    x_exec = g.mode == '1s'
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
                'busy': g.conn_on(tb if g.mode == '1s' else tu),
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
        want_x = [b'OK', b'QUEUED', b'QUEUED', [b'OK', b'OK']] if x_exec else [b'x']
        if replies['x'] != want_x or replies['u'] != [b'u'] or replies['w'] != [b'OK']:
            return 'replies'
        a, b = g.ctl.cmd('GET', ctx['a']), g.ctl.cmd('GET', ctx['b'])
        if a not in (b'x', b'u') or b not in (b'x', b'u', b'w'):
            return 'final values %r' % ((a, b),)
        return None

    def witness(d):
        if d.get('atomic_txn_writer_waits', 0) + d.get('atomic_txn_place_waits', 0) <= 0:
            return 'no unit or writer ever waited'
        return None

    return run_schedule(g, rep, label, setup, send, expect, witness)


def split_cap(g, rep, io_s, io_w, t):
    hits = 0
    cap = split_drain_cap()
    for filler in (cap - 2, cap - 1):
        label = 'split-cap filler %d S@%d W@%d T=%d' % (filler, io_s, io_w, t)
        state = {}

        def setup():
            rows = g.keys('ow11c-%d-%d' % (filler, t))
            k1, s1 = g.pick(rows, lambda s, o: o == t)
            k2, s2 = g.pick(rows, lambda s, o: o == t and s != s1)
            busy_key = g.busy_key(rows, t, {s1, s2})
            fill = [k for k, s, o in rows if o == t and s not in (s1, s2) and k not in g.used]
            fill = fill[:filler]
            assert len(fill) == filler, 'not enough filler keys to straddle the cap'
            g.ctl.must('MSET', k1, '0', k2, '0')
            # A connection's finite ROB cannot publish an arbitrarily large cap.
            # Use <=32 commands per filler connection, all on the SAME producer.
            fills = [(g.conn_on(io_s), fill[i:i + 32]) for i in range(0, filler, 32)]
            return {'k1': k1, 'k2': k2, 'fill': fill, 'busy_key': busy_key,
                    'busy': g.conn_on(io_s), 'fillers': fills, 's': g.conn_on(io_s),
                    'w': g.conn_on(io_w)}

        def send(ctx):
            for conn, keys in ctx['fillers']:
                conn.raw(b''.join(encode('GET', k) for k in keys))
            time.sleep(0.01)
            ctx['s'].send('EVAL', TWO_KEY, 2, ctx['k1'], ctx['k2'], 's')
            time.sleep(0.01)
            ctx['w'].send('SET', ctx['k1'], 'w')
            return [('filler%d' % i, conn, len(keys))
                    for i, (conn, keys) in enumerate(ctx['fillers'])] + [
                        ('s', ctx['s'], 1), ('w', ctx['w'], 1)]

        def expect(ctx, replies):
            if replies['s'] != [b's'] or replies['w'] != [b'OK']:
                return 'replies'
            return None

        def witness(d):
            state['d'] = d
            if d.get('split_drains_bounded', 0) <= 0:
                return 'no capped drain'
            return None

        if not run_schedule(g, rep, label, setup, send, expect, witness):
            return False
        if state['d'].get('atomic_txn_writer_waits', 0) > 0:
            hits += 1
    # The writer must have met a placed-but-undecided script at least once across the two
    # fillers; otherwise the cap never fell between the PLACE tasks and the row proved nothing.
    return rep.check('split-cap: writer met a half-placed script', hits > 0, 'hits %d' % hits)


def main():
    host, port = _lib.host_port()
    rep = _lib.Report('ONEWAVE11')
    g = Geometry(host, port)
    reply = g.ctl.cmd('CONFIG', 'GET', 'atomic')
    if not isinstance(reply, list) or len(reply) != 2:
        raise AssertionError('CONFIG GET atomic: %r' % (reply,))
    atomic = int(reply[1])
    print('mode %s atomic %d owners %r roles %r' % (g.mode, atomic, g.topo.owners, g.topo.roles),
          flush=True)
    if g.mode == '1s':
        workers = g.exs()
        if len(workers) < 3:
            _lib.skip_all('fused schedules need three workers, this boot has %r' % workers)
        lo, mid, hi = workers[0], workers[1], workers[-1]
        # C2 < C1 on owner(ga)'s inbox, neither on that owner; ex on C2's worker or on C1's.
        for perm in ((lo, mid, hi, lo), (lo, mid, hi, mid)):
            park_schedule(g, rep, 'set', perm)
            if atomic:
                park_schedule(g, rep, 'mset', perm)
        three_party(g, rep, lo, mid, lo, hi)
        three_party(g, rep, lo, mid, mid, hi)
    else:
        ios, exs = g.ios(), g.exs()
        if len(ios) < 2 or len(exs) < 2:
            _lib.skip_all('split schedules need two IO threads and two executors: %r %r' %
                          (ios, exs))
        park_schedule(g, rep, 'set', (ios[0], ios[1], exs[0], exs[1]))
        if atomic:
            park_schedule(g, rep, 'mset', (ios[0], ios[1], exs[0], exs[1]))
        three_party(g, rep, ios[0], ios[1], exs[0], exs[1])
        three_party(g, rep, ios[0], ios[1], exs[1], exs[0])
        split_cap(g, rep, ios[0], ios[1], exs[0])
    rep.finish()


if __name__ == '__main__':
    main()
