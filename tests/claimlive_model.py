#!/usr/bin/env python3
"""W12 claim-liveness model, revision 2 (TomoKV v1.3, wave 0).

Finite, explicit-state model of c1's (rel13int f0d4c16f28) claim protocol and owner scheduling, written
next to the strict engine's model (tools/strictorder3_model.py) and in its manner: no server imports,
sockets or measurements; every order of enabled transitions is explored modulo equality of the full
model state; a state limit is an INCOMPLETE run, never a proof. Card W12 of V13-WORKPACKAGES rev 2.

Engines (--engines): default; strict (the IOP write gate G and R6 for NB writes, strict_poll.inc
1-38 and 425-450; scripts always claim-first; an EXEC with read claims starts at placement,
multi.inc:2783-2793; EXEC and multi-key work are barriers that G never gates).

Drivers (--drivers), each run fused or split as the row says:
  any        every owner may take the head of any open lane, serve any internal queue at any time;
             IO and owners interleave freely. Contains every order below.
  anyfree    as any, and connections send in any order (every age order among the parties).
  c1         c1's pass: multi_retries_, atomic_deferred_ (oldest per connection), xshard_retries_
             (one), ordered_deferred_ while no retry, then the inbox when both are empty
             (core/ex_loop.h:540-551, 563-585). Fused: one batch of every present task in producer
             order from 0 (fused_drain_budget.h: fresh scans start at 0); a refusal moves the batch
             suffix to ordered_deferred_. Split: per producer from 0, a prefix of any length (the
             128-task cap may fall anywhere, onewave11.py:303-354).
  v13:S      the round of DESIGN 2.2 (rev 2): internal queues in c1 order; freeze the notified
             tails; gather FIFO heads across the frozen prefixes in ascending order from lane S; a
             long head runs alone; a refusal closes the inbox and moves the gathered suffix to
             ordered deferral; after any unit a cut may leave that lane's uncollected suffix, then
             the later frozen prefixes resume; arrivals wait for the next round. S = 0 is the
             design; S > 0 are the rotated starts the first W12 report allowed.
  v13r:S     v13:S with --reorder 1 (U4): a long holdable read met as a head while other work
             waits moves to the held lane, served after the frozen prefixes; a later task of the
             same connection that overlaps it (or any EXEC/multi-key task) first forces it.
  Nested progress passes (service_multi_chain after a transaction task) are modelled as polls of
  multi_retries_ allowed at any unit boundary in every driver.

Protocol variants (--variants): c1 and seeded defects used as negative controls:
  onewave-exec  fused EXEC places in its first invocation (1.1, TOMO_EXECONEWAVE_FUSED_ONEWAVE)
  noreapark     a refused plain writer is not re-parked: it stays in xshard_retries_
  nowound       an older placer waits for a younger Placing holder instead of wounding it
  brokenage     the writer FIFO compares the wrong way (waits for EXEC waiters younger than its
                stamp): a broken age order
  nof2          an optimistic script's APPLY waits for a claim instead of cancelling (F2)
  nobarrier     two-hop scatters (scripts, atomic-0 MSETNX) are not dispatch barriers

Parties: plain SET (NB write in strict); a long read (the onewave11 SORT, holdable under reorder);
blind MSET group (atomic 1); EXEC with write claims, read claims and WATCHed keys; WATCH; claim-first
EVAL; optimistic EVAL (default engine: a commit bracket open across its Validate and Apply waves,
F2 cancel and escalation to claims, scatter_engine.inc:5440-5617, multi.inc:6385-6435); MSETNX with
atomic 1 (a claim group: arrival barrier, placement, probe, install, scatter_engine.inc:4370-4440,
txn_group.inc:120-260); an atomic-0 two-hop command (a dispatch barrier, io_loop.h:5104-5120, with a
probe wave and an install wave through the writer FIFO gate). The safe watermark M advances only
when no commit bracket is open (server.h:3370-3480); a claimed reader waits for decided records
above M of another connection (txn_group.inc:269-310, multi.inc:2064-2112).

Checks per run (schedule, engine, driver, variant), over every reachable state:
  D  no deadlock (a state that is not final with no transition that changes it);
  L  no stuck state: the final state is reachable from every reachable state;
  F  no fair nonterminal cycle under strong fairness per action (an action enabled infinitely often
     is taken infinitely often): no strongly connected set of states closed under its own
     enabled actions;
  C  no cycle in the wait-for graph of waiting parties;
  Y  every wait between waiting parties descends the rank (docs/design/key-claims.md);
  V  conflict and wait are reachable (not vacuous);
  O  analogues of the nine atomic_txn_order_violations sites stay at zero (docs/design/key-claims.md);
  M  self-checks of the model.
"""
from __future__ import annotations

import argparse
import collections
import concurrent.futures
import hashlib
import json
import os
import sys
import time

SET, LONG, MSET, EXEC, WATCH, EVAL, OEVAL, TOB, N2 = (
    'SET', 'LONG', 'MSET', 'EXEC', 'WATCH', 'EVAL', 'OEVAL', 'MSETNX', 'TWOHOP')
IDLE, ACTIVE, DONE = 0, 1, 2
PLACING, EXECUTING, WOUNDED, DECIDED = 'P', 'X', 'W', 'D'
CLEAR, COMPLETING, CROSSING = 0, 1, 2
INF = 1 << 60
UNIT = (EXEC, EVAL, TOB)          # parties that place claims (an escalated OEVAL acts as EVAL)
BARRIER = (EVAL, OEVAL, N2)       # two-hop scatters: ROB head, younger frames wait (io_loop.h:5117)

# ---------------------------------------------------------------------------------------------
# Static description
# ---------------------------------------------------------------------------------------------


class Cmd:
    def __init__(self, pid, conn, idx, kind, spec, kid, key_shard, label):
        self.pid, self.conn, self.idx, self.kind, self.label = pid, conn, idx, kind, label
        self.w = tuple(kid[k] for k in spec.get('w', ()))
        self.r = tuple(kid[k] for k in spec.get('r', ()))
        self.watch = tuple(kid[k] for k in spec.get('watch', ()))
        self.keys = tuple(dict.fromkeys(self.w + self.r + self.watch))
        sh = []
        for k in self.keys:
            if key_shard[k] not in sh:
                sh.append(key_shard[k])
        self.shards = tuple(sh)
        self.mask = 0
        for s in sh:
            self.mask |= 1 << s
        self.claims_at = {s: tuple((k, 'W') for k in self.w if key_shard[k] == s) +
                          tuple((k, 'R') for k in self.r if key_shard[k] == s and k not in self.w)
                          for s in sh}
        self.watch_at = {s: tuple(k for k in self.watch if key_shard[k] == s) for s in sh}
        self.keys_at = {s: tuple(k for k in self.keys if key_shard[k] == s) for s in sh}
        self.w_at = {s: tuple(k for k in self.w if key_shard[k] == s) for s in sh}
        self.coord = key_shard[self.keys[0]]


class Sched:
    def __init__(self, name, mode, nowners, nproducers, shards, conns, busy, source, family,
                 longpos='-', notes=''):
        self.name, self.mode, self.source, self.family, self.longpos, self.notes = (
            name, mode, source, family, longpos, notes)
        self.nowners, self.nproducers, self.busy = nowners, nproducers, busy
        self.shard_names = list(shards)
        self.shard_owner = tuple(shards[s][0] for s in self.shard_names)
        self.key_names, self.key_shard = [], []
        for si, s in enumerate(self.shard_names):
            for k in shards[s][1]:
                self.key_names.append(k)
                self.key_shard.append(si)
        kid = {k: i for i, k in enumerate(self.key_names)}
        self.conn_names, self.conn_io, self.cmds, self.conn_cmds = [], [], [], []
        for ci, (cname, io, cmds) in enumerate(conns):
            self.conn_names.append(cname)
            self.conn_io.append(io)
            pids = []
            for i, (kind, spec) in enumerate(cmds):
                pid = len(self.cmds)
                desc = ','.join(spec.get('w', ())) + (
                    ' r:' + ','.join(spec['r']) if spec.get('r') else '') + (
                    ' watch:' + ','.join(spec['watch']) if spec.get('watch') else '')
                self.cmds.append(Cmd(pid, ci, i, kind, spec, kid, self.key_shard,
                                     '%s:%s{%s}' % (cname, kind, desc)))
                pids.append(pid)
            self.conn_cmds.append(tuple(pids))

    def describe(self):
        return {'name': self.name, 'mode': self.mode, 'source': self.source, 'family': self.family,
                'long_head_lane': self.longpos, 'owners': self.nowners,
                'producers': self.nproducers, 'long_command_owner': self.busy,
                'shards': {s: {'owner': self.shard_owner[i],
                               'keys': [self.key_names[k] for k in range(len(self.key_names))
                                        if self.key_shard[k] == i]}
                           for i, s in enumerate(self.shard_names)},
                'connections': [{'name': n, 'io': self.conn_io[c],
                                 'commands': [self.cmds[p].label for p in self.conn_cmds[c]]}
                                for c, n in enumerate(self.conn_names)],
                'notes': self.notes}


def W(*keys):
    return {'w': list(keys)}


