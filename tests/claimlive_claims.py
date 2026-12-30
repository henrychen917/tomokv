#!/usr/bin/env python3
"""Claims card: W12's claim-liveness model with the c1 rules it left out, and E.X04.

The pin includes the updated links in the W12 revision 2 docstring at 58c5a5d3ba. This file
subclasses its Model and reuses its explorer and its checks: D no deadlock, L the end is reachable
from every state, F no fair nonterminal cycle, C no wait cycle, Y every wait descends the rank,
O no order-violation analogue, M model self-checks, V conflict and wait reachable. Fused rows only.

Rules added. Each names its code and the variant that removes it:
  watch-claims  an EXEC places its WATCHed keys as claims (prepare_claims, multi.inc)
                removed by watch-unplaced
  nx-barrier    an atomic MSETNX is dispatched alone on its connection (txn_group_prepare sets
                state.barrier)                                     removed by nx-nobarrier
  broad-exec    MULTI and EXEC wait for every older command of the connection (broad_order.h)
                removed by exec-nobroad; nx-overtaken removes both
  first EXEC    when IO sees every older command done, only the first attempt may place on
                arrival (multi_first_visit). onewave-exec removes both prefix checks, so its
                owner can hold a claim that an older command still needs.
  listing       E.X04: a unit refused by a blind group lists its keys until it has placed every
                claim, and an MSET dispatched on a listed key is a claimed write: dispatched alone,
                arrival, placement by age, install, and no blind scan
                removed by refusal-unlisted
  first-visit   the first attempt of an atomic MSETNX, DEL or UNLINK places its claims, reads and
                writes in its first visit, without the round of arrivals. A blind group that has yet
                to install elsewhere (it can wait there for these claims) makes the unit give up
                and come back with that round (txn_group_arrive)
                removed by arrive-first; crossing-waits waits for such a group instead
  own-first     a write that an undecided group of its own connection holds up does not ask the line of
                its key, so it leaves no mark there (xshard_task_should_defer)
                removed by held-marks
  passing       a parked command gets a look although an older one of its connection has to go on
                waiting for another key (ExLoop::look_at_parked). In strict order a connection's order
                covers all keys               removed by oldest-only; part-unpassed is the half of it that
                misses an older one that is a part of a group, which is asked for claims only when it runs
W12 had no write behind a blind group of its own connection. In the default order such a write carries the
hazard bit from its dispatch, so its first look is already one that can park it, and that look sets its mark.
In strict order every write that is no barrier waits for the one before it in its connection, a blind MSET
as well as a SET (order::publish_nb, strict_gate_or_park); W12's gate knew SETs only.
W12's six controls run with these rules on. onewave-exec and nobarrier need an EXEC behind an
unfinished older command of its own connection, so those two also drop broad-exec. For the same
reason noreapark cannot fail on the park-set rows, which W12 included: broad-exec already prevents
that deadlock (without it these rows give W12's exact counts). suffix-lost is the control W12 asked
for: a refusal inside a batch loses the tasks gathered behind it.

Rows added:
  blind-*        a unit on a hot key beside two endless MSET flows on it, whose second keys live on
                 different owners (E.X04); the run ends when the unit is done
  claimed-flow   an MSET beside two endless MSETNX flows on its key: a claimed write is not starved
  del-*          a DEL (to the claims the same as an MSETNX) beside another DEL, an EXEC, a script, a blind
                 MSET, plain writers, a WATCH and an open bracket, both orientations of the busy owner
  passed-*       a pipeline whose first command waits for a unit that waits for the mark of its last one
  own-group      a pipeline of a MSET and a write on one of its keys, beside two claimed MSETs
  pop-*          a pop from two or three keys beside another one with the keys the other way round, an EXEC, a
                 script, a COPY, a DEL, MSETs and plain writers. What it finds is part of the row, one letter per key:
                 E empty, T there, M there but gone when it takes, V there but gone when its claims stand,
                 A empty at first and there when its claims stand. The model has no values, so all of them are tried
  claimed-mix    a unit, MSETs of two connections and a plain writer on one key, finite; too large
                 for every send order, which claimed-free explores with one MSET less
  eval-eval-*    two scripts and a plain writer, both orientations of the busy owner
  *-swap         twohop-exec and park-set with the two connections' lanes exchanged, for the runs
                 whose round never meets the conflict on W12's own lanes

--random N explores N random small rows of pipelines instead, in every order, and the same rows without
the last two rules, to show that such rows meet what the rules prevent.

  taskset -c <cpus> python3 tests/claimlive_claims.py --out build/v13claims/claims
"""
from __future__ import annotations

import argparse
import collections
import concurrent.futures
import hashlib
import itertools
import json
import os
import random
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import claimlive_model as W12  # noqa: E402
from claimlive_model import (ACTIVE, BARRIER, BR, CLEAR, CLOCK, COMPLETING, CROSSING,  # noqa: E402
                             DECIDED, DONE, EVAL,
                             EXEC, EXECUTING, IDLE, KQ, LONG, MSET, MW, N2, NXT, OEVAL, PAR,
                             PLACING, SET, TICK, TOB, W, WATCH, WOUNDED, bit, freeze_party)

W12_SHA256 = '09a8332316e13156a4b0372628e5ab663bce1585ba9bebec4065fa1ab82172a6'
CLAIMS = 'claims'
POP = 'POP'
FINDS = ('EE', 'ET', 'EM', 'EV', 'EA', 'AE', 'TE', 'ME', 'VE')
RULES = ('watch-claims', 'nx-barrier', 'broad-exec', 'listing', 'first-visit', 'own-first', 'passing')
OFF = {  # variant: the added rules it removes
    CLAIMS: (), 'watch-unplaced': ('watch-claims',), 'nx-nobarrier': ('nx-barrier',),
    'exec-nobroad': ('broad-exec',), 'nx-overtaken': ('nx-barrier', 'broad-exec'),
    'refusal-unlisted': ('listing',), 'suffix-lost': (), 'arrive-first': ('first-visit',),
    'crossing-waits': (), 'held-marks': ('own-first',), 'oldest-only': ('passing',), 'part-unpassed': (),
    'no-line-rules': ('own-first', 'passing'), 'pop-waits': (), 'pop-stays-light': (),
    'onewave-exec': ('broad-exec',), 'nobarrier': ('broad-exec',),
    'noreapark': (), 'nowound': (), 'brokenage': (), 'nof2': (),
}
EVENTS = ('M:claimed', 'M:restart', 'U:listed', 'W:marked-at-a-look', 'Q:gave-up', 'Q:blind-restart', 'POP:restart')


