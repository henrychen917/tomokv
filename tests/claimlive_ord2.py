#!/usr/bin/env python3
"""v13ord2: extension of W12's claim-liveness model that reaches cmd/multi.inc:2094 on c1.

The pin names the W12 revision 2 model with the documentation links updated at 58c5a5d3ba.
Its executable code is identical to fa27054d58. This file subclasses its Model and reuses its
explorer, checks (D, L, F, C, Y, M) and trace printer.

Why W12 never reaches OV:touch-undecided-foreign, its analogue of txn_group.inc:294 and multi.inc:2094
when c1 does:
  1. W12's wound is one atomic step: Model.wound and self_wound set the phase, drop the claims and stop
     the unit together, and x_E tests the phase first. c1 splits it. A participant's Crossing branch
     (multi.inc:2761-2770) does the phase CAS at 2763. Only later, inside multi_cancel_decision
     (785-806), does it cancel the epoch (795) and store aborted (802). Every sibling participant
     tests `aborted`, never the phase, before placement work (2731, 2809, 2852; multi_touch_key 2072).
     When a sibling's own Crossing CAS loses, c1 does nothing more: control falls through (2771).
  2. W12 has no strict claimed fallback reader. Such a reader touches its claimed keys in the
     placement phase, right after the Crossing branch, whether or not this participant placed
     (multi.inc:2852-2855).

Added party FB: the claimed fallback of a strict MGET (multi.inc:4338-4381, attempt =
kReadCollectAttempts). It is a read-claim unit. Its per-shard poll x_F follows
execute_watch_phase<Arrival=true> line by line, then the task body's Placement wait
(multi_execute.inc:74-80), the MGET fragment's execution touch (158-169) and the doomed attempt's retry
handoff (418-419, 468-481). A winning Crossing CAS makes the owner busy, as W12 models its long read.
The next transition on that owner, wound-end, is the tail of multi_cancel_decision. Every other owner
may move in between.

Variants (--variants):
  c1            split wound, as on c1
  atomic-wound  W12's abstraction: the winning CAS also aborts, in the same step
  ord2fix       a participant whose Crossing CAS finds the phase already
                Wounded finishes the observed wound (epoch cancelled, aborted) before going on
  placedonly    alternative repair: the fallback touch runs only on a participant that placed
Rows: strict engine, fused, three owners (lo 0, mid 1, hi 2).
  fb3-cross       FB over a(lo) b(mid) c(hi); blind MSET F over a b d (d on hi)
  fb3-two-groups  FB over a b c; blind F1 over a d and F2 over b e (d, e on hi)
  fb2-cross       FB over a(lo) b(mid); F over a b d
At every OV:touch-undecided-foreign the extension adds one tag:
  ORD2:ov-wounded-unplaced  in the placement phase, FB Wounded, not aborted, nothing placed on this
                            shard (the live shape: phase 2, claim bits 1|4)
  ORD2:ov-other             anything else, a real placement contradiction
Invariants added (M): an FB attempt that reached the site never executes; an executing FB holds every
claim; a Wounded or decided FB holds and waits for nothing (W12's removal of dead reservations).
Verdict: c1 reaches the site on fb3-* only with the live shape; atomic-wound, ord2fix and placedonly
never reach it; fb2-cross never reaches it; every run passes W12's D, L, F, C, Y and M and is complete.

  taskset -c <cpus> python3 tests/claimlive_ord2.py --out build/claimlive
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

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import claimlive_model as W12  # noqa: E402

W12_SHA256 = '09a8332316e13156a4b0372628e5ab663bce1585ba9bebec4065fa1ab82172a6'
W12_COMMIT = '58c5a5d3ba'
from claimlive_model import (ACTIVE, BUSY, CLEAR, COMPLETING, CROSSING, DECIDED, DONE,  # noqa: E402
                             EXECUTING, IDLE, KQ, MSET, PAR, PLACING, WOUNDED, Work, bit,
                             freeze_party)

FB = 'MGETFB'
OV = 'OV:touch-undecided-foreign'
SHAPE = 'ORD2:ov-wounded-unplaced'
OTHER = 'ORD2:ov-other'
VARIANTS = {
    'c1': 'c1: Crossing branch = phase CAS (2763), later multi_cancel_decision (785-806)',
    'atomic-wound': "W12's abstraction: the winning CAS aborts in the same step",
    'ord2fix': 'a lost Crossing CAS finishes the observed wound',
    'placedonly': 'alternative: the fallback touch only on a participant that placed',
}
ORD2_EVENTS = ('F:arrival-blind-wait', 'F:completing-wait', 'F:blind-restart', 'F:wound-cas-lost',
               'F:wounded-places', 'F:cancel-published', OV, SHAPE, OTHER)


def check_base():
    got = hashlib.sha256(open(W12.__file__, 'rb').read()).hexdigest()
    if got != W12_SHA256:
        raise SystemExit('tests/claimlive_model.py is not W12 %s (sha256 %s)' % (W12_COMMIT, got))


def fb_party():
    return {'st': IDLE, 'adm': 0, 'age': 0, 'att': 0, 'ph': PLACING, 'plc': 0, 'retry': 0,
            'arr': 0, 'wd': 0, 'done': 0, 'live': 0, 'ab': 0, 'wip': 0, 'ov': 0}


class Ord2Model(W12.Model):
    def __init__(self, S, engine, driver, variant):
        super().__init__(S, engine, driver, 'c1')   # every W12 rule on (arrival, wound, F2, ...)
        self.ord2 = variant
        self.variant = variant

    # ---------------- FB is a claim unit with an age ----------------
    def is_unit(self, w, pid):
        return True if self.kind[pid] == FB else super().is_unit(w, pid)

    def age(self, w, pid):
        return w.par[pid]['age'] if self.kind[pid] == FB else super().age(w, pid)

    def wound(self, w, h):
        # An older placer wounding FB (txn_wound, multi.inc:5795-5817) has the same split as the
        # Crossing branch (phase CAS 5800, aborted 5815). No row here has an older claimer, and the
        # at44 counters show atomic_txn_wounds = 0, so it stays W12's atomic step.
        r = super().wound(w, h)
        if r and self.kind[h] == FB:
            w.par[h]['ab'] = 1
        return r

    def initial(self):
        st = super().initial()
        par = tuple(freeze_party(fb_party()) if c.kind == FB else p
                    for c, p in zip(self.S.cmds, st[PAR]))
        return st[:PAR] + (par,) + st[PAR + 1:]

    # ---------------- IO: dispatch and the retry lane's rebuild ----------------
    def io_actions(self, st):
        out = super().io_actions(st)
        for pid, p in enumerate(st[PAR]):
            d = dict(p)
            if self.kind[pid] == FB and d['st'] == ACTIVE and d['retry']:
                out.append(('retry', None, pid))
        return out

    def do_io(self, w, act):
        kind, c, pid = act
        if self.kind[pid] != FB:
            return super().do_io(w, act)
        S = self.S
        cmd = S.cmds[pid]
        p = w.par[pid]
        io = S.conn_io[cmd.conn]
        n = len(cmd.shards)
        if kind == 'dispatch':
            w.nxt[c] += 1
            w.clock += 1
            p.update(st=ACTIVE, adm=w.clock, age=w.clock, att=1, live=n)
        else:   # multi_rebuild_attempt: same age, attempt + 1 (capped in the state, as in W12)
            w.ev.append(FB + ':restart')
            p.update(att=2, ph=PLACING, arr=0, plc=0, wd=0, done=0, live=n, retry=0, ab=0, wip=0,
                     ov=0)
        self.post(w, pid, 'F', io)

    # ---------------- the participant poll ----------------
    def fb_touch(self, w, pid, s, at):
        """multi_touch_key over this shard's claimed keys; strict reads never wait for M."""
        p = w.par[pid]
        n0 = len(w.ev)
        ok = self.touch(w, pid, self.S.cmds[pid].keys_at[s], m_wait=False)
        if OV in w.ev[n0:]:
            shape = (at == 'placement' and p['ph'] == WOUNDED and not p['ab'] and
                     not p['plc'] & bit(s))
            w.ev.append(SHAPE if shape else OTHER)
            p['ov'] = 1
        return ok

    def fb_close(self, w, pid):
        """The last placer closes the phase (multi.inc:2881-2900)."""
        p = w.par[pid]
        if p['wd'] != self.S.cmds[pid].mask:
            return
        if p['ph'] == PLACING and not p['ab']:
            p['ph'] = EXECUTING
        else:
            p['ab'] = 1   # 2892-2899: finish an observed wound at the close

    def fb_finish(self, w, pid):
        p = w.par[pid]
        p['live'] -= 1
        if p['live'] == 0:
            if p['ab']:
                p['retry'] = 1   # doomed: the last participant hands the state to the IO retry lane
            else:
                p['ph'] = DECIDED
                self.kill_unit(w, pid)
                p['st'] = DONE
        return 'done'

    def fb_body(self, w, pid, s):
        """After watch_phase_done: the MGET fragment (multi_execute.inc:130-169), then the finish."""
        p = w.par[pid]
        if not p['ab']:
            if not self.fb_touch(w, pid, s, 'execution'):
                return 'mr'
            p['done'] |= bit(s)
        return self.fb_finish(w, pid)

    def x_F(self, w, o, task):
        _, pid, s = task
        S = self.S
        cmd = S.cmds[pid]
        p = w.par[pid]
        multi = len(cmd.shards) > 1
        pp = self.parked_preds(w, o, task)
        if pp:
            w.why += [('dispatch-park', q) for q in pp]
            return 'ad'
        # (strict_lean_fallback: no own-undecided park, multi.h MKOPTFIX)
        if not p['wd'] & bit(s):                              # execute_watch_phase (2723)
            if not p['ab']:                                   # 2724-2731
                if multi and not p['arr'] & bit(s):           # arrival scan (2735-2747)
                    if self.blind_scan(w, pid, s) != CLEAR:
                        w.ev.append('F:arrival-blind-wait')
                        return 'mr'
                    p['arr'] |= bit(s)
                if multi and p['arr'] != cmd.mask:            # 2748-2751
                    w.why.append(('exec:arrival', None))
                    return 'mr'
                b = self.blind_scan(w, pid, s)                # 2757
                if b == COMPLETING:                           # 2760
                    w.ev.append('F:completing-wait')
                    return 'mr'
                if b == CROSSING:                             # 2761-2770
                    if p['ph'] == PLACING:                    # the CAS wins (2763)
                        p['ph'] = WOUNDED
                        self.kill_unit(w, pid)
                        w.ev.append('F:blind-restart')
                        if self.ord2 == 'atomic-wound':
                            p['ab'] = 1
                        else:                                 # multi_cancel_decision runs next
                            p['wip'] = s + 1
                            w.busy[o] = pid
                            return 'busy'
                    else:                                     # the CAS loses: falls through (2771)
                        if p['ph'] != WOUNDED:
                            w.ev.append('MODEL:cas-lost-not-wounded')
                        w.ev.append('F:wound-cas-lost')
                        if self.ord2 == 'ord2fix':
                            p['ab'] = 1
                elif p['ph'] == WOUNDED:                      # c1 places a dead reservation;
                    w.ev.append('F:wounded-places')           # W12 removes dead ones at once
                    p['plc'] |= bit(s)
                elif not self.place_unit(w, pid, s):          # 2781-2782
                    return 'mr'
                else:
                    p['plc'] |= bit(s)                        # 2795
            if not p['ab'] and (self.ord2 != 'placedonly' or p['plc'] & bit(s)):
                if not self.fb_touch(w, pid, s, 'placement'):  # 2852-2855
                    return 'mr'
            p['wd'] |= bit(s)                                 # 2857-2858
            self.fb_close(w, pid)
        if p['wd'] != cmd.mask:                               # multi_execute.inc:78-79
            w.why.append(('exec:placement', None))
            return 'mr'
        return self.fb_body(w, pid, s)

    # ---------------- the wound's second half ----------------
    def owner_moves(self, st, o):
        b = st[BUSY][o]
        if b >= 0 and self.kind[b] == FB:
            return [(('wound-end', o), self.wound_end(st, o))]
        return super().owner_moves(st, o)

    def wound_end(self, st, o):
        """multi_cancel_decision's tail (795-802), then the rest of the winner's own poll: aborted,
        so no touch; it closes its watch phase (2857-2858) and waits for or joins the others."""
        w = Work.thaw(st)
        pid = w.busy[o]
        w.busy[o] = -1
        p = w.par[pid]
        s = p['wip'] - 1
        p['wip'] = 0
        p['ab'] = 1
        w.ev.append('F:cancel-published')
        p['wd'] |= bit(s)
        self.fb_close(w, pid)
        if p['wd'] == self.S.cmds[pid].mask:
            where = self.fb_body(w, pid, s)
        else:
            w.why.append(('exec:placement', None))
            where = 'mr'
        self.route(w, o, ('F', pid, s), where)
        return w

    # ---------------- checks ----------------
    def invariant_errors(self, st):
        errs = super().invariant_errors(st)
        S = self.S
        for pid, pt in enumerate(st[PAR]):
            if self.kind[pid] != FB:
                continue
            d = dict(pt)
            held = [k for k, q in enumerate(st[KQ]) if any(e[0] == pid for e in q[0])]
            waits = [k for k, q in enumerate(st[KQ]) if any(e[0] == pid for e in q[1])]
            claims = sorted({k for s in S.cmds[pid].shards for k, _ in S.cmds[pid].claims_at[s]})
            if d['ph'] == EXECUTING and not set(claims) <= set(held):
                errs.append('FB executing without every claim')
            if d['ph'] in (WOUNDED, DECIDED) and (held or waits):
                errs.append('FB %s but still holds or waits' % d['ph'])
            if d['ov'] and d['ph'] in (EXECUTING, DECIDED):
                errs.append('an FB attempt that reached the 2094 analogue executes')
            if d['ab'] and d['ph'] != WOUNDED:
                errs.append('FB aborted outside a wound')
        return errs