def build_rows():
    """onewave11 geometries (tests/onewave11.py:357-390), REVIEW S-1's fused gate row, and the rows for
    the cases the first report did not cover. Each row comes with the long head on the highest, the
    middle and a contender lane: the long command is a separate connection sent first, on the busy
    owner, whose producer lane is that position. Fused: workers lo 0, mid 1, hi 2. Split: IO
    threads 0 and 1 for the contenders and 2 for the extra position, executors 0 and 1."""
    rows = []

    def add(name, mode, shards, conns, busy, family, source, positions, notes=''):
        nown = 3 if mode == 'fused' else 2
        nprod = 3
        for posname, io in positions:
            sh = dict(shards)
            sh['s_long'] = (busy, ['big'])
            cs = [('L', io, [(LONG, {'r': ['big']})])] + conns
            rows.append(Sched('%s-%s-long@%s' % (name, mode, posname), mode, nown, nprod, sh, cs,
                              busy, source, family, posname, notes))

    fused_pos = (('hi', 2), ('mid', 1), ('lo', 0))
    split_pos = (('io2', 2), ('io1', 1), ('io0', 0))
    lo, mid, hi = 0, 1, 2
    # --- onewave11 rows ---
    for perm in ((lo, mid, hi, lo), (lo, mid, hi, mid)):
        w2, w1, wa1, wa2 = perm
        add('park-set-A2=%d' % wa2, 'fused', {'s_ga': (wa1, ['ga', 'eb']), 's_ex': (wa2, ['ex'])},
            [('C1', w1, [(SET, W('ga')), (EXEC, W('ex', 'eb'))]),
             ('C2', w2, [(EVAL, W('ga', 'ex'))])], wa1, 'onewave11', 'onewave11.py:374', fused_pos)
        others = [o for o in range(3) if o not in (wa1, wa2)]
        add('park-mset-A2=%d' % wa2, 'fused',
            {'s_ga': (wa1, ['ga']), 's_ex': (wa2, ['ex']), 's_gb': (others[0], ['gb', 'eb'])},
            [('C1', w1, [(MSET, W('ga', 'gb')), (EXEC, W('ex', 'eb'))]),
             ('C2', w2, [(EVAL, W('ga', 'ex'))])], wa1, 'onewave11',
            'onewave11.py:376 (atomic 1)', fused_pos)
    for ta in (lo, mid):
        add('three-party-a=%d' % ta, 'fused', {'s_a': (ta, ['a']), 's_b': (hi, ['b'])},
            [('X', mid, [(EXEC, W('a', 'b'))]), ('U', lo, [(EVAL, W('a', 'b'))]),
             ('W', lo, [(SET, W('b'))])], hi, 'onewave11', 'onewave11.py:377-378', fused_pos)
    add('cap', 'fused', {'s1': (hi, ['k1']), 's2': (hi, ['k2'])},
        [('S', lo, [(EVAL, W('k1', 'k2'))]), ('W', mid, [(SET, W('k1'))])], hi, 'onewave11',
        'REVIEW S-1: PLACE separated by the gate, fused', fused_pos)
    i0, i1, e0, e1 = 0, 1, 0, 1
    add('park-set', 'split', {'s_ga': (e0, ['ga', 'eb']), 's_ex': (e1, ['ex'])},
        [('C1', i1, [(SET, W('ga')), (EXEC, W('ex', 'eb'))]), ('C2', i0, [(EVAL, W('ga', 'ex'))])],
        e0, 'onewave11', 'onewave11.py:384', split_pos)
    add('park-mset', 'split',
        {'s_ga': (e0, ['ga']), 's_ex': (e1, ['ex']), 's_gb': (e1, ['gb', 'eb'])},
        [('C1', i1, [(MSET, W('ga', 'gb')), (EXEC, W('ex', 'eb'))]),
         ('C2', i0, [(EVAL, W('ga', 'ex'))])], e0, 'onewave11', 'onewave11.py:386 (atomic 1)',
        split_pos)
    for ta, tb in ((e0, e1), (e1, e0)):
        add('three-party-a=%d' % ta, 'split', {'s_a': (ta, ['a']), 's_b': (tb, ['b'])},
            [('X', i1, [(EVAL, W('a', 'b'))]), ('U', i0, [(EVAL, W('a', 'b'))]),
             ('W', i0, [(SET, W('b'))])], tb, 'onewave11', 'onewave11.py:387-388', split_pos)
    add('cap', 'split', {'s1': (e0, ['k1']), 's2': (e0, ['k2'])},
        [('S', i0, [(EVAL, W('k1', 'k2'))]), ('W', i1, [(SET, W('k1'))])], e0, 'onewave11',
        'onewave11.py:389 split_cap', split_pos)
    # --- cases the first report did not cover ---
    for mode, pos, a1, a2, ioa, iob in (('fused', fused_pos, hi, lo, mid, lo),
                                        ('split', split_pos, e0, e1, i1, i0)):
        add('watch', mode, {'s_ga': (a1, ['ga', 'eb']), 's_ex': (a2, ['ex'])},
            [('C1', ioa, [(WATCH, {'watch': ['ex']}), (EXEC, {'w': ['ga', 'eb'], 'watch': ['ex']})]),
             ('C2', iob, [(EVAL, W('ga', 'ex'))]),
             ('C3', iob, [(SET, W('ex'))])], a1, 'feature',
            'WATCH: validation reservation (multi.inc:6072-6107), watch_add waits', pos)
        add('watch-exec', mode, {'s_ga': (a1, ['ga']), 's_ex': (a2, ['ex'])},
            [('C1', ioa, [(WATCH, {'watch': ['ex']}), (EXEC, {'w': ['ga'], 'watch': ['ex']})]),
             ('C2', iob, [(EXEC, W('ga', 'ex'))])], a1, 'feature',
            'WATCH validation reservation beside an executing EXEC (multi.inc:6072-6107, 6172-6178)',
            pos)
        add('read-claim', mode, {'s_a': (a2, ['a']), 's_b': (a1, ['b'])},
            [('X', ioa, [(EXEC, {'w': ['b'], 'r': ['a']})]), ('U', iob, [(EVAL, W('a', 'b'))]),
             ('W', iob, [(SET, W('a'))])], a1, 'feature',
            'read claims (TxnClaimMode::Read, txn_key_queue.inc:178-203)', pos)
        add('msetnx-exec', mode,
            {'s_ga': (a1, ['ga']), 's_gb': (a2, ['gb']), 's_ex': (a2, ['ex'])},
            [('C1', ioa, [(TOB, W('ga', 'gb')), (EXEC, W('ga', 'ex'))]),
             ('C2', iob, [(EVAL, W('ga', 'ex'))]), ('C3', iob, [(SET, W('gb'))])], a1, 'feature',
            'MSETNX atomic 1 (claim group, not a barrier) pipelined before EXEC', pos)
        add('twohop-exec', mode, {'s_ga': (a1, ['ga']), 's_ex': (a2, ['ex', 'eb'])},
            [('C1', ioa, [(N2, W('ga', 'ex')), (EXEC, W('ex', 'eb'))]),
             ('C2', iob, [(EVAL, W('ga', 'ex'))])], a1, 'feature',
            'atomic-0 two-hop write (a barrier) pipelined before EXEC', pos)
        add('watermark', mode, {'s_k': (a1, ['k']), 's_k2': (a2, ['k2'])},
            [('O', ioa, [(OEVAL, W('k2'))]), ('D', iob, [(SET, W('k'))]),
             ('X', iob, [(EVAL, W('k', 'k2'))])], a1, 'feature',
            'safe watermark: an optimistic script holds a bracket across waves; a claimed '
            'reader waits for M (txn_group.inc:296-306)', pos)
        add('nb-chain', mode, {'s_ga': (a1, ['ga', 'eb']), 's_ex': (a2, ['ex'])},
            [('C1', ioa, [(SET, W('ga')), (SET, W('ex')), (EXEC, W('ex', 'eb'))]),
             ('C2', iob, [(EVAL, W('ga', 'ex'))])], a1, 'feature',
            'strict NB write chain (G, R6) before EXEC', pos)
    return rows


VARIANTS = {
    'c1': 'c1 = rel13int f0d4c16f28 as described in the docstring',
    'onewave-exec': 'CONTROL: fused EXEC places in its first invocation (1.1)',
    'noreapark': 'CONTROL: a refused plain writer stays in xshard_retries_ (1.1 negctl.patch)',
    'nowound': 'CONTROL: an older placer waits for a younger Placing holder',
    'brokenage': 'CONTROL: the writer FIFO waits for EXEC waiters younger than its stamp',
    'nof2': 'CONTROL: an optimistic APPLY waits for a claim instead of cancelling (no F2)',
    'nobarrier': 'CONTROL: two-hop scatters are not dispatch barriers',
}

# ---------------------------------------------------------------------------------------------
# State: (clock, tick, M, brackets, nxt, parties, lanes, xr, ad, mr, od, held, busy, drv, kq)
#   party: dict frozen as a sorted item tuple; task: (kind, pid, shard)
#   kq[k] = (held (pid, mode, ek), waiters (pid, mode), marks (stamp, pid), cands (pid, kind),
#            records (ticket, conn), watchers (wpid, dirty))
# ---------------------------------------------------------------------------------------------
CLOCK, TICK, MW, BR, NXT, PAR, LANES, XR, AD, MR, OD, HELD, BUSY, DRV, KQ = range(15)


def freeze_party(d):
    return tuple(sorted(d.items()))


class Work:
    __slots__ = ('clock', 'tick', 'M', 'br', 'nxt', 'par', 'lanes', 'xr', 'ad', 'mr', 'od',
                 'held', 'busy', 'drv', 'kq', 'ev', 'why')

    @staticmethod
    def thaw(st):
        w = Work()
        (w.clock, w.tick, w.M, br, nxt, par, lanes, xr, ad, mr, od, held, busy, drv, kq) = st
        w.br = list(br)
        w.nxt = list(nxt)
        w.par = [dict(p) for p in par]
        w.lanes = [[list(l) for l in lo] for lo in lanes]
        w.xr = [list(x) for x in xr]
        w.ad = [list(x) for x in ad]
        w.mr = [list(x) for x in mr]
        w.od = [list(x) for x in od]
        w.held = [list(x) for x in held]
        w.busy = list(busy)
        w.drv = list(drv)
        w.kq = [[list(f) for f in q] for q in kq]
        w.ev = []
        w.why = []
        return w

    def freeze(self):
        return (self.clock, self.tick, self.M, tuple(sorted(self.br)), tuple(self.nxt),
                tuple(freeze_party(p) for p in self.par),
                tuple(tuple(tuple(l) for l in lo) for lo in self.lanes),
                tuple(tuple(x) for x in self.xr), tuple(tuple(sorted(x)) for x in self.ad),
                tuple(tuple(sorted(x)) for x in self.mr), tuple(tuple(x) for x in self.od),
                tuple(tuple(x) for x in self.held), tuple(self.busy), tuple(self.drv),
                tuple((tuple(sorted(h)), tuple(wt), tuple(sorted(mk)), tuple(sorted(c)),
                       tuple(sorted(r)), tuple(sorted(wa))) for (h, wt, mk, c, r, wa) in self.kq))


def new_party(cmd):
    d = {'st': IDLE, 'adm': 0}
    if cmd.kind == SET:
        d.update(hz=0, stamp=0, prev=-1)
    elif cmd.kind == LONG:
        d.update(run=0, held=0)
    elif cmd.kind == MSET:
        d.update(inst=0)
    elif cmd.kind == WATCH:
        d.update(reg=0)
    elif cmd.kind == N2:
        d.update(wave='', left=0, stamps=())
    if cmd.kind in (EXEC, EVAL, OEVAL, TOB):
        d.update(age=0, att=0, ph=PLACING, plc=0, retry=0)
    if cmd.kind == EXEC:
        d.update(arr=0, strt=0, done=0, live=0, fail=0)
    if cmd.kind in (EVAL, OEVAL):
        d.update(wave='', left=0)
    if cmd.kind == OEVAL:
        d.update(mode='opt', ticket=0, conf=0)
    if cmd.kind == TOB:
        d.update(arr=0, sdone=0, live=0)
    return d


def bit(s):
    return 1 << s