class ClaimsModel(W12.Model):
    def __init__(self, S, engine, driver, variant):
        super().__init__(S, engine, driver, variant if variant in W12.VARIANTS else 'c1')
        self.variant = variant
        self.on = {r: r not in OFF[variant] for r in RULES}
        self.loops = getattr(S, 'loops', frozenset())
        if self.on['watch-claims']:
            for c in S.cmds:
                if c.kind == EXEC:
                    c.claims_at = {s: c.claims_at[s] + tuple(
                        (k, 'R') for k in c.watch_at[s] if k not in c.w + c.r) for s in c.shards}

    # ---------------- parties ----------------
    def party(self, cmd):
        d = W12.new_party(cmd)
        if cmd.kind == MSET:   # blind (cl 0) or claimed (cl 1)
            d.update(cl=0, age=0, att=0, ph=PLACING, plc=0, arr=0, sdone=0, live=0, retry=0, prev=-1)
        elif cmd.kind in (EXEC, EVAL, OEVAL, TOB):
            d.update(ls=0)
        elif cmd.kind == POP:  # wave 0: the first owner alone, 1: the others, 2: the one that takes, or all to put down
            d.update(age=0, att=0, ph=PLACING, plc=0, arr=0, live=0, retry=0, ls=0,
                     wave=0, seen=0, emp=0, there=0, sel=-1, took=0, cl=())
        return d

    def initial(self):
        st = super().initial()
        return st[:PAR] + (tuple(freeze_party(self.party(c)) for c in self.S.cmds),) + st[PAR + 1:]

    def claimed(self, w, pid):
        return self.kind[pid] == POP or (self.kind[pid] == MSET and w.par[pid]['cl'])

    def age(self, w, pid):
        return w.par[pid]['age'] if self.claimed(w, pid) else super().age(w, pid)

    def listed(self, par, pid):
        keys = set(self.S.cmds[pid].keys)
        return any(p.get('ls') and p['st'] == ACTIVE and keys & set(self.S.cmds[q].keys)
                   for q, p in enumerate(par))

    # ---------------- MSETNX, DEL, UNLINK ----------------
    def x_T(self, w, o, task):
        p = w.par[task[1]]
        if self.on['first-visit'] and p['att'] == 1 and p['ph'] != WOUNDED:
            p['arr'] = self.S.cmds[task[1]].mask  # nobody waits for the others to arrive
        return super().x_T(w, o, task)

    # ---------------- plain writes of a pipeline ----------------
    def line_refuses(self, w, pid):
        """xshard_task_should_defer for a plain write with the hazard bit."""
        p = w.par[pid]
        k = self.S.cmds[pid].w[0]
        own = [('writer:own-undecided', g) for g in self.own_undecided_key(w, pid, k)]
        if own and self.on['own-first']:
            w.why += own
            return True
        refs = self.writer_refusers(w, pid, k) if self.repark else []
        if refs:
            if not p['stamp']:
                w.clock += 1
                p['stamp'] = w.clock
            if self.own_stamp(w, pid, k) == W12.INF:
                self.mark(w, k, p['stamp'], pid)
                w.ev.append('W:marked-at-a-look')
            self.writer_check(w, k, p['stamp'])
        w.why += refs + own
        return bool(refs or own)

    def gated(self, w, task):
        """Strict order: the write before this one in its connection is not performed yet."""
        p = w.par[task[1]]
        if not self.strict or task[0] not in ('W', 'G') or p['prev'] < 0 or \
                w.par[p['prev']]['st'] == DONE:
            return False
        w.why.append(('strict:G', p['prev']))
        return True

    def x_G(self, w, o, task):
        if self.gated(w, task):
            w.ev.append('strict:G-defer')
            return 'ad'
        return super().x_G(w, o, task)

    def ad_blocked(self, w, o, task):
        if task[0] != 'W' or self.strict:
            return self.gated(w, task) or super().ad_blocked(w, o, task)
        behind = self.parked_preds(w, o, task)
        w.why += [('dispatch-park', q) for q in behind]
        return bool(behind) or (bool(w.par[task[1]]['hz']) and self.line_refuses(w, task[1]))

    def x_W(self, w, o, task):
        p = w.par[task[1]]
        if self.strict or not p['hz'] or self.parked_preds(w, o, task):
            return super().x_W(w, o, task)
        if self.line_refuses(w, task[1]):
            return 'ad'
        p['hz'] = 0   # nobody refuses it: the rest is W12's
        where = super().x_W(w, o, task)
        p['hz'] = 1
        return where

    def oldest_ad(self, st, o):
        """The parked tasks that get a look."""
        oldest = super().oldest_ad(st, o)
        if self.strict or not self.on['passing']:
            return oldest
        if self.variant != 'part-unpassed':
            return list(st[W12.AD][o])
        led = {self.S.cmds[t[1]].conn for t in oldest if t[0] == 'W'}
        return [t for t in st[W12.AD][o] if t in oldest or self.S.cmds[t[1]].conn in led]

    def internal_moves(self, st, o):
        out = super().internal_moves(st, o)
        for t in self.oldest_ad(st, o):   # a look that sets a mark is a step, though the write waits on
            if t[0] == 'W' and not self.strict:
                w = W12.Work.thaw(st)
                if self.ad_blocked(w, o, t) and w.freeze() != st:
                    out.append((('ad', o, t), w))
        return out

    # ---------------- E.X04, the owner's half ----------------
    def blind_scan(self, w, pid, s):
        res = super().blind_scan(w, pid, s)
        if self.variant == 'crossing-waits' and self.kind[pid] == TOB and res == CROSSING:
            res = COMPLETING
        if res != CLEAR and self.on['listing'] and not w.par[pid]['ls']:
            w.par[pid]['ls'] = 1
            w.ev.append('U:listed')
        return res

    # ---------------- pops from the first of several keys (txn_pop.inc) ----------------
    def q_there(self, p, cmd, i, stands):
        f = cmd.finds[i]
        if p['att'] > 1:   # the others have finished with it
            return f in 'TMA'
        return f in ('TMA' if stands else 'TMV')

    def q_free(self, p, here, i):
        return all(j in here or p['emp'] & bit(j) for j in range(i))

    def q_take(self, w, pid, i):
        p = w.par[pid]
        if p['wave'] < 2 and p['att'] == 1:
            if p['ph'] != PLACING:
                return
            p['ph'] = EXECUTING
        if self.S.cmds[pid].finds[i] == 'M' and p['att'] == 1:
            return self.q_give_up(w, pid, 'Q:gave-up')
        p['took'], p['sel'] = 1, i

    def q_give_up(self, w, pid, what):
        w.par[pid]['ph'] = WOUNDED   # nothing has been written
        self.kill_unit(w, pid)
        w.ev.append(what)

    def q_first(self, w, pid, s, here):
        """Before the first claim. True: it has taken, without any claim."""
        p, cmd = w.par[pid], self.S.cmds[pid]
        there = next((i for i in here if self.q_there(p, cmd, i, False)), None)
        before = [i for i in here if there is None or i < there]
        claims = [(cmd.w[i], 'R') for i in before]
        settled = not any(h != pid and m == 'W' for k, _ in claims for h, m, _ in w.kq[k][0])
        if there is not None and settled and self.q_free(p, here, there):
            if self.group_refusers(w, pid, s, [cmd.w[there]]):
                claims.append((cmd.w[there], 'W'))
            else:
                cmd.claims_at = {s: claims}
                if super().blind_scan(w, pid, s) == CLEAR:
                    self.q_take(w, pid, there)
                    return True
        p['cl'] = tuple(sorted(p['cl'] + ((s, tuple(claims)),)))
        p['seen'] |= bit(s)
        return False

    def x_Q(self, w, o, task):
        _, pid, s = task
        p, cmd = w.par[pid], self.S.cmds[pid]
        light = p['att'] == 1
        here = [i for i, k in enumerate(cmd.w) if self.S.key_shard[k] == s]
        if p['ph'] == WOUNDED or p['took']:
            return self.q_left(w, o, pid)
        if p['wave'] == 2:
            if p['sel'] >= 0:
                refused = self.group_refusers(w, pid, s, [cmd.w[p['sel']]]) if light else []
                if refused and self.variant == 'pop-waits':
                    w.why += refused
                    return 'ad'
                if refused:
                    self.q_give_up(w, pid, 'Q:gave-up')
                else:
                    self.q_take(w, pid, p['sel'])
            return self.q_left(w, o, pid)
        if not light:
            claims = tuple((k, 'W') for k in cmd.w_at[s])
            cmd.claims_at = {s: claims}
            if self.on['first-visit'] and p['att'] == 2:
                p['arr'] = cmd.mask
            if not p['arr'] & bit(s):
                if self.blind_scan(w, pid, s) != CLEAR:
                    return 'ad'
                p['arr'] |= bit(s)
            if p['arr'] != cmd.mask:
                w.why.append(('group:arrival', None))
                return 'ad'
        else:
            if not p['seen'] & bit(s) and self.q_first(w, pid, s, here):
                return self.q_left(w, o, pid)
            claims = dict(p['cl'])[s]
            cmd.claims_at = {s: claims}
        if not p['plc'] & bit(s):
            if claims:
                b = self.blind_scan(w, pid, s)
                if b == COMPLETING:
                    return 'ad'
                if b == CROSSING:
                    self.q_give_up(w, pid, 'Q:blind-restart')
                    return self.q_left(w, o, pid)
                if not self.place_unit(w, pid, s):
                    return 'ad'
            p['plc'] |= bit(s)
            if not light and p['plc'] == cmd.mask:
                p['ph'] = EXECUTING
        if not self.touch(w, pid, [k for k, _ in claims], m_wait=True):
            return 'ad'
        there = None
        for i in here:
            if self.q_there(p, cmd, i, True):
                there = i
                break
            if light and cmd.w[i] not in [k for k, _ in claims]:
                self.q_give_up(w, pid, 'Q:gave-up')
                return self.q_left(w, o, pid)
            p['emp'] |= bit(i)
        if there is not None:
            p['there'] |= bit(there)
            if light and self.q_free(p, here, there) and not self.group_refusers(w, pid, s, [cmd.w[there]]):
                self.q_take(w, pid, there)
        return self.q_left(w, o, pid)

    def q_left(self, w, o, pid):
        """pop_complete: the last visit of a wave goes on with the command."""
        p, cmd = w.par[pid], self.S.cmds[pid]
        p['live'] -= 1
        if p['live']:
            return 'done'
        if p['ph'] == WOUNDED:
            p['retry'] = 1
            return 'done'
        home = self.S.key_shard
        if not p['took'] and p['wave'] < 2:
            if p['att'] == 1 and p['wave'] == 0 and len(cmd.shards) > 1:
                p['wave'], to = 1, cmd.shards[1:]
            else:
                p['wave'], p['ph'] = 2, EXECUTING
                full = [i for i in range(len(cmd.w)) if p['there'] & bit(i)]
                p['sel'] = full[0] if full else -1
                to = (home[cmd.w[full[0]]],) if full else cmd.shards
            p['live'] = len(to)
            for s in to:
                w.lanes[self.S.shard_owner[s]][o].append(('Q', pid, s))
            return 'done'
        p['ph'] = DECIDED
        self.kill_unit(w, pid)
        if p['took']:
            self.commit_keys(w, pid, [cmd.w[p['sel']]])
        p['st'] = DONE
        return 'done'

    def exec_task(self, w, o, task):
        where = super().exec_task(w, o, task)
        pid = task[1]
        p = w.par[pid]
        if p.get('ls') and p['ph'] in (EXECUTING, DECIDED):
            p['ls'] = 0   # every claim is placed; held claims keep blind groups out
        cmd = self.S.cmds[pid]
        if p['st'] == DONE and cmd.conn in self.loops:
            w.par[pid] = self.party(cmd)   # the flow sends its command again
            w.nxt[cmd.conn] = 0
        return where

    def x_M(self, w, o, task):
        """A claimed MSET (txn_group_ready with txn_claimed_write): MSETNX's path without the blind
        scans, the existence probe and the touch."""
        _, pid, s = task
        cmd = self.S.cmds[pid]
        p = w.par[pid]
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return 'ad'
        if p['ph'] == WOUNDED:
            return self.tob_done(w, pid)
        p['arr'] |= bit(s)
        if p['arr'] != cmd.mask:
            w.why.append(('group:arrival', None))
            return 'ad'
        if not self.place_unit(w, pid, s):
            return 'ad'
        p['plc'] |= bit(s)
        if p['plc'] == cmd.mask:
            p['ph'] = EXECUTING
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

    def writer_check(self, w, k, stamp):
        super().writer_check(w, k, stamp)
        for h, hm, ek in w.kq[k][0]:
            if self.claimed(w, h) and w.par[h]['age'] > stamp:
                w.ev.append('OV:writer-check')

    def exec_batch_task(self, w, o, rest, idle, cont):
        if self.variant != 'suffix-lost':
            return super().exec_batch_task(w, o, rest, idle, cont)
        where = self.run(w, o, rest[0], 'batch')
        w.drv[o] = idle if where == 'xr' else cont(tuple(rest[1:]))
        return where

    # ---------------- IO ----------------
    def alone(self, pid, p):
        """Dispatched only at an empty ROB, and nothing younger is dispatched beside it."""
        k = self.kind[pid]
        return (self.barrier and k in BARRIER) or (k == TOB and self.on['nx-barrier']) or \
            (k == MSET and p['cl']) or k == POP

    def io_actions(self, st):
        S = self.S
        out = []
        nxt = st[NXT]
        P = [dict(x) for x in st[PAR]]
        for c in range(len(nxt)):
            n = nxt[c]
            if n == len(S.conn_cmds[c]):
                continue
            if self.dkind != 'anyfree' and not self.loops and \
                    any(nxt[d] < len(S.conn_cmds[d]) for d in range(c)):
                break  # as W12: the sends are ordered, except beside an endless flow
            pid = S.conn_cmds[c][n]
            k = self.kind[pid]
            pending = [q for q in S.conn_cmds[c][:n] if P[q]['st'] != DONE]
            if any(self.alone(q, P[q]) or self.kind[q] == EXEC for q in pending):
                continue
            if pending and (k == EVAL or self.alone(pid, P[pid]) or
                            (k == EXEC and self.on['broad-exec']) or
                            (k == MSET and self.listed(P, pid))):
                continue
            if k == EXEC and any(self.kind[q] == WATCH for q in pending):
                continue
            out.append(('dispatch', c, pid))
        for act in super().io_actions(st):
            if act[0] != 'dispatch':
                out.append(act)
        for pid, p in enumerate(P):
            if self.kind[pid] in (MSET, POP) and p['st'] == ACTIVE and p['retry']:
                out.append(('retry', None, pid))
        return out

    def do_io(self, w, act):
        kind, c, pid = act
        cmd = self.S.cmds[pid]
        p = w.par[pid]
        if self.kind[pid] == SET and not self.strict:   # Op::atomic_hazard, from has_atomic_group_io
            p['hz'] = int(any(self.kind[q] == MSET and w.par[q]['st'] != DONE
                              for q in self.S.conn_cmds[c][:cmd.idx]))
        if self.kind[pid] == SET:
            super().do_io(w, act)
            p['prev'] = self.write_before(w, cmd)
            return
        if self.kind[pid] not in (MSET, POP):
            super().do_io(w, act)
            if kind == 'dispatch' and cmd.kind == EXEC and cmd.w and len(cmd.shards) > 1 and all(
                    w.par[q]['st'] == DONE for q in self.S.conn_cmds[c][:cmd.idx]):
                p['arr'] = cmd.mask  # the placement scan remains. A retry starts with arr=0.
            return
        io = self.S.conn_io[cmd.conn]
        n = len(cmd.shards)
        if self.kind[pid] == POP:
            fresh = kind != 'retry'
            if fresh:
                w.nxt[c] += 1
                w.clock += 1
                p.update(st=ACTIVE, adm=w.clock, age=w.clock)
            else:
                w.ev.append('POP:restart')
            light = fresh or self.variant == 'pop-stays-light'
            to = cmd.shards[:1] if light and not cmd.at_once else cmd.shards
            p.update(att=1 if light else min(p['att'] + 1, 3), ph=PLACING, plc=0, arr=0, live=len(to), retry=0,
                     wave=int(cmd.at_once), seen=0, emp=0, there=0, sel=-1, took=0, cl=())
            for s in to:
                w.lanes[self.S.shard_owner[s]][io].append(('Q', pid, s))
            return
        if kind == 'retry':
            w.ev.append('M:restart')
            p.update(att=2, ph=PLACING, plc=0, arr=0, sdone=0, live=n, retry=0)
            self.post(w, pid, 'M', io)
            return
        w.nxt[c] += 1
        w.clock += 1
        p.update(st=ACTIVE, adm=w.clock)
        if self.listed(w.par, pid):
            w.ev.append('M:claimed')
            p.update(cl=1, age=w.clock, att=1, live=n)
            self.post(w, pid, 'M', io)
        else:
            p['prev'] = self.write_before(w, cmd)
            self.post(w, pid, 'G', io)

    def write_before(self, w, cmd):
        open_ones = [q for q in self.S.conn_cmds[cmd.conn][:cmd.idx] if w.par[q]['st'] != DONE and
                     (self.kind[q] == SET or (self.kind[q] == MSET and not w.par[q]['cl']))]
        return open_ones[-1] if self.strict and open_ones else -1

    # ---------------- endless flows: the end, and a finite state space ----------------
    def final(self, st):
        return all(dict(p)['st'] == DONE for c, p in zip(self.S.cmds, st[PAR])
                   if c.conn not in self.loops)

    def successors(self, st):
        if not self.loops:
            return super().successors(st)
        if self.final(st):
            return []
        out = []
        for label, ns, ev in super().successors(st):
            ns = self.canonical(ns)
            if ns != st:
                out.append((label, ns, ev))
        return out

    def canonical(self, st):
        """Only the order of ages and stamps matters, and tickets only while a bracket is open."""
        par = [dict(p) for p in st[PAR]]
        times = {0}
        for p in par:
            p['adm'] = 0
            times.update(p[f] for f in ('age', 'stamp') if f in p)
        for q in st[KQ]:
            times.update(stamp for stamp, _ in q[2])
        rank = {t: i for i, t in enumerate(sorted(times))}
        for p in par:
            for f in ('age', 'stamp'):
                if f in p:
                    p[f] = rank[p[f]]
        kq = tuple((h, wt, tuple((rank[t], x) for t, x in mk), c, r, wa)
                   for h, wt, mk, c, r, wa in st[KQ])
        out = list(st)
        out[CLOCK], out[PAR], out[KQ] = len(rank) - 1, tuple(freeze_party(p) for p in par), kq
        if not st[BR]:
            out[TICK] = out[MW] = 0
        return tuple(out)

    # ---------------- checks ----------------
    def rank_ok(self, st, x, y):
        """Who stands in a line of a key (rank 1) waits for older ones there and for open brackets
        (rank 0) only. Of two that do not, one waits for the other if that is an older command of its
        connection, or if a unit that holds nothing waits for a blind group. W12's rows never had two
        commands of one connection there."""
        if self.rank(st, x)[0] <= 1 or self.rank(st, y)[0] <= 1:
            return super().rank_ok(st, x, y)
        a, b = self.S.cmds[x], self.S.cmds[y]
        return (a.conn == b.conn and a.idx > b.idx) or \
            (self.kind[x] not in (SET, LONG, MSET) and self.kind[y] == MSET)

    def invariant_errors(self, st):
        errs = super().invariant_errors(st)
        S = self.S
        for pid, pt in enumerate(st[PAR]):
            d = dict(pt)
            if self.kind[pid] == POP and d['st'] == ACTIVE:
                # The proof's sentence: while the unit lives, a key that it has found empty is claimed. An owner that
                # takes has just looked at the keys before it here (they are its own, nobody else is there).
                held = {k: m for k, q in enumerate(st[KQ]) for g, m, _ in q[0] if g == pid}
                if d['ph'] in (PLACING, EXECUTING) and not d['took'] and \
                        any(d['emp'] & bit(i) and k not in held for i, k in enumerate(S.cmds[pid].w)):
                    errs.append('a pop has found a key empty and does not hold it')
                if d['ph'] == WOUNDED and (held or any(e[0] == pid for q in st[KQ] for e in q[1])):
                    errs.append('a pop gave up but still holds or waits')
                continue
            if self.kind[pid] != MSET or not d['cl'] or d['st'] != ACTIVE:
                continue
            held = {k for k, q in enumerate(st[KQ]) if any(e[0] == pid for e in q[0])}
            waits = {k for k, q in enumerate(st[KQ]) if any(e[0] == pid for e in q[1])}
            if d['ph'] == EXECUTING and not set(S.cmds[pid].w) <= held:
                errs.append('a claimed write executes without every claim')
            if d['ph'] in (WOUNDED, DECIDED) and (held or waits):
                errs.append('a claimed write %s but still holds or waits' % d['ph'])
            if any(e == (pid, 'G') for q in st[KQ] for e in q[3]):
                errs.append('a claimed write left a blind candidate')
        return errs