def _install():
    """Run W12's explorer on this model and count this model's events as conflicts (so witness
    traces are kept for them). Process-local: only this script's runs see it."""
    W12.Model = Ord2Model
    W12.CONFLICT_EVENTS = tuple(dict.fromkeys(W12.CONFLICT_EVENTS + ORD2_EVENTS))


def ord2_rows():
    lo, mid, hi = 0, 1, 2
    rows = []

    def add(name, shards, conns, notes):
        rows.append(W12.Sched(name, 'fused', 3, 3, shards, conns, hi, 'v13ord2', 'ord2', '-',
                              notes))

    add('fb3-cross', {'s_a': (lo, ['a']), 's_b': (mid, ['b']), 's_c': (hi, ['c']),
                      's_d': (hi, ['d'])},
        [('T', lo, [(FB, {'r': ['a', 'b', 'c']})]), ('F', mid, [(MSET, W12.W('a', 'b', 'd'))])],
        'the at44 shape: two non-last arrivals see one crossing blind group')
    add('fb3-two-groups', {'s_a': (lo, ['a']), 's_b': (mid, ['b']), 's_c': (hi, ['c']),
                           's_d': (hi, ['d', 'e'])},
        [('T', lo, [(FB, {'r': ['a', 'b', 'c']})]), ('F1', mid, [(MSET, W12.W('a', 'd'))]),
         ('F2', hi, [(MSET, W12.W('b', 'e'))])],
        'the winner and the loser see different crossing groups')
    add('fb2-cross', {'s_a': (lo, ['a']), 's_b': (mid, ['b']), 's_d': (hi, ['d'])},
        [('T', lo, [(FB, {'r': ['a', 'b']})]), ('F', mid, [(MSET, W12.W('a', 'b', 'd'))])],
        'two participants: the last arrival scans in the same step as its arrival')
    return rows