class Model:
    def __init__(self, S, engine, driver, variant):
        self.S, self.engine, self.driver, self.variant = S, engine, driver, variant
        self.strict = engine == 'strict'
        parts = driver.split(':')
        self.dkind = parts[0]
        self.start = int(parts[1]) if len(parts) > 1 else 0
        self.rot = [(self.start + i) % S.nproducers for i in range(S.nproducers)]
        self.arrival = variant != 'onewave-exec' or S.mode == 'split'
        self.repark = variant != 'noreapark'
        self.wound_on = variant != 'nowound'
        self.brokenage = variant == 'brokenage'
        self.f2 = variant != 'nof2'
        self.barrier = variant != 'nobarrier'
        # a writing script is always claim-first in strict (scatter_engine.inc:2601-2606)
        self.kind = [EVAL if (c.kind == OEVAL and self.strict) else c.kind for c in S.cmds]
        self.watch_of = {}
        for c in S.cmds:
            if c.kind == EXEC and c.watch:
                ws = [q for q in S.conn_cmds[c.conn] if S.cmds[q].kind == WATCH and
                      S.cmds[q].idx < c.idx]
                self.watch_of[c.pid] = ws[-1] if ws else -1

    # ---------------- helpers ----------------
    def is_unit(self, w, pid):
        k = self.kind[pid]
        if k == OEVAL:
            return w.par[pid]['mode'] == 'claim'
        return k in UNIT

    def age(self, w, pid):
        p = w.par[pid]
        if self.kind[pid] in (EXEC, EVAL, OEVAL, TOB):
            return p['age']
        if self.kind[pid] == SET:
            return p['stamp'] or None
        return None

    def started_at(self, w, h, s):
        p = w.par[h]
        if self.kind[h] == EXEC:
            return bool(p['strt'] & bit(s))
        return bool(p['plc'] & bit(s))

    def kill_unit(self, w, pid):
        for q in w.kq:
            q[0][:] = [e for e in q[0] if e[0] != pid]
            q[1][:] = [e for e in q[1] if e[0] != pid]
            q[3][:] = [e for e in q[3] if not (e[0] == pid and e[1] == 'X')]

    def wound(self, w, h):
        p = w.par[h]
        if p['ph'] != PLACING:
            return False
        p['ph'] = WOUNDED
        self.kill_unit(w, h)
        w.ev.append('wound')
        return True

    def self_wound(self, w, pid, what):
        p = w.par[pid]
        if p['ph'] == EXECUTING:
            w.ev.append('OV:cancel-executing')
        if p['ph'] == PLACING:
            p['ph'] = WOUNDED
            self.kill_unit(w, pid)
            w.ev.append(what)

    def add_waiter(self, w, k, pid, mode):
        q = w.kq[k][1]
        if any(e[0] == pid for e in q):
            return
        a = w.par[pid]['age']
        i = 0
        while i < len(q) and (w.par[q[i][0]]['age'], q[i][0]) < (a, pid):
            i += 1
        q.insert(i, (pid, mode))

    def blind_scan(self, w, pid, s):
        res = CLEAR
        for k, _ in self.S.cmds[pid].claims_at[s]:
            for g, ck in w.kq[k][3]:
                if g == pid or ck != 'G':
                    continue
                if w.par[g]['inst'] != self.S.cmds[g].mask:
                    res = CROSSING
                elif res == CLEAR:
                    res = COMPLETING
        if res != CLEAR:
            for k, _ in self.S.cmds[pid].claims_at[s]:
                w.why += [('blind-scan', g) for g, ck in w.kq[k][3] if ck == 'G' and g != pid]
        return res

    def place_unit(self, w, pid, s):
        """Shard::watch_place_unit (txn_key_queue.inc:118-290)."""
        own = w.par[pid]['age']
        ready = True
        claims = self.S.cmds[pid].claims_at[s]
        for k, mode in claims:
            held, waiters, marks = w.kq[k][0], w.kq[k][1], w.kq[k][2]
            if marks:
                stamp, wp = min(marks)
                if own > stamp:
                    ready = False
                    w.why.append(('place:older-writer-mark', wp))
            for x, xm in waiters:
                if x == pid or (mode == 'R' and xm == 'R'):
                    continue
                if w.par[x]['age'] < own:
                    ready = False
                    w.why.append(('place:older-waiter', x))
                break
            for h, hm, ek in list(held):
                if h == pid or (mode == 'R' and hm == 'R'):
                    continue
                ph = w.par[h]['ph']
                if ph == EXECUTING or w.par[h]['age'] < own:
                    ready = False
                    w.why.append(('place:holder-executing' if ph == EXECUTING
                                  else 'place:older-holder', h))
                elif self.wound_on:
                    self.wound(w, h)
                else:
                    ready = False
                    w.why.append(('place:younger-holder-no-wound', h))
        if ready:
            for k, mode in claims:
                if not any(e[0] == pid for e in w.kq[k][0]):
                    w.kq[k][0].append((pid, mode, 1))
                w.kq[k][1][:] = [e for e in w.kq[k][1] if e[0] != pid]
        else:
            for k, mode in claims:
                self.add_waiter(w, k, pid, mode)
            w.ev.append('place-wait')
        return ready

    def own_stamp(self, w, pid, k):
        for st, wp in w.kq[k][2]:
            if wp == pid:
                return st
        return INF

    def writer_refusers(self, w, pid, k):
        """txn_fifo_plain_gate -> watch_key_ready_impl<true> (txn_fifo.inc, multi.inc:6110-6154)."""
        S = self.S
        held, waiters = w.kq[k][0], w.kq[k][1]
        s = S.key_shard[k]
        stamp = self.own_stamp(w, pid, k)
        out = []
        for x, xm in waiters:
            if self.kind[x] == EXEC:
                a = w.par[x]['age']
                if (a >= stamp if self.brokenage else a <= stamp):
                    out.append(('writer:exec-waiter-fifo', x))
                break
        for h, hm, ek in held:
            if h == pid:
                continue
            if ek != 1:
                out.append(('writer:validation-reservation', h))
            elif self.started_at(w, h, s):
                out.append(('writer:started-claim', h))
        return out

    def group_refusers(self, w, pid, s, keys=None):
        """watch_group_write_ready, all units (multi.inc:6164-6166)."""
        out = []
        for k in (keys if keys is not None else self.S.cmds[pid].keys_at[s]):
            out += [('group:claim-on-key', h) for h, hm, ek in w.kq[k][0] if h != pid]
        return out

    def writer_check(self, w, k, stamp):
        """Invariant I (multi.inc:5890-5917): a started claim or placing validator younger than the
        writer's stamp is an order violation."""
        for h, hm, ek in w.kq[k][0]:
            if self.kind[h] in (EXEC, EVAL, OEVAL, TOB) and w.par[h]['age'] > stamp and \
                    (ek == 1 or w.par[h]['ph'] == PLACING):
                w.ev.append('OV:writer-check')

    def mark(self, w, k, stamp, pid):
        if not any(wp == pid for _, wp in w.kq[k][2]):
            w.kq[k][2].append((stamp, pid))

    def unmark(self, w, k, pid):
        w.kq[k][2][:] = [m for m in w.kq[k][2] if m[1] != pid]

    def own_undecided_key(self, w, pid, k):
        c = self.S.cmds[pid].conn
        return [g for g, ck in w.kq[k][3] if g != pid and self.S.cmds[g].conn == c]

    def own_undecided_shard(self, w, pid, s):
        S = self.S
        out = []
        for k in range(len(S.key_names)):
            if S.key_shard[k] == s:
                out += self.own_undecided_key(w, pid, k)
        return out

    def bracket_holders(self, w):
        return [q for q in range(len(w.par)) if self.kind[q] == OEVAL and
                w.par[q]['mode'] == 'opt' and w.par[q]['ticket'] in w.br]

    def advance_m(self, w):
        if self.strict:
            w.M = min(w.br) - 1 if w.br else w.tick
        elif not w.br:
            w.M = w.tick
        for q in w.kq:
            q[4][:] = [r for r in q[4] if r[0] > w.M]

    def commit_keys(self, w, pid, keys, ticket=None):
        """A decision: its ticket and, while another bracket holds M back, a record above M; a WATCH
        or an optimistic read of the key is now dirty (server.h:3370-3480)."""
        if ticket is None:
            w.tick += 1
            ticket = w.tick
        conn = self.S.cmds[pid].conn
        for k in keys:
            w.kq[k][4].append((ticket, conn))
            w.kq[k][5][:] = [(x, 1 if x != pid else d) for x, d in w.kq[k][5]]
        self.advance_m(w)

    def touch(self, w, pid, keys, m_wait):
        """txn_group_touch / multi_touch_key: a foreign undecided candidate is an order violation
        and a wait; an optimistic script's candidate is cancelled; a decided record above M of
        another connection is a wait for M."""
        ok = True
        conn = self.S.cmds[pid].conn
        for k in keys:
            for g, ck in list(w.kq[k][3]):
                if g == pid:
                    continue
                if ck == 'O':
                    self.cancel_oeval(w, g)
                    continue
                w.ev.append('OV:touch-undecided-foreign')
                w.why.append(('touch:undecided-foreign', g))
                ok = False
            if m_wait and any(t > w.M and c != conn for t, c in w.kq[k][4]):
                ok = False
                w.ev.append('touch:watermark-wait')
                w.why += [('touch:watermark', b) for b in self.bracket_holders(w)] or \
                    [('touch:watermark', None)]
        return ok

    def cancel_oeval(self, w, g):
        p = w.par[g]
        if p['mode'] == 'opt' and not p['conf']:
            p['conf'] = 1
            w.ev.append('O:cancelled-by-touch')
        for q in w.kq:
            q[3][:] = [e for e in q[3] if not (e[0] == g and e[1] == 'O')]

    def publish(self, w, pid):
        p = w.par[pid]
        if p['ticket'] in w.br:
            w.br.remove(p['ticket'])
        p['ticket'] = 0
        self.advance_m(w)

    def task_keys_at(self, task, sid):
        kind, pid, ts = task
        if kind in ('E', 'K'):
            return 'all' if ts == sid else None
        ks = self.S.cmds[pid].keys_at.get(sid)
        return set(ks) if ks else None

    def parked_preds(self, w, o, task):
        """has_parked_predecessor (ex_loop.h:3376-3401, xshard_tasks_share_key
        atomics_glue.inc:1153-1167); in strict also R6 (strict_held_predecessor)."""
        S = self.S
        kind, pid, s = task
        c, i = S.cmds[pid].conn, S.cmds[pid].idx
        out = []
        for t2 in w.ad[o] + w.xr[o]:
            p2 = t2[1]
            if S.cmds[p2].conn != c or S.cmds[p2].idx >= i:
                continue
            ko = self.task_keys_at(t2, s)
            if ko is None:
                continue
            ky = self.task_keys_at(task, s)
            if ko == 'all' or ky == 'all' or (ky and (ko & ky)):
                out.append(p2)
        return out

    # ---------------- task execution: returns 'done', 'mr', 'ad', 'xr' or 'busy' ----------------
    def exec_task(self, w, o, task):
        return getattr(self, 'x_' + task[0])(w, o, task)

    def x_W(self, w, o, task):
        _, pid, s = task
        p = w.par[pid]
        k = self.S.cmds[pid].w[0]
        if self.strict and p['prev'] >= 0 and w.par[p['prev']]['st'] != DONE:
            w.why.append(('strict:G', p['prev']))
            w.ev.append('strict:G-defer')
            return 'ad'
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            w.ev.append('W:parked-behind-own-connection')
            return 'ad'
        if p['hz']:
            refs = self.writer_refusers(w, pid, k) if self.repark else []
            ou = self.own_undecided_key(w, pid, k)
            if refs or ou:
                w.why += refs + [('writer:own-undecided', g) for g in ou]
                return 'ad'
        refs = self.writer_refusers(w, pid, k)
        if refs:
            if not p['stamp']:
                w.clock += 1
                p['stamp'] = w.clock
            self.mark(w, k, p['stamp'], pid)
            p['hz'] = 1
            self.writer_check(w, k, p['stamp'])
            w.why += refs
            for why, _ in refs:
                w.ev.append('W:refused-by-' + why.split(':', 1)[1])
            return 'xr'
        self.unmark(w, k, pid)
        if any(ck == 'X' and g != pid for g, ck in w.kq[k][3]):
            w.ev.append('OV:plain-install-undecided-unit')
        self.commit_keys(w, pid, [k])
        p['st'] = DONE
        return 'done'

    def x_L(self, w, o, task):
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return 'ad'
        w.par[task[1]]['run'] = 1
        w.busy[o] = task[1]
        return 'busy'

    def x_G(self, w, o, task):
        _, pid, s = task
        S = self.S
        p = w.par[pid]
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return 'ad'
        refs = self.group_refusers(w, pid, s)
        if refs:
            w.why += refs
            w.ev.append('G:refused-by-claim')
            return 'ad'
        for k in S.cmds[pid].keys_at[s]:
            w.kq[k][3].append((pid, 'G'))
        p['inst'] |= bit(s)
        if p['inst'] == S.cmds[pid].mask:
            for q in w.kq:
                q[3][:] = [e for e in q[3] if e[0] != pid]
            self.commit_keys(w, pid, S.cmds[pid].keys)
            p['st'] = DONE
        return 'done'

    def x_K(self, w, o, task):
        """WATCH: watch_add (multi.inc:6009-6051) on each watched key of this shard."""
        _, pid, s = task
        p = w.par[pid]
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return 'ad'
        keys = self.S.cmds[pid].watch_at[s]
        blocked = []
        for k in keys:
            for h, hm, ek in w.kq[k][0]:
                if ek != 1 or self.started_at(w, h, self.S.key_shard[k]):
                    blocked.append(('watch:started-claim', h))
            blocked += [('watch:pending-group', g) for g, ck in w.kq[k][3]]
        if blocked:
            w.why += blocked
            w.ev.append('K:watch-wait')
            return 'mr'
        for k in keys:
            w.kq[k][5][:] = [e for e in w.kq[k][5] if e[0] != pid] + [(pid, 0)]
        p['reg'] |= bit(s)
        if p['reg'] == self.S.cmds[pid].mask:
            p['st'] = DONE
        return 'done'

    def finish_fragment(self, w, pid):
        p = w.par[pid]
        p['live'] -= 1
        if p['live'] == 0:
            if p['fail']:
                p['st'] = DONE
            elif p['ph'] == WOUNDED:
                p['retry'] = 1
        return 'done'

    def x_E(self, w, o, task):
        _, pid, s = task
        S = self.S
        cmd = S.cmds[pid]
        p = w.par[pid]
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            w.ev.append('E:dispatch-park-behind-own-connection')
            return 'ad'
        ou = self.own_undecided_shard(w, pid, s)
        if ou:
            w.why += [('exec:own-undecided-park', g) for g in ou]
            w.ev.append('E:own-undecided-park')
            return 'ad'
        if p['ph'] == WOUNDED or p['fail']:
            return self.finish_fragment(w, pid)
        if p['ph'] == PLACING:
            if self.arrival and len(cmd.shards) > 1:
                if not p['arr'] & bit(s):
                    if self.blind_scan(w, pid, s) != CLEAR:
                        w.ev.append('E:arrival-blind-wait')
                        return 'mr'
                    p['arr'] |= bit(s)
                if p['arr'] != cmd.mask:
                    w.why.append(('exec:arrival', None))
                    return 'mr'
            if not p['plc'] & bit(s):
                b = self.blind_scan(w, pid, s)
                if b == COMPLETING:
                    return 'mr'
                if b == CROSSING:
                    self.self_wound(w, pid, 'E:blind-restart')
                    return self.finish_fragment(w, pid)
                if not self.place_unit(w, pid, s):
                    return 'mr'
                p['plc'] |= bit(s)
                wp = self.watch_of.get(pid, -1)
                for k in cmd.watch_at[s]:
                    dirty = [d for x, d in w.kq[k][5] if x == wp]
                    if wp < 0 or not dirty or dirty[0]:
                        p['fail'] = 1
                        self.kill_unit(w, pid)
                        w.ev.append('E:watch-failed')
                        return self.finish_fragment(w, pid)
                    mine = [e for e in w.kq[k][0] if e[0] == pid]
                    w.kq[k][0][:] = [e for e in w.kq[k][0] if e[0] != pid]
                    w.kq[k][0].append((pid, mine[0][1] if mine else 'R', 0))
                if self.strict and cmd.r:
                    p['strt'] |= bit(s)   # strict reads start at placement (multi.inc:2783-2793)
                if p['plc'] == cmd.mask:
                    p['ph'] = EXECUTING
            if p['ph'] == PLACING:
                w.why.append(('exec:placement', None))
                return 'mr'
        p['strt'] |= bit(s)
        wk = cmd.w_at[s]
        if not self.touch(w, pid, wk, m_wait=not (self.strict and cmd.r)):
            return 'mr'
        refs = []
        for k in wk:
            refs += [('exec:foreign-claim', h) for h, hm, ek in w.kq[k][0] if h != pid]
        if refs:
            w.ev.append('OV:txn-write-refused')
            w.why += refs
            return 'mr'
        if not p['done'] & bit(s):
            for k in wk:
                w.kq[k][3].append((pid, 'X'))
            p['done'] |= bit(s)
            p['live'] -= 1
        if p['done'] == cmd.mask:
            for q in w.kq:
                q[3][:] = [e for e in q[3] if e[0] != pid]
            p['ph'] = DECIDED
            self.kill_unit(w, pid)
            self.commit_keys(w, pid, cmd.w)
            p['st'] = DONE
        return 'done'

    def place_task_done(self, w, o, pid):
        S = self.S
        p = w.par[pid]
        p['left'] -= 1
        if p['left']:
            return 'done'
        if p['ph'] == WOUNDED:
            p['retry'] = 1
            return 'done'
        cmd = S.cmds[pid]
        if S.mode == 'fused':
            w.lanes[S.shard_owner[cmd.coord]][o].append(('R', pid, cmd.coord))
        p['wave'] = 'run'
        p['left'] = 1
        return 'done'

    def x_P(self, w, o, task):
        _, pid, s = task
        S = self.S
        p = w.par[pid]
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return 'ad'
        if p['ph'] == WOUNDED:
            return self.place_task_done(w, o, pid)
        if not p['plc'] & bit(s):
            b = self.blind_scan(w, pid, s)
            if b == COMPLETING:
                return 'ad'
            if b == CROSSING:
                self.self_wound(w, pid, 'P:blind-restart')
                return self.place_task_done(w, o, pid)
            if not self.place_unit(w, pid, s):
                return 'ad'
            p['plc'] |= bit(s)
            if p['plc'] == S.cmds[pid].mask:
                p['ph'] = EXECUTING
        if not self.touch(w, pid, S.cmds[pid].keys_at[s], m_wait=True):
            return 'ad'
        return self.place_task_done(w, o, pid)

    def post_wave(self, w, pid, kind, producer):
        S = self.S
        for s in S.cmds[pid].shards:
            w.lanes[S.shard_owner[s]][producer].append((kind, pid, s))
        w.par[pid]['left'] = len(S.cmds[pid].shards)

    def x_R(self, w, o, task):
        self.post_wave(w, task[1], 'A', o)
        w.par[task[1]]['wave'] = 'apply'
        return 'done'

    def x_A(self, w, o, task):
        _, pid, s = task
        p = w.par[pid]
        if self.group_refusers(w, pid, s) and p['ph'] != WOUNDED:
            # multi.inc:6419-6434: a claim-first script meets a blocked write gate (another unit's
            # reservation beside its claim, e.g. a WATCH validation): OrderViolations, its epoch is
            # cancelled (claims die), the APPLY wave finishes aborted and the script retries
            w.ev.append('OV:script-apply-blocked')
            p['ph'] = WOUNDED
            self.kill_unit(w, pid)
        p['left'] -= 1
        if not p['left'] and p['ph'] == WOUNDED:
            p['retry'] = 1
            p['wave'] = ''
        elif not p['left']:
            p['ph'] = DECIDED
            self.kill_unit(w, pid)
            self.commit_keys(w, pid, self.S.cmds[pid].keys)
            p['st'] = DONE
        return 'done'

    # optimistic script (default engine): read, run, bracket, validate, apply, publish or escalate
    def x_O1(self, w, o, task):
        _, pid, s = task
        p = w.par[pid]
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return 'ad'
        for k in self.S.cmds[pid].keys_at[s]:
            w.kq[k][5][:] = [e for e in w.kq[k][5] if e[0] != pid] + [(pid, 0)]
        p['left'] -= 1
        if not p['left']:
            p['wave'] = 'run'
            if self.S.mode == 'fused':
                cmd = self.S.cmds[pid]
                w.lanes[self.S.shard_owner[cmd.coord]][o].append(('OR', pid, cmd.coord))
        return 'done'

    def oeval_reserve(self, w, pid, producer):
        w.tick += 1
        w.par[pid]['ticket'] = w.tick
        w.br.append(w.tick)
        self.advance_m(w)
        w.par[pid]['wave'] = 'validate'
        self.post_wave(w, pid, 'O2', producer)

    def x_OR(self, w, o, task):
        self.oeval_reserve(w, task[1], o)
        return 'done'

    def oeval_escalate(self, w, pid):
        p = w.par[pid]
        for q in w.kq:
            q[3][:] = [e for e in q[3] if not (e[0] == pid and e[1] == 'O')]
            q[5][:] = [e for e in q[5] if e[0] != pid]
        self.publish(w, pid)
        p.update(mode='claim', retry=1, ph=PLACING, age=0, wave='', left=0, conf=0)
        w.ev.append('O:escalated')

    def x_O2(self, w, o, task):
        _, pid, s = task
        p = w.par[pid]
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return 'ad'
        for k in self.S.cmds[pid].keys_at[s]:
            if any(x == pid and d for x, d in w.kq[k][5]):
                p['conf'] = 1
        p['left'] -= 1
        if not p['left']:
            if p['conf']:
                self.oeval_escalate(w, pid)
            else:
                p['wave'] = 'apply'
                self.post_wave(w, pid, 'O3', o)
        return 'done'

    def x_O3(self, w, o, task):
        _, pid, s = task
        p = w.par[pid]
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return 'ad'
        refs = self.group_refusers(w, pid, s)
        if refs and not p['conf']:
            if self.f2:
                p['conf'] = 1
                w.ev.append('O:f2-cancel')
            else:
                w.why += refs
                w.ev.append('O:apply-waits-for-claim')
                return 'ad'
        if not p['conf']:
            for k in self.S.cmds[pid].keys_at[s]:
                w.kq[k][3].append((pid, 'O'))
        p['left'] -= 1
        if not p['left']:
            if p['conf']:
                self.oeval_escalate(w, pid)
            else:
                for q in w.kq:
                    q[3][:] = [e for e in q[3] if not (e[0] == pid and e[1] == 'O')]
                    q[5][:] = [e for e in q[5] if e[0] != pid]
                self.commit_keys(w, pid, self.S.cmds[pid].keys, ticket=p['ticket'])
                self.publish(w, pid)
                p['st'] = DONE
        return 'done'

    # MSETNX with atomic 1: a claim group (arrival, placement, probe, install per shard)
    def tob_done(self, w, pid):
        p = w.par[pid]
        p['live'] -= 1
        if p['live'] == 0 and p['ph'] == WOUNDED:
            p['retry'] = 1
        return 'done'

    def x_T(self, w, o, task):
        _, pid, s = task
        S = self.S
        cmd = S.cmds[pid]
        p = w.par[pid]
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return 'ad'
        if p['ph'] == WOUNDED:
            return self.tob_done(w, pid)
        if not p['arr'] & bit(s):
            if self.blind_scan(w, pid, s) != CLEAR:
                return 'ad'
            p['arr'] |= bit(s)
        if p['arr'] != cmd.mask:
            w.why.append(('group:arrival', None))
            return 'ad'
        if not p['plc'] & bit(s):
            b = self.blind_scan(w, pid, s)
            if b == COMPLETING:
                return 'ad'
            if b == CROSSING:
                self.self_wound(w, pid, 'T:blind-restart')
                return self.tob_done(w, pid)
            if not self.place_unit(w, pid, s):
                return 'ad'
            p['plc'] |= bit(s)
            if p['plc'] == cmd.mask:
                p['ph'] = EXECUTING
        if not self.touch(w, pid, cmd.keys_at[s], m_wait=True):
            return 'ad'
        for k in cmd.w_at[s]:
            w.kq[k][3].append((pid, 'X'))
        p['sdone'] |= bit(s)
        p['live'] -= 1
        if p['sdone'] == cmd.mask:
            for q in w.kq:
                q[3][:] = [e for e in q[3] if e[0] != pid]
            p['ph'] = DECIDED
            self.kill_unit(w, pid)
            self.commit_keys(w, pid, cmd.w)
            p['st'] = DONE
        return 'done'

    # atomic-0 two-hop write: probe wave, then install wave through the writer FIFO gate
    def x_N1(self, w, o, task):
        _, pid, s = task
        p = w.par[pid]
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return 'ad'
        p['left'] -= 1
        if not p['left']:
            p['wave'] = 'install'
            self.post_wave(w, pid, 'N2', o)
        return 'done'

    def x_N2(self, w, o, task):
        _, pid, s = task
        p = w.par[pid]
        keys = self.S.cmds[pid].w_at[s]
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return 'ad'
        refs = []
        for k in keys:
            refs += self.writer_refusers(w, pid, k)
        if refs:
            stamps = dict(p['stamps'])
            if s not in stamps:
                w.clock += 1
                stamps[s] = w.clock
                p['stamps'] = tuple(sorted(stamps.items()))
            for k in keys:
                self.mark(w, k, stamps[s], pid)
                self.writer_check(w, k, stamps[s])
            w.why += refs
            w.ev.append('N2:refused')
            return 'ad'
        for k in keys:
            self.unmark(w, k, pid)
        self.commit_keys(w, pid, keys)
        p['left'] -= 1
        if not p['left']:
            p['st'] = DONE
        return 'done'

    # ---------------- IO ----------------
    def post(self, w, pid, kind, producer):
        S = self.S
        for s in S.cmds[pid].shards:
            w.lanes[S.shard_owner[s]][producer].append((kind, pid, s))

    def io_actions(self, st):
        S = self.S
        out = []
        nxt = st[NXT]
        P = [dict(x) for x in st[PAR]]
        for c in range(len(nxt)):
            n = nxt[c]
            if n == len(S.conn_cmds[c]):
                continue
            if self.dkind != 'anyfree' and any(nxt[d] < len(S.conn_cmds[d]) for d in range(c)):
                break  # onewave11's sends are ordered by its sleeps
            pid = S.conn_cmds[c][n]
            k = self.kind[pid]
            pending = [q for q in S.conn_cmds[c][:n] if P[q]['st'] != DONE]
            if self.barrier and any(self.kind[q] in BARRIER for q in pending):
                continue  # an armed two-hop barrier holds every younger frame (io_loop.h:5104-5199)
            if k == EVAL and pending:
                continue  # claim-first dispatch at ROB head (scatter_engine.inc:2668)
            if self.barrier and k in BARRIER and pending:
                continue  # a two-hop scatter starts at ROB head
            if k == EXEC and any(self.kind[q] == WATCH for q in pending):
                continue  # EXEC validates a WATCH that has been registered
            out.append(('dispatch', c, pid))
        for pid, p in enumerate(P):
            if p['st'] != ACTIVE:
                continue
            k = self.kind[pid]
            if k in (EXEC, EVAL, OEVAL, TOB) and p['retry']:
                out.append(('retry', None, pid))
            elif S.mode == 'split' and k in (EVAL, OEVAL) and p['wave'] == 'run' and \
                    (p['ph'] == EXECUTING or (k == OEVAL and p['mode'] == 'opt')):
                out.append(('io-run', None, pid))
        return out

    def do_io(self, w, act):
        kind, c, pid = act
        S = self.S
        cmd = S.cmds[pid]
        p = w.par[pid]
        k = self.kind[pid]
        io = S.conn_io[cmd.conn]
        n = len(cmd.shards)
        if kind == 'dispatch':
            w.nxt[c] += 1
            w.clock += 1
            p['st'] = ACTIVE
            p['adm'] = w.clock
            if k == SET:
                if self.strict:   # ord_prev: the previous unretired NB write (order_watermark.cc:192-212)
                    prev = [q for q in S.conn_cmds[c][:cmd.idx]
                            if self.kind[q] == SET and w.par[q]['st'] != DONE]
                    p['prev'] = prev[-1] if prev else -1
                self.post(w, pid, 'W', io)
            elif k == LONG:
                self.post(w, pid, 'L', io)
            elif k == MSET:
                self.post(w, pid, 'G', io)
            elif k == WATCH:
                self.post(w, pid, 'K', io)
            elif k == EXEC:
                p.update(age=w.clock, att=1, live=n)
                self.post(w, pid, 'E', io)
            elif k == EVAL:
                p.update(age=w.clock, att=1, wave='place', left=n)
                if cmd.kind == OEVAL:
                    p['mode'] = 'claim'
                self.post(w, pid, 'P', io)
            elif k == OEVAL:
                p.update(wave='read', left=n)
                self.post(w, pid, 'O1', io)
            elif k == TOB:
                p.update(age=w.clock, att=1, live=n)
                self.post(w, pid, 'T', io)
            elif k == N2:
                p.update(wave='probe', left=n)
                self.post(w, pid, 'N1', io)
        elif kind == 'retry':
            w.ev.append(k + ':restart')
            if k == EXEC:
                p.update(att=2, ph=PLACING, arr=0, plc=0, strt=0, done=0, live=n, retry=0, fail=0)
                self.post(w, pid, 'E', io)
            elif k in (EVAL, OEVAL):
                if not p['age']:   # an escalated script draws its age at its first claim dispatch
                    w.clock += 1
                    p['age'] = w.clock
                p.update(att=2, ph=PLACING, plc=0, wave='place', left=n, retry=0)
                self.post(w, pid, 'P', io)
            else:
                p.update(att=2, ph=PLACING, arr=0, plc=0, sdone=0, live=n, retry=0)
                self.post(w, pid, 'T', io)
        else:
            if k == OEVAL and p['mode'] == 'opt':
                self.oeval_reserve(w, pid, io)
            else:
                p['wave'] = 'apply'
                self.post_wave(w, pid, 'A', io)

    # ---------------- owners ----------------
    def route(self, w, o, task, where, from_xr=False):
        if where == 'mr':
            w.mr[o].append(task)
        elif where == 'ad':
            w.ad[o].append(task)
        elif where == 'xr':
            w.xr[o].append(task)

    def run(self, w, o, task, src):
        """Execute a task already removed from its queue and file it where it goes next."""
        where = self.exec_task(w, o, task)
        self.route(w, o, task, where)
        return where

    def ad_blocked(self, w, o, task):
        """service_atomic_deferred's precheck (ex_loop.h:3341-3352): parked predecessor, or a
        hazardous writer that should_defer still keeps."""
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return True
        if task[0] == 'W':
            pid = task[1]
            p = w.par[pid]
            if self.strict and p['prev'] >= 0 and w.par[p['prev']]['st'] != DONE:
                w.why.append(('strict:G', p['prev']))
                return True
            if p['hz']:
                k = self.S.cmds[pid].w[0]
                refs = self.writer_refusers(w, pid, k) if self.repark else []
                ou = self.own_undecided_key(w, pid, k)
                if refs or ou:
                    w.why += refs + [('writer:own-undecided', g) for g in ou]
                    return True
        return False

    def oldest_ad(self, st, o):
        S = self.S
        best = {}
        for t in st[AD][o]:
            c, i = S.cmds[t[1]].conn, S.cmds[t[1]].idx
            if c not in best or i < best[c]:
                best[c] = i
        return [t for t in st[AD][o] if S.cmds[t[1]].idx == best[S.cmds[t[1]].conn]]

    def inbox_open(self, st, o):
        return not st[XR][o] and not st[OD][o]

    def internal_moves(self, st, o):
        """Internal queues and nested passes: allowed at any unit boundary in every driver."""
        out = []
        if st[XR][o]:
            w = Work.thaw(st)
            t = w.xr[o].pop(0)
            self.run(w, o, t, 'xr')
            out.append((('xr', o), w))
        for t in self.oldest_ad(st, o):
            w = Work.thaw(st)
            if self.ad_blocked(w, o, t):
                continue
            w.ad[o].remove(t)
            self.run(w, o, t, 'ad')
            out.append((('ad', o, t), w))
        for t in st[MR][o]:
            w = Work.thaw(st)
            w.mr[o].remove(t)
            self.run(w, o, t, 'mr')
            out.append((('mr', o, t), w))
        if st[OD][o] and not st[XR][o]:
            w = Work.thaw(st)
            t = w.od[o].pop(0)
            self.run(w, o, t, 'od')
            out.append((('od', o), w))
        if self.dkind.startswith('v13'):
            for label, w in out:
                if w.xr[o] or w.od[o]:
                    # a deferral closes the inbox and ends the round; the unexecuted gathered
                    # suffix moves to ordered deferral exactly once (DESIGN 2.2)
                    if w.drv[o][0] == 'batch':
                        w.od[o] += list(w.drv[o][1])
                    w.drv[o] = ('idle',)
        return out

    def others_wait(self, st, o, lane=None, frozen=None):
        if st[XR][o] or st[AD][o] or st[MR][o] or st[OD][o] or st[HELD][o]:
            return True
        for p in range(self.S.nproducers):
            n = len(st[LANES][o][p])
            if p == lane and frozen is not None:
                n -= frozen[p]
            if n > 0:
                return True
        return False

    def lane_moves(self, st, o):
        d = self.dkind
        if d in ('any', 'anyfree'):
            out = []
            if not self.inbox_open(st, o):
                return out
            for p in range(self.S.nproducers):
                if st[LANES][o][p]:
                    w = Work.thaw(st)
                    t = w.lanes[o][p].pop(0)
                    self.run(w, o, t, 'lane')
                    out.append((('lane', o, p), w))
            return out
        if d == 'c1':
            return self.c1_moves(st, o)
        return self.v13_moves(st, o)

    def exec_batch_task(self, w, o, rest, idle, cont):
        """Execute rest[0] of a gathered batch; a refusal moves the suffix to ordered_deferred_."""
        t = rest[0]
        where = self.run(w, o, t, 'batch')
        if where == 'xr':
            w.od[o] += list(rest[1:])
            w.drv[o] = idle
        else:
            w.drv[o] = cont(tuple(rest[1:]))
        return where

    def c1_moves(self, st, o):
        S = self.S
        drv = st[DRV][o]
        out = []
        if drv[0] == 'batch':
            w = Work.thaw(st)
            if S.mode == 'fused':
                self.exec_batch_task(w, o, drv[1], ('idle',),
                                     lambda r: ('batch', r) if r else ('idle',))
            else:
                p = drv[2]
                self.exec_batch_task(w, o, drv[1], ('idle',),
                                     lambda r: ('batch', r, p) if r else ('scan', p + 1))
            return [(('c1', o, 'batch'), w)]
        if not self.inbox_open(st, o):
            return out
        lanes = st[LANES][o]
        if S.mode == 'fused':
            if not any(lanes):
                return out
            w = Work.thaw(st)
            batch = []
            for p in range(S.nproducers):     # a fresh scan from producer 0, one batch
                batch += w.lanes[o][p]
                w.lanes[o][p] = []
            self.exec_batch_task(w, o, tuple(batch), ('idle',),
                                 lambda r: ('batch', r) if r else ('idle',))
            return [(('c1', o, 'gather'), w)]
        start = drv[1] if drv[0] == 'scan' else 0
        for p in range(start, S.nproducers):
            if lanes[p]:
                for n in range(1, len(lanes[p]) + 1):   # the producer cap may fall anywhere
                    w = Work.thaw(st)
                    batch = tuple(w.lanes[o][p][:n])
                    del w.lanes[o][p][:n]
                    self.exec_batch_task(w, o, batch, ('idle',),
                                         lambda r, p=p: ('batch', r, p) if r else ('scan', p + 1))
                    out.append((('c1', o, 'gather', p, n), w))
                return out
        if drv[0] == 'scan':
            w = Work.thaw(st)
            w.drv[o] = ('idle',)
            if w.freeze() != st:
                return self.c1_moves(w.freeze(), o)
        return out

    def v13_moves(self, st, o):
        """DESIGN 2.2 (rev 2) round; drv: ('idle',) | ('gather', frozen, pos) |
        ('batch', rest, frozen, pos, lane) | ('after', frozen, pos, lane)."""
        S = self.S
        drv = st[DRV][o]
        reorder = self.dkind == 'v13r'
        out = []
        if drv[0] == 'batch':
            _, rest, frozen, pos, lane = drv
            w = Work.thaw(st)
            self.exec_batch_task(w, o, rest, ('idle',),
                                 lambda r: ('batch', r, frozen, pos, lane) if r else
                                 ('after', frozen, pos, lane))
            return [(('v13', o, 'batch'), w)]
        if not self.inbox_open(st, o):
            return out
        if drv[0] == 'idle':
            frozen = tuple(len(st[LANES][o][p]) for p in range(S.nproducers))
            starts = [(frozen, 0)]
        elif drv[0] == 'gather':
            starts = [(drv[1], drv[2])]
        else:   # after a unit: continue, or cut (leave this change's uncollected suffix)
            _, frozen, pos, lane = drv
            starts = [(frozen, pos)]
            if self.others_wait(st, o, lane, frozen):
                f = list(frozen)
                f[lane] = 0
                starts.append((tuple(f), self.rot.index(lane) + 1))
        seen = set()
        for frozen, pos in starts:
            for label, w in self.v13_gather(st, o, frozen, pos, reorder):
                key = w.freeze()
                if key != st and key not in seen:
                    seen.add(key)
                    out.append((label, w))
        return out

    def v13_gather(self, st, o, frozen, pos, reorder):
        S = self.S
        w = Work.thaw(st)
        f = list(frozen)
        gathered = []
        lane_last = None
        p_index = pos
        while p_index < len(self.rot):
            p = self.rot[p_index]
            lane = w.lanes[o][p]
            if f[p] <= 0 or not lane:
                f[p] = 0
                p_index += 1
                continue
            head = lane[0]
            if reorder:
                forced = self.forced_held(w, o, head)
                if forced is not None:
                    if gathered:
                        break
                    w.held[o].remove(forced)   # a forced dependency runs before its head
                    self.run(w, o, forced, 'held')
                    w.drv[o] = ('after', tuple(f), p_index, p)
                    return [(('v13', o, 'forced'), w)]
            if head[0] == 'L':
                if gathered:
                    break   # stop at an ineligible head without peeking past it
                lane.pop(0)
                f[p] -= 1
                if reorder and self.others_wait(w.freeze(), o):
                    w.held[o].append(head)   # U4: a holdable long read is held
                    w.ev.append('reorder:held')
                    w.drv[o] = ('gather', tuple(f), p_index)
                    return [(('v13', o, 'hold'), w)]
                self.run(w, o, head, 'lane')
                w.drv[o] = ('after', tuple(f), p_index, p)
                return [(('v13', o, 'long'), w)]
            gathered.append(lane.pop(0))
            f[p] -= 1
            lane_last = p
        if gathered:
            self.exec_batch_task(w, o, tuple(gathered), ('idle',),
                                 lambda r: ('batch', r, tuple(f), p_index, lane_last) if r else
                                 ('after', tuple(f), p_index, lane_last))
            return [(('v13', o, 'gather'), w)]
        # no frozen work left: held work, then the round ends
        if reorder and w.held[o]:
            t = w.held[o].pop(0)
            self.run(w, o, t, 'held')
            w.drv[o] = ('idle',)
            return [(('v13', o, 'held'), w)]
        if tuple(w.drv[o]) != ('idle',):
            w.drv[o] = ('idle',)
            if any(w.lanes[o]):
                return self.v13_gather(w.freeze(), o, tuple(len(l) for l in w.lanes[o]), 0,
                                       reorder)
            return [(('v13', o, 'round-end'), w)]
        return []

    def forced_held(self, w, o, head):
        S = self.S
        for t in w.held[o]:
            if S.cmds[t[1]].conn != S.cmds[head[1]].conn or S.cmds[t[1]].idx >= S.cmds[head[1]].idx:
                continue
            if head[0] in ('E', 'K', 'G', 'T', 'N1', 'N2', 'P', 'O1', 'O2', 'O3'):
                return t   # multi-key and broad routes flush earlier held work (DESIGN 2.4)
            if set(S.cmds[t[1]].keys) & set(S.cmds[head[1]].keys):
                return t
        return None

    def long_end(self, st, o):
        w = Work.thaw(st)
        pid = w.busy[o]
        w.busy[o] = -1
        w.par[pid]['run'] = 2
        w.par[pid]['st'] = DONE
        return w

    def owner_moves(self, st, o):
        if st[BUSY][o] >= 0:
            return [(('long-end', o), self.long_end(st, o))]
        return self.internal_moves(st, o) + self.lane_moves(st, o)

    def successors(self, st):
        out = []
        for act in self.io_actions(st):
            w = Work.thaw(st)
            self.do_io(w, act)
            ns = w.freeze()
            if ns != st:
                out.append((('io',) + act, ns, tuple(w.ev)))
        for o in range(self.S.nowners):
            for label, w in self.owner_moves(st, o):
                ns = w.freeze()
                if ns != st:
                    out.append((label, ns, tuple(w.ev)))
        return out

    def final(self, st):
        return all(dict(p)['st'] == DONE for p in st[PAR])

    def initial(self):
        S = self.S
        empty = tuple(() for _ in range(S.nowners))
        return (0, 0, 0, (), tuple(0 for _ in S.conn_names),
                tuple(freeze_party(new_party(c)) for c in S.cmds),
                tuple(tuple(() for _ in range(S.nproducers)) for _ in range(S.nowners)),
                empty, empty, empty, empty, empty, tuple(-1 for _ in range(S.nowners)),
                tuple(('idle',) for _ in range(S.nowners)),
                tuple(((), (), (), (), (), ()) for _ in S.key_names))

    # ---------------- analysis ----------------
    def explain(self, st, o, task, where):
        """None when the task can move now (its execution changes the state), else why not."""
        w = Work.thaw(st)
        if where == 'ad':
            if self.ad_blocked(w, o, task):
                return w.why or [('unexplained', None)]
            w.ad[o].remove(task)
        elif where == 'mr':
            w.mr[o].remove(task)
        elif where == 'xr':
            w.xr[o].pop(0)
        self.run(w, o, task, where)
        if w.freeze() == st:
            return w.why or [('unexplained', None)]
        return None

    def analyze(self, st, succ):
        S = self.S
        movers = set()
        edges = []
        can = set()   # (owner, queue, task) that a transition of this state moves
        for label, _, _ in succ:
            if label[0] == 'io':
                movers.add(label[3])
            elif label[0] in ('ad', 'mr'):
                can.add((label[1], label[0], label[2]))
            elif label[0] == 'xr':
                can.add((label[1], 'xr', st[XR][label[1]][0]))
        for o in range(S.nowners):
            if st[BUSY][o] >= 0:
                movers.add(st[BUSY][o])
            drv = st[DRV][o]
            if drv[0] == 'batch':
                movers.update(t[1] for t in drv[1])
            xr, od = st[XR][o], st[OD][o]
            xr_moves = bool(xr) and (o, 'xr', xr[0]) in can
            lanes_move = (not xr and not od) or xr_moves or (od and not xr) or \
                self.dkind == 'any-nogate'
            for p in range(S.nproducers):
                for t in st[LANES][o][p]:
                    if lanes_move:
                        movers.add(t[1])
                    else:
                        edges += [(t[1], x[1], 'inbox-gate') for x in list(xr) + list(od)]
            for i, t in enumerate(xr):
                if i == 0:
                    r = None if xr_moves else self.explain(st, o, t, 'xr')
                    if r is None:
                        movers.add(t[1])
                    else:
                        edges += [(t[1], q, why) for why, q in r]
                elif xr_moves:
                    movers.add(t[1])
                else:
                    edges.append((t[1], xr[0][1], 'xr-fifo'))
            for t in od:
                if not xr or xr_moves:
                    movers.add(t[1])
                else:
                    edges += [(t[1], x[1], 'ordered-behind-retry') for x in xr]
            oldest = self.oldest_ad(st, o)
            for t in st[AD][o]:
                if t in oldest:
                    r = None if (o, 'ad', t) in can else self.explain(st, o, t, 'ad')
                    if r is None:
                        movers.add(t[1])
                    else:
                        edges += [(t[1], q, why) for why, q in r]
                else:
                    c = S.cmds[t[1]].conn
                    head = [x for x in oldest if S.cmds[x[1]].conn == c][0]
                    edges.append((t[1], head[1], 'deferred-fifo'))
            for t in st[MR][o]:
                r = None if (o, 'mr', t) in can else self.explain(st, o, t, 'mr')
                if r is None:
                    movers.add(t[1])
                else:
                    edges += [(t[1], q, why) for why, q in r]
            for t in st[HELD][o]:
                movers.add(t[1])
        waiting = set()
        for pid, p in enumerate(st[PAR]):
            if dict(p)['st'] == ACTIVE and pid not in movers:
                waiting.add(pid)
        return waiting, [(x, y, why) for x, y, why in edges if x in waiting and y is not None
                         and y != x]

    def rank(self, st, pid):
        """3 holds nothing > 2 blind group with candidates > 1 holder by age > 0 open bracket."""
        d = dict(st[PAR][pid])
        k = self.kind[pid]
        holds = g = ocand = False
        for (h, wt, mk, c, r, wa) in st[KQ]:
            if any(e[0] == pid for e in h) or any(e[0] == pid for e in wt) or \
                    any(e[1] == pid for e in mk):
                holds = True
            for e in c:
                if e[0] == pid:
                    if e[1] == 'G':
                        g = True
                    elif e[1] == 'O':
                        ocand = True
                    else:
                        holds = True
        if k == OEVAL and d.get('mode') == 'opt' and (d['ticket'] in st[BR] or ocand):
            return (0,)
        if g:
            return (2,)
        if holds:
            if k == SET:
                return (1, d['stamp'])
            if k == N2:
                return (1, min(s for _, s in d['stamps']) if d['stamps'] else 0)
            return (1, d['age'])
        return (3,)

    def rank_ok(self, st, x, y):
        rx, ry = self.rank(st, x), self.rank(st, y)
        if rx[0] != ry[0]:
            return rx[0] > ry[0]
        if rx[0] == 1:
            return rx[1] > ry[1]
        if rx[0] == 3:
            S = self.S
            return S.cmds[x].conn == S.cmds[y].conn and S.cmds[x].idx > S.cmds[y].idx
        return False

    def invariant_errors(self, st):
        S = self.S
        errs = []
        P = [dict(p) for p in st[PAR]]
        for k, (h, wt, mk, c, r, wa) in enumerate(st[KQ]):
            placed = [e for e in h if e[2] == 1]
            if any(m == 'W' for _, m, _ in placed) and len(placed) > 1:
                errs.append('a Write claim shares %s' % S.key_names[k])
            if {e[0] for e in h} & {e[0] for e in wt}:
                errs.append('holder also waits on %s' % S.key_names[k])
            for g, ck in c:
                if P[g]['st'] == DONE:
                    errs.append('decided party still undecided on %s' % S.key_names[k])
        for pid, d in enumerate(P):
            if self.kind[pid] not in (EXEC, EVAL, OEVAL, TOB) or d['st'] != ACTIVE:
                continue
            held = [k for k, q in enumerate(st[KQ]) if any(e[0] == pid for e in q[0])]
            waits = [k for k, q in enumerate(st[KQ]) if any(e[0] == pid for e in q[1])]
            claims = sorted({k for s in S.cmds[pid].shards for k, _ in S.cmds[pid].claims_at[s]})
            if d['ph'] == EXECUTING and not set(claims) <= set(held):
                errs.append('%s executing without every claim' % S.cmds[pid].label)
            if d['ph'] in (WOUNDED, DECIDED) and (held or waits):
                errs.append('%s %s but still holds or waits' % (S.cmds[pid].label, d['ph']))
        if not self.strict and st[BR] and st[MW] > min(st[BR]):
            errs.append('M passed an open bracket')
        return errs