# ---------------------------------------------------------------------------------------------
# Rows
# ---------------------------------------------------------------------------------------------


def build_rows():
    lo, mid, hi = 0, 1, 2
    positions = (('hi', hi), ('mid', mid), ('lo', lo))
    rows = [s for s in W12.build_rows() if s.mode == 'fused']

    def with_long(name, shards, conns, busy, family, notes):
        for pos, io in positions:
            sh = dict(shards)
            sh['s_long'] = (busy, ['big'])
            rows.append(W12.Sched('%s-fused-long@%s' % (name, pos), 'fused', 3, 3, sh,
                                  [('L', io, [(LONG, {'r': ['big']})])] + conns, busy,
                                  'claims card', family, pos, notes))

    def plain(name, shards, conns, loops, notes):
        S = W12.Sched(name, 'fused', 3, 3, shards, conns, hi, 'claims card', 'blind', '-', notes)
        S.loops = frozenset(loops)
        rows.append(S)

    for ta in (lo, mid):
        with_long('eval-eval-a=%d' % ta, {'s_a': (ta, ['a']), 's_b': (hi, ['b'])},
                  [('X', mid, [(EVAL, W('a', 'b'))]), ('U', lo, [(EVAL, W('a', 'b'))]),
                   ('W', lo, [(SET, W('b'))])], hi, 'orientation', 'EVAL/EVAL/SET')
        ab = {'s_a': (ta, ['a']), 's_b': (hi, ['b'])}
        with_long('del-script-a=%d' % ta, ab,
                  [('X', mid, [(TOB, W('a', 'b'))]), ('U', lo, [(EVAL, W('a', 'b'))]),
                   ('W', lo, [(SET, W('b'))])], hi, 'delete', 'DEL/EVAL/SET')
        with_long('del-exec-a=%d' % ta, ab,
                  [('X', mid, [(TOB, W('a', 'b'))]), ('U', lo, [(EXEC, W('a', 'b'))]),
                   ('M', lo, [(MSET, W('a', 'b'))])], hi, 'delete', 'DEL/EXEC/MSET')
        with_long('del-del-a=%d' % ta, ab,
                  [('X', mid, [(TOB, W('a', 'b'))]), ('U', lo, [(TOB, W('b', 'a'))]),
                   ('M', hi, [(MSET, W('a', 'b'))])], hi, 'delete', 'DEL/DEL/MSET')
        with_long('del-writers-a=%d' % ta, ab,
                  [('X', mid, [(TOB, W('a', 'b'))]), ('M', hi, [(MSET, W('b', 'a'))]),
                   ('W', lo, [(SET, W('b')), (SET, W('a'))])], hi, 'delete', 'DEL/MSET/SET SET')
    with_long('del-watch', {'s_ga': (hi, ['ga']), 's_ex': (lo, ['ex'])},
              [('C1', mid, [(WATCH, {'watch': ['ex']}), (EXEC, {'w': ['ga'], 'watch': ['ex']})]),
               ('C2', lo, [(TOB, W('ga', 'ex'))])], hi, 'delete', 'WATCH, EXEC and DEL')
    with_long('del-watermark', {'s_k': (hi, ['k']), 's_k2': (lo, ['k2'])},
              [('O', mid, [(OEVAL, W('k2'))]), ('D', lo, [(SET, W('k'))]),
               ('X', lo, [(TOB, W('k', 'k2'))])], hi, 'delete', 'DEL waits for an open bracket')
    with_long('twohop-exec-swap', {'s_ga': (hi, ['ga']), 's_ex': (lo, ['ex', 'eb'])},
              [('C1', lo, [(N2, W('ga', 'ex')), (EXEC, W('ex', 'eb'))]),
               ('C2', mid, [(EVAL, W('ga', 'ex'))])], hi, 'swap',
              'the script on the lane a rotated round serves first')
    for wa1, wa2 in ((hi, lo), (hi, mid)):
        with_long('park-set-A2=%d-swap' % wa2, {'s_ga': (wa1, ['ga', 'eb']), 's_ex': (wa2, ['ex'])},
                  [('C1', lo, [(SET, W('ga')), (EXEC, W('ex', 'eb'))]),
                   ('C2', mid, [(EVAL, W('ga', 'ex'))])], wa1, 'swap',
                  'the script on the lane a rotated round serves first')
    hot = {'s_hot': (hi, ['hot']), 's_lo': (lo, ['other', 'f1']), 's_mid': (mid, ['f2'])}
    flows = [('F1', lo, [(MSET, W('hot', 'f1'))]), ('F2', hi, [(MSET, W('hot', 'f2'))])]
    for kind, name in ((TOB, 'msetnx'), (EXEC, 'exec'), (EVAL, 'script')):
        plain('blind-' + name, hot, [('U', mid, [(kind, W('hot', 'other'))])] + flows, (1, 2),
              'E.X04: a unit beside an endless blind flow on its key')
        plain('claimed-mix-' + name, hot,
              [('U', mid, [(kind, W('hot', 'other'))]),
               ('W1', lo, [(MSET, W('hot', 'f1')), (MSET, W('hot', 'f2'))]),
               ('W2', hi, [(MSET, W('hot', 'other'))]), ('W', lo, [(SET, W('hot'))])], (),
              'claimed and blind writes, a unit and a plain writer')
        plain('claimed-free-' + name, hot,
              [('U', mid, [(kind, W('hot', 'other'))]), ('W1', lo, [(MSET, W('hot', 'f1'))]),
               ('W2', hi, [(MSET, W('hot', 'other'))]), ('W', lo, [(SET, W('hot'))])], (),
              'the mix with one MSET less, small enough for every send order')
    plain('claimed-flow', hot, [('M', mid, [(MSET, W('hot', 'other'))]),
                                ('T1', lo, [(TOB, W('hot', 'f1'))]),
                                ('T2', hi, [(TOB, W('hot', 'f2'))])], (1, 2),
          'an MSET beside an endless flow of claim groups on its key')
    line = {'s_a': (hi, ['a']), 's_b': (hi, ['b']), 's_far': (lo, ['far'])}
    for first, name in (([(MSET, W('a', 'far'))], 'group'), ([(SET, W('a')), (SET, W('a'))], 'write')):
        plain('passed-' + name, line,
              [('C', mid, first + [(SET, W('b'))]), ('V', lo, [(TOB, W('a', 'b', 'far'))]),
               ('U', hi, [(TOB, W('a', 'b'))])], (),
              'U holds a, for which the pipeline waits, and waits for the mark that it left at b')
    plain('own-group', {'s_a': (lo, ['a']), 's_b': (hi, ['b'])},
          [('C', mid, [(MSET, W('a', 'b')), (SET, W('b'))]), ('U', lo, [(TOB, W('a', 'b'))]),
           ('D', hi, [(MSET, W('a', 'b')), (MSET, W('a', 'b'))])], (),
          'D holds a, for which the MSET waits, and waits at b for a mark of the write behind that MSET')

    def pop(name, finds, shards, conns, notes, at_once=False):
        plain('pop-%s-%s' % (name, '-'.join(finds)), shards, conns, (), notes)
        for c, f in zip([c for c in rows[-1].cmds if c.kind == POP], finds):
            c.finds, c.at_once = f, at_once

    far = {'s_a': (lo, ['a']), 's_b': (hi, ['b'])}
    beside = {
        'exec': [('U', hi, [(EXEC, W('b', 'a'))]), ('D', mid, [(SET, W('a')), (SET, W('b'))])],
        'script': [('U', hi, [(EVAL, W('b', 'a'))]), ('D', mid, [(SET, W('a')), (SET, W('b'))])],
        'copy': [('U', hi, [(EXEC, {'r': ['b'], 'w': ['a']})]), ('D', mid, [(EXEC, {'r': ['a'], 'w': ['b']})])],
        'del': [('U', hi, [(TOB, W('a', 'b'))]), ('D', mid, [(SET, W('a')), (SET, W('b'))])],
        'mset': [('U', hi, [(MSET, W('b', 'a'))]), ('D', mid, [(MSET, W('a', 'b')), (SET, W('b'))])],
    }
    for f in FINDS:
        for name, others in beside.items():
            pop(name, (f,), far, [('P', lo, [(POP, W('a', 'b'))])] + others, 'a pop beside ' + name)
            if f[0] in 'EA':
                pop('all-' + name, (f,), far, [('P', lo, [(POP, W('a', 'b'))])] + others, 'both owners look at once', True)
    for f, g in itertools.combinations_with_replacement(FINDS, 2):
        pop('pop', (f, g), far, [('P', lo, [(POP, W('a', 'b'))]), ('Q', hi, [(POP, W('b', 'a'))]),
                                 ('D', mid, [(SET, W('b'))])], 'two pops with their keys the other way round')
    three = {'s_a': (lo, ['a', 'c']), 's_b': (hi, ['b'])}
    for f in ('EET', 'ETE', 'EEE', 'EME', 'EVT', 'AET', 'EEM', 'TEE'):
        for once in (False, True):
            pop('all-three' if once else 'three', (f,), three, [('P', lo, [(POP, W('a', 'b', 'c'))]), ('U', hi, [(TOB, W('c', 'b'))]),
                ('D', mid, [(SET, W('a')), (SET, W('c'))])], 'three keys, two of them at one owner', once)
    return rows