DRIVERS = ('any', 'c1', 'v13:0')
LIMIT = 1_500_000


def _job(args):
    _install()
    sname, driver, variant, limit = args
    S = {s.name: s for s in ord2_rows()}[sname]
    t0 = time.monotonic()
    res = W12.explore(S, 'strict', driver, variant, limit, True)
    res['seconds'] = round(time.monotonic() - t0, 2)
    ev = res['events']
    res['ord2'] = {'site_2094_transitions': ev.get(OV, 0), 'live_shape': ev.get(SHAPE, 0),
                   'other_shape': ev.get(OTHER, 0), 'cas_lost': ev.get('F:wound-cas-lost', 0),
                   'blind_restarts': ev.get('F:blind-restart', 0),
                   'restarts': ev.get(FB + ':restart', 0)}
    return res


def judge(results):
    lines, ok = [], True
    for r in results:
        bad = []
        if not r['complete']:
            bad.append('INCOMPLETE')
        for key in ('deadlock_states', 'cycle_states', 'stuck_states', 'rank_violations'):
            if r[key]:
                bad.append('%s=%d' % (key, r[key]))
        if r['fair_nonterminal_cycle']:
            bad.append('fair nonterminal cycle')
        if r['model_invariant_errors']:
            bad.append('MODEL %s' % r['model_invariant_errors'])
        if any(e.startswith('MODEL:') for e in r['events']):
            bad.append('MODEL events %s' % {e: v for e, v in r['events'].items()
                                            if e.startswith('MODEL:')})
        if not r['finals']:
            bad.append('no final state')
        o = r['ord2']
        others = {e: v for e, v in r['order_violation_events'].items() if e != OV}
        if others:
            bad.append('other order-violation analogues %s' % others)
        if o['other_shape']:
            bad.append('%d site-2094 transitions outside the live shape' % o['other_shape'])
        if o['site_2094_transitions'] != o['live_shape']:
            bad.append('site 2094 %d != live shape %d' % (o['site_2094_transitions'], o['live_shape']))
        expect = r['variant'] == 'c1' and r['schedule'].startswith('fb3')
        if expect and not o['site_2094_transitions']:
            bad.append('site 2094 NOT reached')
        if not expect and o['site_2094_transitions']:
            bad.append('site 2094 reached %d times' % o['site_2094_transitions'])
        if not o['blind_restarts'] or not r['waiting_states']:
            bad.append('VACUOUS (blind restarts %d, waiting states %d)' % (o['blind_restarts'],
                                                                          r['waiting_states']))
        if bad:
            ok = False
            lines.append('FAIL %s %s %s: %s' % (r['schedule'], r['driver'], r['variant'],
                                                '; '.join(bad)))
    by = collections.defaultdict(list)
    for r in results:
        by[(r['variant'], r['schedule'])].append(r)
    for (v, s), rs in sorted(by.items()):
        lines.append('%-12s %-15s %d runs, %7d states, site 2094 reached in %d transitions '
                     '(live shape %d), lost CAS %d, blind restarts %d' % (
                         v, s, len(rs), sum(r['states'] for r in rs),
                         sum(r['ord2']['site_2094_transitions'] for r in rs),
                         sum(r['ord2']['live_shape'] for r in rs),
                         sum(r['ord2']['cas_lost'] for r in rs),
                         sum(r['ord2']['blind_restarts'] for r in rs)))
    return {'pass': ok, 'lines': lines}