# ---------------------------------------------------------------------------------------------
# Exploration
# ---------------------------------------------------------------------------------------------

CONFLICT_EVENTS = ('place-wait', 'wound', 'G:refused-by-claim', 'N2:refused', 'K:watch-wait',
                   'touch:watermark-wait', 'strict:G-defer', 'E:dispatch-park-behind-own-connection',
                   'E:own-undecided-park', 'O:f2-cancel', 'O:cancelled-by-touch', 'P:blind-restart',
                   'E:blind-restart', 'T:blind-restart', 'E:watch-failed',
                   'W:parked-behind-own-connection', 'O:apply-waits-for-claim')


def is_conflict(e):
    return e in CONFLICT_EVENTS or e.startswith('W:refused-by-')


def find_cycle(nodes, edges):
    adj = collections.defaultdict(list)
    for x, y, why in edges:
        if x in nodes and y in nodes:
            adj[x].append(y)
    color, stack = {}, []

    def dfs(u):
        color[u] = 1
        stack.append(u)
        for v in adj[u]:
            if color.get(v) == 1:
                return stack[stack.index(v):]
            if v not in color:
                r = dfs(v)
                if r:
                    return r
        stack.pop()
        color[u] = 2
        return None

    for u in sorted(nodes):
        if u not in color:
            r = dfs(u)
            if r:
                return r
    return None