def random_row(name):
    """random-<n>: two to four pipelines of single writes, MSETs and one or two kinds of units over two or three
    keys. Five commands at most, or the run does not end."""
    rng = random.Random(name)
    while True:
        keys = ['a', 'b', 'c'][:rng.choice((2, 3))]
        shards = {'s_' + k: (rng.randrange(3), [k]) for k in keys}
        if len({owner for owner, _ in shards.values()}) < 2:
            continue
        units = rng.sample((TOB, EVAL, EXEC), rng.choice((1, 1, 2)))
        left = 5
        conns = []
        for c in range(rng.choice((2, 3, 3, 4))):
            n = min(left, rng.choice((1, 1, 2, 3)))
            left -= n
            commands = []
            for _ in range(n):
                kind = rng.choice([SET, SET, MSET, MSET] + units)
                commands.append((kind, W(*rng.sample(keys, 1 if kind == SET else rng.randint(2, len(keys))))))
            if commands:
                conns.append(('C%d' % c, rng.randrange(3), commands))
        S = W12.Sched(name, 'fused', 3, 3, shards, conns, 2, 'claims card', 'random', '-', 'random')
        if len(conns) > 1 and any(c.kind not in (SET, MSET) for c in S.cmds):
            return S


# ---------------------------------------------------------------------------------------------
# Matrix and verdict
# ---------------------------------------------------------------------------------------------