def summary_text(results, verdict):
    out = ['v13ord2 extension of the W12 claim-liveness model (W12 %s, sha256 %s): results' % (
        W12_COMMIT, W12_SHA256), '']
    out.append('%-15s %-6s %-12s %7s %8s %5s %4s %4s %5s %4s %4s %6s %6s %6s' % (
        'row', 'driver', 'variant', 'states', 'trans', 'final', 'dead', 'cyc', 'stuck', 'fair',
        'rank', '2094', 'shape', 'lostCAS'))
    for r in sorted(results, key=lambda r: (r['schedule'], r['variant'], r['driver'])):
        o = r['ord2']
        out.append('%-15s %-6s %-12s %7d %8d %5d %4d %4d %5d %4s %4d %6d %6d %6d%s' % (
            r['schedule'], r['driver'], r['variant'], r['states'], r['transitions'], r['finals'],
            r['deadlock_states'], r['cycle_states'], r['stuck_states'],
            'yes' if r['fair_nonterminal_cycle'] else '-', r['rank_violations'],
            o['site_2094_transitions'], o['live_shape'], o['cas_lost'],
            '' if r['complete'] else ' INCOMPLETE'))
    out += ['', 'Verdict:'] + verdict['lines'] + ['', 'PASS' if verdict['pass'] else 'FAIL', '']
    for r in sorted(results, key=lambda r: (r['schedule'], r['driver'])):
        if r['variant'] == 'c1' and SHAPE in r.get('witness_traces', {}):
            out.append('=== shortest trace to the site (%s, driver %s, c1)' % (r['schedule'],
                                                                              r['driver']))
            out += ['  ' + l for l in r['witness_traces'][SHAPE]]
            out.append('')
    for r in results:
        for key in ('first_cycle', 'first_deadlock', 'first_stuck', 'fair_cycle',
                    'first_rank_violation'):
            if key in r:
                out.append('=== %s: %s %s %s' % (key, r['schedule'], r['driver'], r['variant']))
                out += ['  ' + l for l in r[key]['trace']]
                out.append('')
    return '\n'.join(out) + '\n'