def sccs(nodes, succ_ids):
    """Strongly connected components of the subgraph induced by `nodes` (iterative Tarjan)."""
    index, low, onst, stack, out = {}, {}, set(), [], []
    counter = 0
    for root in nodes:
        if root in index:
            continue
        work = [(root, 0)]
        while work:
            v, pi = work.pop()
            if pi == 0:
                index[v] = low[v] = counter
                counter += 1
                stack.append(v)
                onst.add(v)
            outs = [u for u in succ_ids[v] if u in nodes]
            recurse = False
            while pi < len(outs):
                u = outs[pi]
                pi += 1
                if u not in index:
                    work.append((v, pi))
                    work.append((u, 0))
                    recurse = True
                    break
                if u in onst:
                    low[v] = min(low[v], index[u])
            if recurse:
                continue
            if low[v] == index[v]:
                comp = []
                while True:
                    u = stack.pop()
                    onst.discard(u)
                    comp.append(u)
                    if u == v:
                        break
                out.append(comp)
            if work:
                low[work[-1][0]] = min(low[work[-1][0]], low[v])
    return out


def fair_cycle(nonfinal, succ_ids, succ_lab):
    """A set of nonterminal states a strongly fair run can stay in forever (every action label
    enabled infinitely often is taken infinitely often): refine SCCs by removing states that
    enable an action that always leaves (Emerson-Lei)."""
    todo = [set(nonfinal)]
    loops = 0
    while todo:
        C = todo.pop()
        for comp in sccs(C, succ_ids):
            if len(comp) < 2:
                continue
            loops += 1
            cs = set(comp)
            enabled, internal = set(), set()
            for s in comp:
                for t, lab in zip(succ_ids[s], succ_lab[s]):
                    enabled.add(lab)
                    if t in cs:
                        internal.add(lab)
            bad = enabled - internal
            if not bad:
                return comp, loops
            keep = {s for s in comp if not any(lab in bad for lab in succ_lab[s])}
            if keep:
                todo.append(keep)
    return None, loops