DRIVERS = W12.C1_DRIVERS
ORDERED = ('any', 'c1', 'v13:0')
# (variant, rows on which it must fail, drivers). The first driver decides.
CONTROLS = (
    ('onewave-exec', lambda S: S.family == 'onewave11' and S.name.startswith('park-'), ORDERED),
    ('noreapark', lambda S: S.name.startswith(('three-party', 'cap-')), ORDERED),
    ('nowound', lambda S: S.name.startswith('three-party'), ORDERED),
    ('brokenage', lambda S: S.name.startswith('three-party'), ('anyfree',)),
    ('nof2', lambda S: S.name.startswith('watermark'), ORDERED),
    ('nobarrier', lambda S: S.name.startswith('twohop-exec-fused'), ORDERED),
    ('suffix-lost', lambda S: S.name.startswith('cap-'), ('c1', 'v13:0')),
    ('watch-unplaced', lambda S: S.name.startswith('watch-exec'), ORDERED),
    ('watch-unplaced', lambda S: S.name == 'watch-fused-long@hi', ('anyfree',)),
    ('nx-overtaken', lambda S: S.name == 'msetnx-exec-fused-long@hi', ('anyfree',)),
    ('refusal-unlisted', lambda S: S.name.startswith('blind-'), ORDERED),
    ('crossing-waits', lambda S: S.name.startswith('del-writers-'), ('anyfree',)),
    ('held-marks', lambda S: S.name == 'own-group', ('anyfree',)),
    ('oldest-only', lambda S: S.name.startswith('passed-'), ('anyfree',)),
    ('part-unpassed', lambda S: S.name == 'passed-group', ('anyfree',)),
    ('pop-waits', lambda S: S.name == 'pop-three-EET', ('anyfree',)),
    ('pop-stays-light', lambda S: S.name == 'pop-copy-EM', ('anyfree',)),
)
# Either added rule alone prevents W12's F3, so removing one of them leaves the row green.
SINGLE = {'nx-nobarrier': 'msetnx-exec-fused-long@hi', 'exec-nobroad': 'msetnx-exec-fused-long@hi',
          'arrive-first': 'del-exec-a=0-fused-long@hi'}  # this one only saves a round between workers