def main(argv=None):
    global LIMIT
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--rows', default='all')
    ap.add_argument('--drivers', default=','.join(DRIVERS))
    ap.add_argument('--variants', default=','.join(VARIANTS))
    ap.add_argument('--limit', type=int, default=LIMIT)
    ap.add_argument('--jobs', type=int, default=len(os.sched_getaffinity(0)))
    ap.add_argument('--out', help='directory for results.json and summary.txt')
    a = ap.parse_args(argv)
    check_base()
    LIMIT = a.limit
    rows = ord2_rows()
    if a.rows != 'all':
        rows = [s for s in rows if any(s.name.startswith(x) for x in a.rows.split(','))]
    jobs = [(S.name, d, v, LIMIT) for S in rows for d in a.drivers.split(',')
            for v in a.variants.split(',')]
    t0 = time.monotonic()
    results = []
    with concurrent.futures.ProcessPoolExecutor(max_workers=a.jobs) as pool:
        for res in pool.map(_job, jobs, chunksize=1):
            results.append(res)
            o = res['ord2']
            print('%-15s %-6s %-12s states %6d final %4d dead %d cyc %d stuck %d fair %s rank %d '
                  '2094 %d (shape %d) lostCAS %d%s' % (
                      res['schedule'], res['driver'], res['variant'], res['states'], res['finals'],
                      res['deadlock_states'], res['cycle_states'], res['stuck_states'],
                      'Y' if res['fair_nonterminal_cycle'] else '-', res['rank_violations'],
                      o['site_2094_transitions'], o['live_shape'], o['cas_lost'],
                      '' if res['complete'] else ' INCOMPLETE'), flush=True)
    verdict = judge(results)
    print('\n'.join(verdict['lines']))
    print('elapsed %.1f s, %d runs, %d states' % (time.monotonic() - t0, len(results),
                                                  sum(r['states'] for r in results)))
    if a.out:
        os.makedirs(a.out, exist_ok=True)
        meta = {'model': 'tests/claimlive_ord2.py', 'base': 'tests/claimlive_model.py',
                'base_commit': W12_COMMIT, 'base_sha256': W12_SHA256,
                'model_sha256': hashlib.sha256(open(__file__, 'rb').read()).hexdigest(),
                'argv': sys.argv[1:] if argv is None else argv, 'limit': LIMIT,
                'rows': [s.describe() for s in rows], 'variants': VARIANTS, 'verdict': verdict}
        with open(os.path.join(a.out, 'results.json'), 'w') as f:
            json.dump({'meta': meta, 'runs': results}, f, indent=1, sort_keys=True)
        with open(os.path.join(a.out, 'summary.txt'), 'w') as f:
            f.write(summary_text(results, verdict))
    return 0 if verdict['pass'] else 1


if __name__ == '__main__':
    sys.exit(main())