def label_text(S, label):
    if label[0] == 'io':
        return 'IO %s %s' % (label[1], S.cmds[label[3]].label)
    if label[0] in ('ad', 'mr'):
        return 'owner %d polls %s %s@%s' % (label[1], {'ad': 'atomic_deferred_',
                                                       'mr': 'multi_retries_'}[label[0]],
                                            S.cmds[label[2][1]].label, S.shard_names[label[2][2]])
    return 'owner %d %s' % (label[1], ' '.join(str(x) for x in label[2:]) or label[0]) \
        if label[0] not in ('xr', 'od', 'lane', 'long-end') else \
        'owner %d %s%s' % (label[1], {'xr': 'services xshard_retries_', 'od':
                                       'serves ordered_deferred_', 'lane': 'takes lane ',
                                       'long-end': 'ends the long read'}[label[0]],
                           str(label[2]) if label[0] == 'lane' else '')


def describe_state(S, st):
    out = []
    for pid, p in enumerate(st[PAR]):
        d = dict(p)
        keep = {k: v for k, v in d.items() if k not in ('adm',) and v not in (0, '', ())}
        out.append('  %-34s %s' % (S.cmds[pid].label, keep))

    def tl(ts):
        return '[' + ', '.join('%s:%s@%s' % (t[0], S.cmds[t[1]].label.split(':')[0],
                                             S.shard_names[t[2]]) for t in ts) + ']'
    for o in range(S.nowners):
        ln = ' '.join('L%d=%s' % (p, tl(st[LANES][o][p])) for p in range(S.nproducers)
                      if st[LANES][o][p])
        out.append('  owner %d: %s xr=%s ad=%s mr=%s od=%s held=%s busy=%s drv=%s' % (
            o, ln or '-', tl(st[XR][o]), tl(st[AD][o]), tl(st[MR][o]), tl(st[OD][o]),
            tl(st[HELD][o]), st[BUSY][o], st[DRV][o][0]))
    for k, (h, wt, mk, c, r, wa) in enumerate(st[KQ]):
        if h or wt or mk or c or r:
            nm = lambda ps: [S.cmds[q].label.split(':')[0] for q in ps]
            out.append('  key %s: held=%s waiters=%s marks=%s undecided=%s above-M=%s' % (
                S.key_names[k], [(S.cmds[e[0]].label.split(':')[0], e[1], e[2]) for e in h],
                nm([e[0] for e in wt]), [(s, S.cmds[q].label.split(':')[0]) for s, q in mk],
                [(S.cmds[g].label.split(':')[0], ck) for g, ck in c], list(r)))
    out.append('  M=%d brackets=%s' % (st[MW], list(st[BR])))
    return out