RED = ('deadlock_states', 'cycle_states', 'stuck_states', 'rank_violations')
TOO_LARGE = 'claimed-mix-'   # no anyfree run: claimed-free-* covers the send orders
LIMIT = 1_000_000            # states per run; a run that reaches it is INCOMPLETE and fails


def faults(r):
    bad = ['%s=%d' % (k, r[k]) for k in RED if r[k]]
    if r['fair_nonterminal_cycle']:
        bad.append('fair nonterminal cycle')
    if r['order_violation_events']:
        bad.append('order violations %s' % r['order_violation_events'])
    if r['model_invariant_errors']:
        bad.append('MODEL %s' % r['model_invariant_errors'])
    if not r['finals']:
        bad.append('no final state')
    return bad


def vacuous(r):
    return not r['conflict_events'] or not r['waiting_states']


def jobs_for(rows, engines, drivers, controls):
    jobs = [(S.name, e, d, CLAIMS) for S in rows for e in engines for d in drivers
            if d != 'anyfree' or (S.longpos in ('hi', '-') and not S.name.startswith(TOO_LARGE))]
    if controls:
        for v, applies, ds in CONTROLS:
            jobs += [(S.name, 'default', d, v) for S in rows if applies(S) for d in ds]
        jobs += [(name, 'default', 'anyfree', v) for v, name in SINGLE.items()]
    return jobs


def _install(limit):
    global LIMIT
    LIMIT = limit
    W12.Model = ClaimsModel
    W12.CONFLICT_EVENTS = tuple(dict.fromkeys(W12.CONFLICT_EVENTS + EVENTS))


def _job(args):
    sname, engine, driver, variant = args
    S = random_row(sname) if sname.startswith('random-') else {s.name: s for s in build_rows()}[sname]
    t0 = time.monotonic()
    res = W12.explore(S, engine, driver, variant, LIMIT, True)
    res['seconds'] = round(time.monotonic() - t0, 2)
    keep = faults(res) and variant == CLAIMS or (variant != CLAIMS and driver != 'v13:0')
    res.pop('witness_traces', None)
    if not keep:
        for key in ('first_cycle', 'first_deadlock', 'first_stuck', 'fair_cycle',
                    'first_rank_violation'):
            res.pop(key, None)
    return res


def judge(results):
    lines, ok = [], True
    kept = [r for r in results if r['variant'] == CLAIMS]
    for r in kept:
        bad = faults(r) + ([] if r['complete'] else ['INCOMPLETE'])
        if bad:
            ok = False
            lines.append('FAIL %s %s %s: %s' % (r['schedule'], r['engine'], r['driver'],
                                                '; '.join(bad)))
    by = collections.defaultdict(list)
    for r in kept:
        by[r['schedule'].split('-long@')[0]].append(r)
    for name, rs in sorted(by.items()):
        n = sum(vacuous(r) for r in rs)
        lines.append('%-26s %3d runs %9d states, %s%s' % (
            name, len(rs), sum(r['states'] for r in rs),
            'pass' if not any(faults(r) or not r['complete'] for r in rs) else 'FAILURES above',
            ', %d without a conflict (inconclusive)' % n if n else ''))
    for v, _, ds in CONTROLS:
        rs = [r for r in results if r['variant'] == v and r['driver'] == ds[0]]
        red = [r for r in rs if faults(r)]
        if rs and len(red) == len(rs):
            lines.append('PASS control %-17s %d of %d rows fail under %s: %s' % (
                v, len(red), len(rs), ds[0], '; '.join(faults(red[0]))))
        elif rs:
            ok = False
            lines.append('FAIL control %s: only %d of %d rows fail under %s' % (v, len(red), len(rs),
                                                                               ds[0]))
    for r in results:
        if r['variant'] in SINGLE:
            good = not faults(r) and r['complete']
            ok &= good
            lines.append('%s single removal %s: %s' % ('PASS' if good else 'FAIL', r['variant'],
                                                       '; '.join(faults(r)) or 'still green'))
    return {'pass': ok, 'lines': list(dict.fromkeys(lines))}