def explore(S, engine, driver, variant, limit, keep_traces):
    m = Model(S, engine, driver, variant)
    init = m.initial()
    ids = {init: 0}
    states = [init]
    parent = [(-1, None, ())]
    succ_ids, succ_lab = [], []
    finals, deadlocks, cycles, rank_bad = [], [], [], []
    events, edge_stats, model_errors = collections.Counter(), collections.Counter(), \
        collections.Counter()
    waiting_states = 0
    incomplete = False
    witness = {}   # first state reached through each conflict event (onewave11's witnesses)
    i = 0
    while i < len(states):
        st = states[i]
        succ = m.successors(st)
        out, outl = [], []
        for label, ns, ev in succ:
            for e in ev:
                events[e] += 1
            j = ids.get(ns)
            if j is None:
                if len(states) >= limit:
                    incomplete = True
                    continue
                j = len(states)
                ids[ns] = j
                states.append(ns)
                parent.append((i, label, ev))
            for e in ev:
                if is_conflict(e) and e not in witness and parent[j][0] == i:
                    witness[e] = j
            out.append(j)
            outl.append(label)
        succ_ids.append(out)
        succ_lab.append(outl)
        for e in m.invariant_errors(st):
            model_errors[e] += 1
        if m.final(st):
            finals.append(i)
        else:
            if not succ:
                deadlocks.append(i)
            waiting, edges = m.analyze(st, succ)
            if waiting:
                waiting_states += 1
            cyc = find_cycle(waiting, edges)
            if cyc:
                cycles.append((i, cyc))
            for x, y, why in edges:
                if y in waiting:
                    edge_stats[why] += 1
                    if not m.rank_ok(st, x, y):
                        rank_bad.append((i, x, y, why))
        i += 1
    rev = [[] for _ in states]
    for a, outs in enumerate(succ_ids):
        for b in outs:
            rev[b].append(a)
    good = [False] * len(states)
    todo = list(finals)
    for f in finals:
        good[f] = True
    while todo:
        b = todo.pop()
        for a in rev[b]:
            if not good[a]:
                good[a] = True
                todo.append(a)
    stuck = [a for a in range(len(succ_ids)) if not good[a]]
    finalset = set(finals)
    fair, loops = fair_cycle([a for a in range(len(succ_ids)) if a not in finalset],
                             succ_ids, succ_lab) if not incomplete else (None, 0)

    def trace(j):
        path = []
        while j > 0:
            pj, label, ev = parent[j]
            path.append((label, ev))
            j = pj
        path.reverse()
        return ['%3d. %s%s' % (n, label_text(S, label), ('   [' + ', '.join(ev) + ']') if ev
                               else '') for n, (label, ev) in enumerate(path, 1)]

    conflicts = sum(v for e, v in events.items() if is_conflict(e))
    ov = {e: v for e, v in events.items() if e.startswith('OV:')}
    res = {
        'schedule': S.name, 'family': S.family, 'mode': S.mode, 'long': S.longpos,
        'engine': engine, 'driver': driver, 'variant': variant,
        'states': len(states), 'transitions': sum(len(o) for o in succ_ids),
        'complete': not incomplete, 'finals': len(finals), 'deadlock_states': len(deadlocks),
        'cycle_states': len(cycles), 'stuck_states': len(stuck),
        'fair_nonterminal_cycle': bool(fair), 'repeatable_loops': loops,
        'rank_violations': len(rank_bad), 'waiting_states': waiting_states,
        'conflict_events': conflicts, 'order_violation_events': ov,
        'model_invariant_errors': dict(model_errors), 'events': dict(sorted(events.items())),
        'waits': dict(sorted(edge_stats.items())),
    }
    if keep_traces:
        res['witness_traces'] = {e: trace(j) for e, j in sorted(witness.items())}
        if cycles:
            j, cyc = min(cycles, key=lambda c: len(trace(c[0])))
            st = states[j]
            waiting, edges = m.analyze(st, m.successors(st))
            res['first_cycle'] = {
                'cycle': ['%s waits for %s (%s)' % (S.cmds[a].label, S.cmds[b].label, ', '.join(
                    sorted({why for x, y, why in edges if x == a and y == b})))
                    for a, b in zip(cyc, cyc[1:] + cyc[:1])],
                'trace': trace(j), 'state': describe_state(S, st), 'deadlocked': j in deadlocks}
        elif deadlocks:
            res['first_deadlock'] = {'trace': trace(deadlocks[0]),
                                     'state': describe_state(S, states[deadlocks[0]])}
        if stuck and not cycles and not deadlocks:
            res['first_stuck'] = {'trace': trace(stuck[0]), 'state': describe_state(S, states[stuck[0]])}
        if fair:
            res['fair_cycle'] = {'trace': trace(fair[0]), 'states': len(fair),
                                 'state': describe_state(S, states[fair[0]])}
        if rank_bad:
            j, x, y, why = rank_bad[0]
            res['first_rank_violation'] = {
                'edge': '%s waits for %s (%s)' % (S.cmds[x].label, S.cmds[y].label, why),
                'trace': trace(j), 'state': describe_state(S, states[j])}
    return res