def random_rows(count, first, workers, limit):
    """The rules on random rows, in every order, and what the same rows do without the rules of a line. A row that
    is too large says nothing."""
    jobs = [('random-%d' % i, 'default', 'anyfree', v) for i in range(first, first + count)
            for v in (CLAIMS, 'no-line-rules')]
    ended, bad, states = collections.Counter(), collections.defaultdict(list), collections.Counter()
    with concurrent.futures.ProcessPoolExecutor(max_workers=workers, initializer=_install,
                                                initargs=(limit,)) as pool:
        for r in pool.map(_job, jobs, chunksize=1):
            v = r['variant']
            states[v] += r['states']
            ended[v] += r['complete']
            if faults(r) and r['complete']:
                bad[v].append(r['schedule'])
                if v == CLAIMS or len(bad[v]) <= 5:
                    print('%-14s %-14s %s | %s' % (r['schedule'], v, '; '.join(faults(r)), ' '.join(
                        c.label for c in random_row(r['schedule']).cmds)), flush=True)
    for v in (CLAIMS, 'no-line-rules'):
        print('%-14s %d of %d random rows explored to the end, %d states, %d with a fault' % (
            v, ended[v], count, states[v], len(bad[v])))
    good = not bad[CLAIMS] and ended[CLAIMS] and (bad['no-line-rules'] or count < 500)
    print('PASS' if good else 'FAIL')
    return 0 if good else 1


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--random', type=int, default=0, metavar='N', help='N random rows instead of the matrix')
    ap.add_argument('--first', type=int, default=0, help='number of the first random row')
    ap.add_argument('--rows', default='all', help="'all' or comma-separated name prefixes")
    ap.add_argument('--engines', default='default,strict')
    ap.add_argument('--drivers', default=','.join(DRIVERS))
    ap.add_argument('--no-controls', action='store_true')
    ap.add_argument('--limit', type=int, default=LIMIT, help='state limit per run')
    ap.add_argument('--jobs', type=int, default=len(os.sched_getaffinity(0)))
    ap.add_argument('--out', help='directory for results.json and summary.txt')
    a = ap.parse_args(argv)
    got = hashlib.sha256(open(W12.__file__, 'rb').read()).hexdigest()
    if got != W12_SHA256:
        raise SystemExit('tests/claimlive_model.py is not the pinned W12 model (sha256 %s)' % got)
    if a.random:
        return random_rows(a.random, a.first, a.jobs, a.limit)
    rows = build_rows()
    if a.rows != 'all':
        rows = [s for s in rows if any(s.name.startswith(x) for x in a.rows.split(','))]
    jobs = jobs_for(rows, a.engines.split(','), a.drivers.split(','), not a.no_controls)
    names = {s.name for s in rows}
    jobs = [j for j in jobs if j[0] in names]
    t0 = time.monotonic()
    results = []
    with concurrent.futures.ProcessPoolExecutor(max_workers=a.jobs, initializer=_install,
                                                initargs=(a.limit,)) as pool:
        for r in pool.map(_job, jobs, chunksize=1):
            results.append(r)
            print('%-34s %-8s %-8s %-16s states %8d %7.1fs %s%s%s' % (
                r['schedule'], r['engine'], r['driver'], r['variant'], r['states'], r['seconds'],
                '; '.join(faults(r)) or 'pass', ' VACUOUS' if vacuous(r) else '',
                '' if r['complete'] else ' INCOMPLETE'), flush=True)
    verdict = judge(results)
    total = '%d runs (%d of the repaired claims, %d controls), %d states, %.0f s wall, %.0f s CPU' % (
        len(results), sum(r['variant'] == CLAIMS for r in results),
        sum(r['variant'] != CLAIMS for r in results), sum(r['states'] for r in results),
        time.monotonic() - t0, sum(r['seconds'] for r in results))
    verdict['lines'].append(total)
    print('\n'.join(verdict['lines']))
    print('PASS' if verdict['pass'] else 'FAIL')
    if a.out:
        os.makedirs(a.out, exist_ok=True)
        meta = {'model': 'tests/claimlive_claims.py',
                'model_sha256': hashlib.sha256(open(__file__, 'rb').read()).hexdigest(),
                'base': 'tests/claimlive_model.py', 'base_sha256': W12_SHA256,
                'argv': sys.argv[1:] if argv is None else argv, 'limit': a.limit,
                'rows': [s.describe() for s in rows], 'rules_removed': OFF, 'verdict': verdict}
        with open(os.path.join(a.out, 'results.json'), 'w') as f:
            json.dump({'meta': meta, 'runs': results}, f, indent=1, sort_keys=True)
        with open(os.path.join(a.out, 'summary.txt'), 'w') as f:
            f.write('\n'.join(verdict['lines'] + ['PASS' if verdict['pass'] else 'FAIL', '']))
    return 0 if verdict['pass'] else 1


if __name__ == '__main__':
    sys.exit(main())