# ---------------------------------------------------------------------------------------------
# Matrix, judge and report
# ---------------------------------------------------------------------------------------------

C1_DRIVERS = ('any', 'anyfree', 'c1', 'v13:0', 'v13:1', 'v13:2', 'v13r:0', 'v13r:1', 'v13r:2')
# (variant, rows it must deadlock on, drivers, engines): derived from the defects before the run
CONTROLS = (
    ('onewave-exec', lambda S: S.mode == 'fused' and S.name.startswith('park-'),
     ('any', 'c1', 'v13:0'), ('default',)),
    ('noreapark', lambda S: S.family == 'onewave11' and any(c.kind == SET for c in S.cmds),
     ('any', 'c1', 'v13:0'), ('default',)),
    ('nowound', lambda S: S.name.startswith('three-party'), ('any', 'c1', 'v13:0'), ('default',)),
    ('brokenage', lambda S: S.name.startswith('three-party') and S.mode == 'fused',
     ('anyfree',), ('default',)),
    ('nof2', lambda S: S.name.startswith('watermark'), ('any', 'c1', 'v13:0'), ('default',)),
    ('nobarrier', lambda S: S.name.startswith('twohop'), ('any', 'c1', 'v13:0'), ('default',)),
)


def jobs_for(rows, engines, drivers, with_controls):
    jobs = []
    for S in rows:
        for e in engines:
            for d in drivers:
                if d == 'anyfree' and S.longpos not in ('hi', 'io2'):
                    continue   # with free sends the long head is just another task
                jobs.append((S.name, e, d, 'c1', True))
    if with_controls:
        for v, applies, drivers_c, engines_c in CONTROLS:
            for S in rows:
                if applies(S):
                    for e in engines_c:
                        for d in drivers_c:
                            jobs.append((S.name, e, d, v, True))
    return jobs


def _job(args):
    sname, engine, driver, variant, traces = args
    S = {s.name: s for s in build_rows()}[sname]
    t0 = time.monotonic()
    keep = traces and (variant != 'c1' or driver in ('any', 'anyfree', 'c1', 'v13:0'))
    res = explore(S, engine, driver, variant, LIMIT, keep)
    res['seconds'] = round(time.monotonic() - t0, 2)
    return res


LIMIT = 1_500_000


def judge(results):
    rows = {s.name: s for s in build_rows()}
    lines, ok = [], True
    c1 = [r for r in results if r['variant'] == 'c1']
    for r in c1:
        bad = []
        if not r['complete']:
            bad.append('INCOMPLETE')
        for key in ('deadlock_states', 'cycle_states', 'stuck_states', 'rank_violations'):
            if r[key]:
                bad.append('%s=%d' % (key, r[key]))
        if r['fair_nonterminal_cycle']:
            bad.append('fair nonterminal cycle')
        if r['order_violation_events']:
            bad.append('order-violation analogue %s' % r['order_violation_events'])
        if r['model_invariant_errors']:
            bad.append('MODEL %s' % r['model_invariant_errors'])
        if not r['conflict_events'] or not r['waiting_states']:
            bad.append('VACUOUS (conflicts %d, waiting states %d)' % (r['conflict_events'],
                                                                     r['waiting_states']))
        if bad:
            ok = False
            lines.append('FAIL c1 %s %s %s: %s' % (r['schedule'], r['engine'], r['driver'],
                                                   '; '.join(bad)))
    by = collections.defaultdict(list)
    for r in c1:
        by[(r['engine'], r['driver'])].append(r)
    for (e, d), rs in sorted(by.items()):
        lines.append('c1 %-8s %-8s %3d runs, %9d states: %s' % (
            e, d, len(rs), sum(r['states'] for r in rs),
            'all pass' if all(not (not r['complete'] or r['deadlock_states'] or r['cycle_states']
                                   or r['stuck_states'] or r['rank_violations'] or
                                   r['fair_nonterminal_cycle'] or r['order_violation_events'] or
                                   r['model_invariant_errors'] or not r['conflict_events'] or
                                   not r['waiting_states']) for r in rs) else 'FAILURES above'))
    for v, applies, drivers_c, engines_c in CONTROLS:
        rs = [r for r in results if r['variant'] == v]
        if not any(r['variant'] != 'c1' for r in results):
            break   # --no-controls
        need = [r for r in rs if r['driver'] == drivers_c[0]]
        found = [r for r in need if r['cycle_states'] or r['deadlock_states'] or r['stuck_states']]
        if len(found) != len(need) or not need:
            ok = False
            miss = sorted({r['schedule'] for r in need} - {r['schedule'] for r in found})
            lines.append('FAIL control %s: %d of %d required rows deadlock under %s; missing %s'
                         % (v, len(found), len(need), drivers_c[0], miss))
        else:
            other = collections.Counter((r['driver'], bool(r['cycle_states'] or
                                                           r['deadlock_states'] or
                                                           r['stuck_states'])) for r in rs)
            lines.append('PASS control %s: %d of %d rows deadlock under %s; other drivers %s' % (
                v, len(found), len(need), drivers_c[0], dict(other)))
    return {'pass': ok, 'lines': lines}


def summary_text(results, verdict):
    out = ['W12 claim-liveness model, revision 2: results', '']
    out.append('%-34s %-8s %-8s %-12s %8s %9s %5s %4s %4s %4s %4s %4s %5s %4s' % (
        'row', 'engine', 'driver', 'variant', 'states', 'trans', 'final', 'dead', 'cyc', 'stuck',
        'fair', 'rank', 'confl', 'OV'))
    for r in sorted(results, key=lambda r: (r['variant'] != 'c1', r['variant'], r['schedule'],
                                            r['engine'], r['driver'])):
        out.append('%-34s %-8s %-8s %-12s %8d %9d %5d %4d %4d %4d %4s %4d %5d %4d%s' % (
            r['schedule'], r['engine'], r['driver'], r['variant'], r['states'], r['transitions'],
            r['finals'], r['deadlock_states'], r['cycle_states'], r['stuck_states'],
            'yes' if r['fair_nonterminal_cycle'] else '-', r['rank_violations'],
            r['conflict_events'], sum(r['order_violation_events'].values()),
            '' if r['complete'] else ' INCOMPLETE'))
    out += ['', 'Verdict:'] + verdict['lines'] + ['', 'PASS' if verdict['pass'] else 'FAIL', '']
    # onewave11's witnesses under c1's own driver at its own geometry (long head on the busy
    # owner's highest lane): the shortest trace to each conflict the live test asserts
    want = ('W:refused-by-started-claim', 'E:dispatch-park-behind-own-connection',
            'E:own-undecided-park', 'G:refused-by-claim', 'wound', 'place-wait')
    for r in results:
        if r['variant'] == 'c1' and r['driver'] == 'c1' and r['engine'] == 'default' and \
                r['family'] == 'onewave11' and r['long'] in ('hi', 'io2'):
            for e in want:
                if e in r.get('witness_traces', {}):
                    out.append('=== witness %s: %s (c1 driver, default engine)' % (e, r['schedule']))
                    out += ['  ' + l for l in r['witness_traces'][e]]
                    out.append('')
    for r in results:
        for key in ('first_cycle', 'first_deadlock', 'first_stuck', 'fair_cycle',
                    'first_rank_violation'):
            if key in r:
                out.append('=== %s: %s %s %s %s' % (key, r['schedule'], r['engine'],
                                                    r['driver'], r['variant']))
                x = r[key]
                for sub in ('cycle', 'edge'):
                    if sub in x:
                        out += ['  ' + l for l in (x[sub] if isinstance(x[sub], list) else
                                                   [x[sub]])]
                out.append('  trace:')
                out += ['  ' + l for l in x['trace']]
                out.append('  state:')
                out += ['  ' + l for l in x['state']]
                out.append('')
    return '\n'.join(out) + '\n'


def main(argv=None):
    global LIMIT
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--rows', default='all', help="'all' or comma-separated name prefixes")
    ap.add_argument('--engines', default='default,strict')
    ap.add_argument('--drivers', default=','.join(C1_DRIVERS))
    ap.add_argument('--no-controls', action='store_true')
    ap.add_argument('--limit', type=int, default=LIMIT, help='state limit per run')
    ap.add_argument('--jobs', type=int, default=len(os.sched_getaffinity(0)))
    ap.add_argument('--out', help='directory for results.json and summary.txt')
    ap.add_argument('--list', action='store_true', help='print the rows and exit')
    a = ap.parse_args(argv)
    LIMIT = a.limit
    rows = build_rows()
    if a.rows != 'all':
        rows = [s for s in rows if any(s.name.startswith(x) for x in a.rows.split(','))]
    if a.list:
        print(json.dumps([s.describe() for s in rows], indent=1))
        return 0
    jobs = jobs_for(rows, a.engines.split(','), a.drivers.split(','), not a.no_controls)
    t0 = time.monotonic()
    results = []
    with concurrent.futures.ProcessPoolExecutor(max_workers=a.jobs,
                                                initializer=_set_limit, initargs=(LIMIT,)) as pool:
        for res in pool.map(_job, jobs, chunksize=1):
            results.append(res)
            print('%-34s %-8s %-8s %-12s states %8d final %5d dead %4d cyc %4d stuck %4d fair %s '
                  'rank %4d confl %5d OV %d%s' % (
                      res['schedule'], res['engine'], res['driver'], res['variant'],
                      res['states'], res['finals'], res['deadlock_states'], res['cycle_states'],
                      res['stuck_states'], 'Y' if res['fair_nonterminal_cycle'] else '-',
                      res['rank_violations'], res['conflict_events'],
                      sum(res['order_violation_events'].values()),
                      '' if res['complete'] else ' INCOMPLETE'), flush=True)
    verdict = judge(results)
    print('\n'.join(verdict['lines']))
    print('elapsed %.1f s, %d runs, %d states' % (time.monotonic() - t0, len(results),
                                                  sum(r['states'] for r in results)))
    if a.out:
        os.makedirs(a.out, exist_ok=True)
        meta = {'model': 'tests/claimlive_model.py',
                'model_sha256': hashlib.sha256(open(__file__, 'rb').read()).hexdigest(),
                'argv': sys.argv[1:] if argv is None else argv, 'limit': LIMIT,
                'rows': [s.describe() for s in rows], 'variants': VARIANTS,
                'verdict': verdict}
        with open(os.path.join(a.out, 'results.json'), 'w') as f:
            json.dump({'meta': meta, 'runs': results}, f, indent=1, sort_keys=True)
        with open(os.path.join(a.out, 'summary.txt'), 'w') as f:
            f.write(summary_text(results, verdict))
    return 0 if verdict['pass'] else 1


def _set_limit(n):
    global LIMIT
    LIMIT = n


if __name__ == '__main__':
    sys.exit(main())
