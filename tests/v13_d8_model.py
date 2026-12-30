"""D8 extension of the pinned W12 and ORD2 explorers. Run with python3 -B.

TOB already models arrival, both blind scans, per-owner placement, touch,
exchange, wound, the last decision and IO retry. Its one-frame connection
cannot pass a successor. Add first-position status bits and an independent
decision-time oracle. Use the strict claimed fallback for the reader. One
peer per row, so every live version is either the seed or a decided peer.
No TTL, scheduler timing, admission, transfer or new work after these frames.
"""
from collections import Counter
from concurrent import futures
from pathlib import Path
import json
import multiprocessing
import os
import sys

import claimlive_model as w12
import claimlive_ord2 as ord2
from source_tokens import normalized


def bits(keys):
    return sum(1 << k for k in keys)


class Deletes(ord2.Ord2Model):
    def __init__(self, schedule, engine, driver, variant):
        super().__init__(schedule, engine, driver, 'ord2fix')
        self.control = variant
        self.wound_on = variant != 'nowound'

    def live(self, w, pid):
        # The two contenders are the last two frames, after an optional long head.
        peer = len(w.par) - (2 if pid == len(w.par) - 1 else 1)
        if self.kind[peer] == w12.MSET:
            return bits(self.S.cmds[peer].w) if w.par[peer]['st'] == w12.DONE else 0
        if self.kind[peer] == w12.TOB and w.par[peer]['st'] == w12.DONE:
            return 0
        return bits(self.S.cmds[pid].w)

    def do_io(self, w, act):
        kind, _, pid = act
        p = w.par[pid]
        age = p.get('age')
        super().do_io(w, act)
        if kind == 'retry' and p['age'] != age:
            w.ev.append('OV:changed-age')
        if self.kind[pid] == w12.TOB:
            p.update(cut=self.live(w, pid), status=0)

    def place_unit(self, w, pid, shard):
        if self.control != 'reverse-one' or shard != 1:
            return super().place_unit(w, pid, shard)
        # Broken age control: only b ranks the younger claim ahead.
        for p in w.par:
            p['age'] *= -1
        ready = super().place_unit(w, pid, shard)
        for p in w.par:
            p['age'] *= -1
        return ready

    def wound(self, w, h):
        wounded = super().wound(w, h)
        if wounded and self.kind[h] == w12.TOB and w.par[h]['sdone']:
            w.ev.append('D8:wound-installed')
        return wounded

    def touch(self, w, pid, keys, m_wait):
        ok = super().touch(w, pid, keys, m_wait)
        if ok and self.kind[pid] == w12.TOB:
            p = w.par[pid]
            latest = self.live(w, pid) & bits(keys)
            at_cut = p['cut'] & bits(keys)
            if latest != at_cut:
                w.ev.append('D8:changed-after-dispatch')
            p['status'] |= at_cut if self.control == 'cut' else latest
        return ok

    def commit_keys(self, w, pid, keys, ticket=None):
        if self.kind[pid] == w12.TOB:
            p = w.par[pid]
            if p['status'] != self.live(w, pid) & bits(keys):
                w.ev.append('OV:wrong-displacement')
            if p['att'] > 1:
                w.ev.append('D8:retry-committed')
        super().commit_keys(w, pid, keys, ticket)


def scenarios(long):
    a, b = (w12.TOB, w12.W('a', 'b')), (w12.TOB, w12.W('b', 'a'))
    for name, second in [('opposite', b), ('foreign', (w12.MSET, w12.W('a', 'c'))),
                         ('fallback', (ord2.FB, {'r': ['b', 'a']}))]:
        positions = [('hi', 2), ('mid', 1), ('lo', 0)] if long else [('-', None)]
        for where, lane in positions:
            shards = {'a': (2, ['a']), 'b': (0, ['b']), 'c': (1, ['c'])}
            conns = [('DEL', 1, [a]), (name, 0, [second])]
            if long:
                shards['head'] = (2, ['big'])
                conns.insert(0, ('L', lane, [(w12.LONG, {'r': ['big']})]))
            row = w12.Sched(name, 'fused', 3, 3, shards, conns, 2, 'D8', 'D8', where)
            row.cmds[-2].label = 'DEL{a,b}'
            if name == 'opposite':
                row.cmds[-1].label = 'UNLINK{b,a}'
            yield row


def run():
    ord2.check_base()
    ord2._install()
    w12.Model = Deletes
    w12.CONFLICT_EVENTS += ('D8:wound-installed', 'D8:changed-after-dispatch',
                            'D8:retry-committed', 'OV:wrong-displacement')
    runs = []
    for row in scenarios('--long' in sys.argv):
        for engine in (['strict'] if row.name == 'fallback' else ['default', 'strict']):
            events = Counter()
            states = 0
            for driver in w12.C1_DRIVERS:
                if driver == 'anyfree' and row.longpos in ('lo', 'mid'):
                    continue
                r = w12.explore(row, engine, driver, 'ordered', w12.LIMIT, True)
                runs.append(r)
                events.update(r['events'])
                states += r['states']
                assert r["waiting_states"] and r["conflict_events"], r
                assert r['complete'] and r['finals'] and not any(r[k] for k in (
                    'deadlock_states', 'cycle_states', 'stuck_states', 'fair_nonterminal_cycle',
                    'rank_violations', 'order_violation_events', 'model_invariant_errors')), r
            print(row.name, row.longpos, engine, states, dict(events))
            if row.name == 'opposite':
                assert events['D8:wound-installed'] and events['D8:retry-committed']
                assert events['place-wait']
            elif row.name == 'foreign':
                assert events['D8:changed-after-dispatch'] and events['G:refused-by-claim']
            else:
                assert events['place-wait'] and events['wound']
            if row.longpos != '-':
                continue
            controls = {'opposite': ['nowound', 'reverse-one'], 'foreign': ['cut']}
            for control in controls.get(row.name, []):
                r = w12.explore(row, engine, 'any', control, w12.LIMIT, True)
                runs.append(r)
                assert r['complete'] and not r['model_invariant_errors'], r
                if control == 'cut':
                    assert r['order_violation_events'].get('OV:wrong-displacement'), r
                else:
                    assert r['cycle_states'] and r['stuck_states'], r
                print('control', engine, control, r['states'], r['cycle_states'],
                      r['order_violation_events'])
    Path(sys.argv[1]).write_text(json.dumps(runs, indent=2) + '\n')
    print('PASS', len(runs), 'runs', sum(r['states'] for r in runs), 'states')


# ---- versions of a key (docs/design/versions.md) ----------------------------------------
#
# One shared key 's' and one other key 'q', each on a shard of its own. A value is a string: '0' is
# the seed, a write over both keys puts its capital letter there, a plain write appends its small
# letter to what it reads. So a value tells what went into it, and what was lost.
# Steps are as fine as the code is: one step is what one thread does before another can see it.
RULES = {
    # A plain write changes the newest version where it is ...
    'place-group': ('flatstore_atomic.inc', 'if (!newest || !newest->plain_command()'),
    'place-stale': ('flatstore_atomic.inc', 'if (!atomic_on_top(*newest, hash, key) ||'),
    'place-kept': ('flatstore_atomic.inc', 'if (reserved && !atomic_unseen(newest->epoch)) return false;'),
    # The zero that protects a read-only EXEC must precede the draw, even if the call wraps.
    'mark-draw': ('multi.inc', 'state.kept_point.store(0); const ReadMoment moment = read_moment_draw(*state.server); '
                  'state.kept_point.store(moment.cut);'),
    'writers': ('flatstore_atomic.inc', '(atomic_read_origin_conn_id_ && version.written_by(atomic_read_origin_conn_id_))'),
    # A read that holds nothing asks how far versions have left from between an older and a newer one.
    'lone': ('atomics_glue.inc', 'const uint64_t cut = std::max(op.read_cut(now), store.atomic_cleaned());'),
    'lone-bound': ('flatstore_atomic.inc', 'if (!refused) atomic_note_cleaned(std::min(cleanup_cutoff, floor - 1));'),
    'lone-front': ('flatstore_atomic.inc', 'atomic_note_cleaned(newest);'),
    # ... a read begins at the newest version that is marked to be on top of all behind it ...
    'top-decided': ('flatstore_atomic.inc', 'if (!ticket) break;'),
    'top-order': ('flatstore_atomic.inc', 'if (ticket < top) continue;'),
    'top-cut': ('flatstore_atomic.inc', 'while (mark && atomic_epoch(*mark->entry) > cut)'),
    'reply': ('atomics_glue.inc', 'order::record_current(newest);'),
    # ... and an old value goes ...
    'floor': ('flatstore_atomic.inc', '''
        const uint64_t epoch = atomic_epoch(*entry);
        const bool refused = atomic_refused(*entry);
        if (!refused && epoch && (epoch >= floor || epoch > cleanup_cutoff)) {
            index.sweep_min = std::min(index.sweep_min, epoch);
            seen = entry;
            continue;
        }
        AtomicAround first;
        const bool leaves = refused ? atomic_withdraw<ReadLocal>(index, *entry)
            : epoch && entry->count && atomic_may_leave(index, *entry, floor, cleanup_cutoff, first);'''),
    'cutoff-first': ('atomics_glue.inc', 'const uint64_t cleanup_cutoff = server.atomic_snapshot();\n    return xshard_cleanup_shard_at(shard, server.atomic_read_floor(), cleanup_cutoff, budget);'),
    'pass-on': ('flatstore_atomic.inc', 'if (around.behind) {\n'
                '                    from = around.newer;\n'
                '                    place = around.newer_index;\n'
                '                    gone = std::exchange(from->parked()[place], gone);'),
    'next-below': ('flatstore_atomic.inc', 'if (!ticket || ticket >= floor || ticket > cleanup_cutoff) return false;'),
    'newest-stays': ('flatstore_atomic.inc', 'if (needs_next) return false;'),
    'lower-ticket': ('flatstore_atomic.inc', 'if (ticket && ticket < epoch) return false;'),
    'withdraw': ('flatstore_atomic.inc', 'refused ? atomic_withdraw<ReadLocal>(index, *entry)'),
    # ... a read point ends ...
    'all-paused': ('io_loop.h', 'return reading && reading == client.paused_reads().load();'),
    # (both sides count plain reads that own what they read: no SCAN, and no part of a scatter)
    'count-first': ('ex_long_yield.inc', 'if (counted) client->paused_reads().fetch_sub(1);'),
    # ... and a save marks.
    'settled': ('snapshot.cc', 'settled_owners_.load(std::memory_order_acquire) != executor_count_) {'),
    'settle-early': ('ex_loop.h', 'phase == SnapshotManager::Phase::Preparing && snapshot_manager_->groups_drained()) {'),
}


def check_source():
    root = Path(__file__).resolve().parent.parent / 'src'
    for rule, (name, text) in RULES.items():
        found = [f for f in root.rglob(name) if normalized(text) in normalized(f.read_text())]
        assert len(found) == 1, 'rule %s: the code no longer reads %r; check the model against it' % (rule, text)


class Row:
    """A schedule: who takes part. Every order of their steps is tried."""
    longpos, family, mode, nproducers = '-', 'versions', 'fused', 1
    cmds, conns = (), ()

    def __init__(self, name, *parties, keys='sq', coarse=False):
        # Coarse: steps that a finer schedule here takes apart are one step, to fit everybody in.
        self.name, self.parties, self.keys, self.coarse = name, parties, keys, coarse
        self.lone = any(op[0] == 'lone' for p in parties if p[0] == 'conn' for op in p[2])


class Versions(w12.Model):
    def __init__(self, S, engine, driver, variant):
        self.S, self.strict, self.off = S, engine == 'strict', variant
        self.conn = {p[1]: p[2] for p in S.parties if p[0] == 'group'}
        self.span = {p[1]: p[3] for p in S.parties if p[0] == 'group'}

    # State: drawn, safe, tickets of groups, keys {k: (table, records)}, plain versions
    # {letter: (ticket, writers)}, read points {party: floor}, kept keys, sweeps {k: sample},
    # save, parties, marks {k: letters}, cleaned {k: up to which ticket versions have left}.
    # A record is (letter, value it replaced).
    def initial(self):
        P = {i: {'at': 0} for i in range(len(self.S.parties))}
        return self.freeze(dict(drawn=0, safe=0, T={g: 0 for g in self.conn}, V={}, F={}, kept=(), C={},
                                save=('off', ()), acked=(), X={}, P=P, K={k: ('0', ()) for k in self.S.keys}, M={}, L={}))

    @staticmethod
    def freeze(w):
        return tuple(tuple(sorted((k, tuple(sorted(v.items())) if isinstance(v, dict) else v) for k, v in x.items()))
                     if isinstance(x, dict) else x for x in (w[n] for n in Versions.NAMES))
    NAMES = ('drawn', 'safe', 'T', 'V', 'F', 'kept', 'C', 'save', 'acked', 'X', 'P', 'K', 'M', 'L')

    @staticmethod
    def thaw(st):
        w = dict(zip(Versions.NAMES, st))
        for n in ('T', 'V', 'F', 'C', 'X', 'K', 'M', 'L'):
            w[n] = dict(w[n])
        w['P'] = {i: dict(p) for i, p in w['P']}
        return w

    # ---- the resolver (atomic_resolve_internal)
    def ticket(self, w, letter):
        return w['T'][letter] if letter in w['T'] else w['V'][letter][0]

    def who(self, w, letter):
        return (self.conn[letter],) if letter in w['T'] else w['V'][letter][1]

    def ranked(self, w, k, start=0):
        """(ticket, value, index) of every version of the key that is not refused, repaired for one
        connection's order as the resolver and collapse do. Ticket 0: undecided."""
        table, recs = w['K'][k]
        out, prev = [], (None, 0)
        for i, (letter, _) in enumerate(recs):
            if i < start:
                continue
            t = self.ticket(w, letter)
            if t < 0:
                continue
            maker = self.who(w, letter)[0]
            if t and prev[1] and maker == prev[0]:
                t = max(t, prev[1])
            if t:
                prev = (maker, t)
            out.append((t, recs[i + 1][1] if i + 1 < len(recs) else table, i))
        return out

    def mark_tops(self, w):
        """atomic_from marks a version when somebody asks for the key. A mark holds for good, so here
        every version gets it as soon as it may, and keeps it. That is the hardest case."""
        for k, (_, recs) in w['K'].items():
            top, marks = 0, {r[0] for r in recs} & set(w['M'].get(k, ()))
            for letter, _ in recs:
                t = self.ticket(w, letter)
                if t < 0 or (not t and self.off == 'top-decided'):
                    continue
                if not t:
                    break
                if t >= top or self.off == 'top-order':
                    marks.add(letter)
                    top = t
            w['M'][k] = tuple(sorted(marks))

    def see(self, w, k, cut, conn=None):
        """The value that a read finds, and whether it is the one in the table."""
        table, recs = w['K'][k]
        start = max([i for i, r in enumerate(recs) if r[0] in w['M'].get(k, ()) and
                     (self.off == 'top-cut' or self.ticket(w, r[0]) <= cut)], default=0)
        best = (-1, recs[start][1] if recs else table, not recs)
        for t, value, i in self.ranked(w, k, start):
            mine = conn is not None and self.off != 'writers' and conn in self.who(w, recs[i][0])
            mine |= conn is not None and conn == self.who(w, recs[i][0])[0]
            if t and (t <= cut or mine) and t >= best[0]:
                best = (t, value, i == len(recs) - 1)
        return best[1], best[2]

    def newest(self, w, k):
        return self.see(w, k, 1 << 30)

    def settled(self, w, k):
        return self.newest(w, k)[1] and all(self.ticket(w, r[0]) > 0 for r in w['K'][k][1])

    def level(self, w, value):  # how new a value of any key is, in groups
        return w['T'].get(value[0], 0)

    # ---- cleanup of one shard, as far as it goes (atomic_collapse_impl, then atomic_release_behind)
    def clean(self, w, k, floor, cutoff, ev=None):
        table, recs = w['K'][k]
        recs = [list(r) for r in recs]
        below = lambda t: t > 0 and (self.off == 'floor' or t < floor) and t <= cutoff
        tick = lambda r: self.ticket(w, r[0])
        n = 0
        while n < len(recs) and (tick(recs[n]) < 0 or below(tick(recs[n]))):
            n += 1
        top = max([tick(r) for r in recs[:n]], default=0)
        if n and not any(0 < tick(r) < top for r in recs[n:]):
            w['K'][k] = (recs[n][1] if n < len(recs) else table, tuple(map(tuple, recs[:n])))
            winner = max([(t, i, v) for t, v, i in self.ranked(w, k)], default=(0, 0, recs[0][1]))[2]
            if self.S.lone and self.off != 'lone-front':
                w['L'][k] = max(w['L'].get(k, 0), top)
            recs = recs[n:]
            if recs:
                recs[0][1] = winner
            else:
                table = winner
        i = 1
        while i < len(recs):
            t, letter = tick(recs[i]), recs[i][0]
            last = i == len(recs) - 1
            if t < 0:
                if self.off == 'withdraw':
                    i += 1
                    continue
                if last:
                    table = recs[i][1]
                else:
                    recs[i + 1][1] = recs[i][1]
            elif below(t):
                stay = self.off != 'lower-ticket' and any(0 < tick(r) < t for r in recs[i + 1:])
                stay |= last and self.off != 'newest-stays'
                stay |= not last and self.off != 'next-below' and not below(tick(recs[i + 1]))
                if stay:
                    i += 1
                    continue
                if last:
                    table = table  # 'newest-stays' is off: the older record's value is dropped
                elif self.off != 'pass-on':
                    recs[i + 1][1] = recs[i][1]
                if self.S.lone:
                    reached = cutoff if self.off == 'lone-bound' else min(cutoff, floor - 1)
                    w['L'][k] = max(w['L'].get(k, 0), reached)
            else:
                i += 1
                continue
            del recs[i]
            i = 1          # an earlier record can have waited for this one
        w['K'][k] = (table, tuple(map(tuple, recs)))
        if ev is None:
            return
        for i, r in enumerate(recs):   # "kept" needs a reason
            t = tick(r)
            if t < 0 and i or (below(t) and i < len(recs) - 1 and below(tick(recs[i + 1])) and
                               not any(0 < tick(x) < t for x in recs[i + 1:])):
                ev.append('OV:kept without a reason')

    # ---- writes
    def gate(self, w, k):
        """The save's write gate: the old value of a key is saved before the first write after the mark."""
        if w['save'][0] == 'marked' and k not in dict(w['save'][1]):
            self.dump(w, k, [])

    def dump(self, w, k, ev):
        w['save'] = ('marked', w['save'][1] + ((k, w['K'][k][0]),))

    def plain(self, w, letter, k, conn, ev):
        self.gate(w, k)
        table, recs = w['K'][k]
        decided = max([t for g, t in w['T'].items() if t > 0 and k in self.span[g]], default=0)
        w['X'][letter] = (k, 0, decided)
        # The points of those who have reserved the key: None, 0 while it is drawn, then the point.
        points = [w['P'][i].get('point') for kept, i in w['kept'] if kept == k]
        if not recs and not points:
            w['K'][k] = (table + letter, recs)
            return
        if recs and (self.off == 'place-kept' or
                     all(p is None or 0 < p < self.ticket(w, recs[-1][0]) for p in points)):
            top = recs[-1][0]
            group = top in w['T']
            t = self.ticket(w, top)
            shown = self.newest(w, k)[1] and self.see(w, k, t, conn)[1] or self.off == 'place-stale'
            if (not group or self.off == 'place-group') and shown and t > 0:
                if group:
                    ev.append('OV:the value that names an open record is replaced')
                w['K'][k] = (table + letter, recs)
                if not group and conn not in w['V'][top][1]:
                    w['V'][top] = (t, w['V'][top][1] + (conn,))
                w['X'][letter] = (k, 0 if self.off == 'reply' else t, decided)
                ev.append('in place')
                return
        value = self.newest(w, k)[0]
        w['drawn'] += 1
        w['V'][letter] = (w['drawn'], (conn,))
        w['X'][letter] = (k, w['drawn'], decided)
        w['K'][k] = (value + letter, recs + ((letter, table),))
        ev.append('version')

    # ---- what a reader must find
    def version(self, w, value):
        """The version that a value belongs to: the last of its letters that made one."""
        return next((c for c in reversed(value) if c in w['T'] or c in w['V']), None)

    def judge(self, w, p, conn, k, cut, ev):
        """One read, against what the rule promises and not against how the store finds it.
        `p['got']`: what this connection has read so far, in program order."""
        value = self.see(w, k, cut, conn)[0]
        made = {g: t for g, t in w['T'].items() if k in self.span[g]}
        made.update({c: t for c, (t, _) in w['V'].items() if w['X'][c][0] == k})
        want = max([t for t in made.values() if 0 < t <= cut], default=0)
        want = max([want] + [t for c, t in made.items() if t > 0 and conn in self.who(w, c)])
        mine = self.version(w, value)
        if (self.ticket(w, mine) if mine else 0) != want:
            ev.append('OV:a read point finds another version than its own')
        for write in p.get('must', ()):    # own writes; with strict order also all answered before
            if write in w['T']:
                shows = self.level(w, value) >= w['T'][write]
            else:
                shows = w['X'][write][0] != k or write in value or self.over(w, k, write, value)
            if not shows:
                ev.append('OV:a write that has to show is missing')
        for k0, v0 in p.get('got', ()):
            a, b = self.level(w, v0), self.level(w, value)
            if b < a or (k0 == k and b == a and len(value) < len(v0)):
                ev.append('OV:a later read is older than an earlier one')
            if p.get('whole') and a != b:
                ev.append('OV:half of a write over several keys')
        p['got'] = p.get('got', ()) + ((k, value),)
        if p.get('together') and len(p['got']) == 2:
            second, first = p['together']
            values = dict(p['got'])
            if second in values['q'] and first not in values['s'] and not self.over(w, 's', first, values['s']):
                ev.append('OV:a write shows without the one before it')

    def judge_lone(self, w, p, conn, keys, cut, ev):
        """A read without a read point may find any state from its coming until now, of all its keys the same."""
        values = [self.see(w, k, cut, conn)[0] for k in keys]
        for k, value in zip(keys, values):
            made = [t for g, t in w['T'].items() if k in self.span[g]] + [t for c, (t, _) in w['V'].items() if w['X'][c][0] == k]
            mine = self.version(w, value)
            if (self.ticket(w, mine) if mine else 0) < max([t for t in made if 0 < t <= p['came']], default=0):
                ev.append('OV:a read finds less than was there when it came')
        for g, t in w['T'].items():
            if t > 0 and all(k in self.span[g] for k in keys) and len({self.level(w, value) >= t for value in values}) > 1:
                ev.append('OV:half of a write over several keys')
        p['got'] = p.get('got', ()) + tuple(zip(keys, values))
        del p['came']

    def over(self, w, k, write, value):
        """A group that was decided after the write has replaced it."""
        return value[0] in w['T'] and w['T'][value[0]] > w['X'][write][2]

    # ---- steps
    def successors(self, st):
        out = []

        def step(label, fn):
            w, ev = self.thaw(st), []
            fn(w, ev)
            self.mark_tops(w)
            out.append((label, self.freeze(w), ev))
        w0 = self.thaw(st)
        stopped = w0['save'][0] == 'stopped'
        if w0['safe'] < w0['drawn']:
            step(('the watermark moves',), lambda w, ev: w.update(safe=w['drawn']))
        for k in self.S.keys:
            floor = min(w0['F'].values(), default=1 << 30)
            if k in w0['C']:
                def sweep(w, ev, k=k, floor=floor):
                    sample = w['C'].pop(k)
                    cut, fl = (w['safe'], sample) if self.off == 'cutoff-first' else (sample, floor)
                    self.clean(w, k, fl, cut, ev)
                step(('cleanup of', k), sweep)
            elif w0['K'][k][1]:
                probe = self.thaw(st)
                self.clean(probe, k, floor, w0['safe'])
                if probe['K'][k] != w0['K'][k] and self.S.coarse:
                    step(('cleanup of', k), lambda w, ev, k=k, floor=floor: self.clean(w, k, floor, w['safe'], ev))
                elif probe['K'][k] != w0['K'][k]:
                    step(('cleanup of', k, 'samples'), lambda w, ev, k=k, floor=floor: w['C'].update(
                        {k: floor if self.off == 'cutoff-first' else w['safe']}))
        for i, party in enumerate(self.S.parties):
            if not stopped or party[0] == 'save':
                getattr(self, 'do_' + party[0])(w0, i, party, step)
        return out

    def do_group(self, w0, i, party, step):
        _, letter, conn, keys, *opt = party
        p = w0['P'][i]
        done = p.get('in', '')
        if w0['T'][letter]:
            if self.strict and letter not in w0['acked'] and 0 < w0['T'][letter] <= w0['safe']:
                step((letter, 'is answered'), lambda w, ev: w.update(acked=w['acked'] + (letter,)))
            return
        for k in keys:
            # A task parks behind its own connection's undecided write (xshard_task_should_defer;
            # an EXEC in ex_execute.inc; atomic_exec_order_late counts a miss).
            if k in done or self.open_here(w0, conn, k):
                continue
            if w0['save'][0] != 'off' and not done and w0['save'][0] != 'over':
                continue     # the save's barrier

            def install(w, ev, k=k):
                self.gate(w, k)
                table, recs = w['K'][k]
                w['K'][k] = (letter, recs + ((letter, table),))
                w['P'][i]['in'] = done + k
            step((letter, 'is installed at', k), install)
        if len(done) == len(keys):
            def decide(w, ev):
                w['drawn'] += 1
                w['T'][letter] = w['drawn']
            step((letter, 'is decided'), decide)
        elif done and 'refusable' in opt:
            step((letter, 'is refused by another owner'), lambda w, ev: w['T'].update({letter: -1}))

    def open_here(self, w, conn, k):   # own undecided write on the key: the task parks
        return any(self.conn.get(r[0]) == conn and w['T'].get(r[0]) == 0 for r in w['K'][k][1])

    def answered(self, w, letter):
        return not self.strict or letter in w['acked']

    def do_conn(self, w0, i, party, step):
        """One connection: its commands run in this order. 'stamp' takes a read point for the reads
        behind it (default order), 'wait' waits for the replies so far, 'end' retires."""
        _, conn, ops = party
        p = w0['P'][i]
        for letter in p.get('must', ()):
            if self.strict and letter in w0['X'] and letter not in w0['acked'] and \
                    w0['X'][letter][1] <= w0['safe'] and w0['X'][letter][0]:
                step((letter, 'is answered'), lambda w, ev, letter=letter: w.update(acked=w['acked'] + (letter,)))
        if p['at'] == len(ops):
            return
        op, *arg = ops[p['at']]

        def go(fn):
            def run(w, ev):
                q = w['P'][i]
                q['at'] += 1
                fn(w, q, ev)
                if self.S.coarse and ops[q['at']:] == (('end',),):
                    q['at'] += 1
                    w['F'].pop(i, None)
            step((conn, op) + tuple(arg), run)
        if op == 'stamp':
            go(lambda w, q, ev: (q.update(cut=w['safe']), w['F'].update({i: w['safe'] + 1})))
        elif op == 'come':         # a read, and nothing of its connection is under way: it holds nothing
            go(lambda w, q, ev: q.update(came=w['safe']))
        elif op == 'lone':         # its keys lie in one shard, and the shard has one word for all its keys
            if not any(self.open_here(w0, conn, k) for k in arg):
                go(lambda w, q, ev: self.judge_lone(
                    w, q, conn, arg, max(q['came'], 0 if self.off == 'lone' else max(w['L'].values(), default=0)), ev))
        elif op == 'confirm':      # publish, then look at the watermark again
            go(lambda w, q, ev: (q.update(cut=w['safe']), w['F'].update({i: w['safe'] + 1})))
        elif op == 'write':
            letter, k = arg
            if not self.open_here(w0, conn, k):
                go(lambda w, q, ev: (self.plain(w, letter, k, conn, ev), q.update(must=q.get('must', ()) + (letter,))))
        elif op == 'issue':        # strict: every write answered by now has to show
            go(lambda w, q, ev: q.update(must=q.get('must', ()) + w['acked']))
        elif op in ('read', 'mget'):
            if not any(self.open_here(w0, conn, k) for k in arg):
                def read(w, q, ev):
                    for k in arg:
                        cut = w['safe'] if self.strict and not q.get('whole') else q['cut']
                        self.judge(w, q, conn, k, cut, ev)
                go(read)
        elif op == 'whole':
            go(lambda w, q, ev: q.update(whole=1))
        elif op == 'together':     # one connection's second write must not show without its first
            go(lambda w, q, ev: q.update(together=tuple(arg)))
        elif op == 'wait':
            if all(self.answered(w0, letter) for letter in p.get('must', ())):
                go(lambda w, q, ev: None)
        elif op == 'keep':
            go(lambda w, q, ev: w.update(kept=w['kept'] + ((arg[0], i),)))
        elif op == 'mark':         # the last owner of a read-only EXEC draws its point: first it says so,
            go(lambda w, q, ev: None if self.off == 'mark-draw' else q.update(point=0))
        elif op == 'cut':
            go(lambda w, q, ev: q.update(cut=w['drawn']))
        elif op == 'show':         # and then the others can see it
            go(lambda w, q, ev: q.update(point=q['cut']))
        elif op == 'decided':
            if w0['safe'] >= p['cut']:
                go(lambda w, q, ev: None)
        elif op == 'end':
            go(lambda w, q, ev: (w['F'].pop(i, None), w.update(kept=()) if 'keep' in [o[0] for o in ops] else None))

    def do_paused(self, w0, i, party, step):
        """BITCOUNT s; GET s; GET q in one pipeline. The first pauses with its data; the reads
        run when their owners get to them. The IO looks at the connection at any time."""
        _, conn = party
        p = w0['P'][i]
        at = p['at']
        if at == 0:
            step((conn, 'stamps its pipeline'), lambda w, ev: (w['P'][i].update(at=1, cut=w['safe'], todo='bsq', count=0),
                                                              w['F'].update({i: w['safe'] + 1})))
            return
        todo = p['todo']

        def edit(label, fn):
            step((conn,) + label, lambda w, ev: fn(w, w['P'][i], ev))
        if 'b' in todo and at == 1:
            edit(('pauses with its value of s',), lambda w, q, ev: (
                self.judge(w, q, conn, 's', q['cut'], ev), q.update(at=2, count=1)))
        first, second = (3, 4) if self.off != 'count-first' else (4, 3)
        if at == 2 and self.S.coarse:
            edit(('the paused read ends',), lambda w, q, ev: q.update(at=4, count=0, todo=q['todo'].replace('b', '')))
        elif at == 2:
            edit(('the paused read ends: ' + ('count' if first == 3 else 'done'),), lambda w, q, ev: q.update(
                at=3, **({'count': 0} if first == 3 else {'todo': q['todo'].replace('b', '')})))
        if at == 3:
            edit(('the paused read ends: ' + ('done' if first == 3 else 'count'),), lambda w, q, ev: q.update(
                at=4, **({'todo': q['todo'].replace('b', '')} if first == 3 else {'count': 0})))
        for k in 'sq':
            if k in todo and (k == 'q' or at >= 2) and (k == 's' or 's' not in todo):
                edit(('reads', k), lambda w, q, ev, k=k: (
                    self.judge(w, q, conn, k, q['cut'], ev),
                    q.update(todo=q['todo'].replace(k, ''))))
        if i in w0['F']:
            unfinished = len(todo)
            if (p['count'] and (unfinished == p['count'] or self.off == 'all-paused')) or (not todo and at == 4):
                edit(('gives its read point back',), lambda w, q, ev: w['F'].pop(i))

    def do_save(self, w0, i, party, step):
        stage, saved = w0['save']
        groups = [(q, w0['P'][j]) for j, q in enumerate(self.S.parties) if q[0] == 'group']

        def to(label, stage, **more):
            step(('the save', label), lambda w, ev: w.update(save=(stage, ()), **more))
        if stage == 'off' and not w0['P'][i]['at']:
            step(('the save raises its barrier',), lambda w, ev: (w.update(save=('barrier', ())), w['P'][i].update(at=1)))
        elif stage == 'barrier':
            if all(not q.get('in') or w0['T'][g[1]] for g, q in groups) and w0['safe'] == w0['drawn']:
                to('finds no group open', 'stopped' if self.off == 'settle-early' else 'drained')
        elif stage in ('drained', 'stopped'):
            if self.off == 'settled' or all(self.settled(w0, k) for k in self.S.keys):
                def mark(w, ev):
                    w['P'][i]['want'] = tuple((k, self.newest(w, k)[0]) for k in self.S.keys)
                    w['save'] = ('marked', ())
                step(('the save marks',), mark)
        elif stage == 'marked':
            for k in self.S.keys:
                if k not in dict(saved):
                    step(('the save copies', k), lambda w, ev, k=k: self.dump(w, k, ev))
            if len(saved) == len(self.S.keys):
                def over(w, ev):
                    if dict(w['save'][1]) != dict(w['P'][i]['want']):
                        ev.append('OV:the save holds something else than the state at its mark')
                    w['save'] = ('over', ())
                step(('the save is over',), over)

    # ---- the end
    def final(self, st):
        w = self.thaw(st)
        for i, party in enumerate(self.S.parties):
            p = w['P'][i]
            if party[0] == 'group' and not w['T'][party[1]]:
                return False
            if party[0] == 'conn' and p['at'] < len(party[2]):
                return False
            if party[0] == 'paused' and (p['at'] < 4 or p['todo'] or i in w['F']):
                return False
            if party[0] == 'save' and w['save'][0] != 'over':
                return False
        return w['safe'] == w['drawn'] and not any(recs for _, recs in w['K'].values())

    def invariant_errors(self, st):
        if not self.final(st):
            return []
        w, bad = self.thaw(st), []
        for letter, (k, _, _) in w['X'].items():
            value = w['K'][k][0]
            if letter not in value and not self.over(w, k, letter, value):
                bad.append('OV:a write is lost')
        for k in self.S.keys:
            if self.level(w, w['K'][k][0]) != max([0] + [t for g, t in w['T'].items() if k in self.span[g]]):
                bad.append('OV:not the newest write at the end')
        return bad

    def analyze(self, st, succ):
        return set(), []


def group(letter, conn, keys='sq', *opt):
    return ('group', letter, conn, keys) + opt


def conn(name, *ops):
    return ('conn', name, ops)


MGET = (('stamp',), ('confirm',), ('whole',), ('read', 's'), ('read', 'q'), ('end',))
EXEC = (('stamp',), ('keep', 's'), ('keep', 'q'), ('mark',), ('cut',), ('show',), ('decided',), ('together', 'd', 'c'), ('read', 's'),
        ('read', 'q'), ('end',))
SCHEDULES = [
    # (schedule, engines, {rule taken out: what must go wrong})
    (Row('own write', group('G', 'M'), conn('Z', ('write', 'z', 's')),
         conn('X', ('stamp',), ('write', 'x', 's'), ('read', 's'), ('read', 's', ), ('end',))),
     ('default', 'strict'), {'writers': 'has to show is missing', 'place-group': 'names an open record',
                             'place-stale': 'lost'}),
    (Row('whole or not at all', group('G', 'M'), group('H', 'N', 'sq', 'refusable'), conn('Z', ('write', 'z', 's')),
         conn('R', *MGET[:1] + MGET[2:]), coarse=True),
     ('default',), {'floor': 'half of a write', 'withdraw': 'kept without'}),
    (Row('taking a read point', group('G', 'M'), group('H', 'N'), conn('R', *MGET)),
     ('default',), {'cutoff-first': 'half of a write', 'top-decided': 'another version', 'top-order': 'another version',
                    'top-cut': 'another version'}),
    (Row('answered means visible', group('G', 'M', 's'), conn('Z', ('write', 'z', 's')), conn('X', ('write', 'x', 's'), ('wait',)),
         conn('Y', ('issue',), ('read', 's')), keys='s'),
     ('strict',), {'reply': 'has to show is missing'}),
    (Row('open write below decided ones', group('U', 'M', 'sq', 'refusable'), group('G', 'N', 's'), group('H', 'O', 's'),
         conn('Z', ('write', 'z', 's')), conn('R', ('stamp',), ('read', 's'), ('end',)), coarse=True),
     ('default',), {'pass-on': '', 'newest-stays': '', 'lower-ticket': '', 'next-below': 'another version'}),
    # The second read of R comes while the first is under way, so it has a read point.
    (Row('read without a read point', group('U', 'M', 's', 'refusable'), group('G', 'N', 's'), group('H', 'O', 's'),
         conn('R', ('come',), ('stamp',), ('confirm',), ('lone', 's'), ('read', 's'), ('end',)), keys='s'),
     ('default',), {'lone': 'less than was there', 'lone-bound': 'later read is older'}),
    # Of the two versions of G one can leave. The other one stands behind that of U, which is open.
    (Row('two keys without a read point', group('U', 'M', 'q', 'refusable'), group('G', 'N'), conn('R', ('come',), ('lone', 's', 'q'))),
     ('default',), {'lone-front': 'half of a write'}),
    (Row('one connection, two groups', group('U', 'M'), group('E', 'M', 's'), group('N', 'N', 's')), ('default',), {}),
    # Both keys have a version that a plain write could change, when the EXEC comes.
    (Row('read-only EXEC', group('G', 'M'), conn('A', ('write', 'a', 's'), ('write', 'b', 'q'), ('write', 'c', 's'), ('write', 'd', 'q')),
         conn('E', *EXEC), coarse=True),
     ('default',), {'place-kept': 'without the one before it'}),
    # Only one of them has. While the point is drawn, the other key gets a version, and this one could be changed in place.
    (Row('while an EXEC draws', group('G', 'M'), conn('A', ('write', 'a', 'q'), ('write', 'c', 's'), ('write', 'd', 'q')),
         conn('E', *EXEC), coarse=True),
     ('default',), {'mark-draw': 'without the one before it'}),
    (Row('paused read', group('G', 'M'), group('H', 'N'), ('paused', 'P')),
     ('default',), {'all-paused': 'another version', 'count-first': 'another version'}),
    (Row('save', group('G', 'M', 'sq', 'refusable'), conn('Z', ('write', 'z', 's')), conn('R', *MGET), ('save',)),
     ('default',), {'settled': 'the save holds', 'settle-early': 'stuck'}),
    (Row('all together', group('G', 'M', 'sq', 'refusable'), conn('X', ('stamp',), ('write', 'x', 's'), ('read', 's'), ('end',)),
         conn('R', *MGET[:1] + MGET[2:]), ('paused', 'P'), ('save',), coarse=True),
     ('default', 'strict'), {}),
]


def explore(job):
    index, engine, rule = job
    return w12.explore(SCHEDULES[index][0], engine, 'any', rule, w12.LIMIT, True)


def run_versions(out=None, short=False):
    check_source()
    if short:      # a million states, most of the time of the whole run
        SCHEDULES[-1] = (SCHEDULES[-1][0], ('default',), SCHEDULES[-1][2])
        print('without the strict run of "%s"' % SCHEDULES[-1][0].name)
    w12.Model = Versions
    w12.label_text = lambda S, label: ' '.join(map(str, label))
    w12.describe_state = lambda S, st: [str(dict(zip(Versions.NAMES, st)))]
    w12.is_conflict = lambda e: e.startswith('OV:')
    runs, broken = [], []
    jobs = [(i, engine, rule) for i, (_, engines, controls) in enumerate(SCHEDULES)
            for rule in ('as built', *controls) for engine in engines]
    # The runs are independent. The largest are at the end of the list.
    with futures.ProcessPoolExecutor(len(os.sched_getaffinity(0)), multiprocessing.get_context('fork')) as pool:
        found = {job: pool.submit(explore, job) for job in reversed(jobs)}
        found = {job: found[job].result() for job in jobs}
    for i, (row, engines, controls) in enumerate(SCHEDULES):
        for engine in engines:
            r = found[i, engine, 'as built']
            runs.append(r)
            wrong = {**r['order_violation_events'], **r['model_invariant_errors']}
            ok = r['complete'] and r['finals'] and not wrong and not r['deadlock_states'] and not r['stuck_states']
            print('%-30s %-8s %8d states  %s' % (row.name, engine, r['states'], 'holds' if ok else 'BROKEN %s stuck=%d complete=%s' % (
                wrong, r['stuck_states'], r['complete'])), flush=True)
            if not ok:
                broken.append((row.name, engine))
                for e, t in r.get('witness_traces', {}).items():
                    print('   ', e, *t, sep='\n      ')
                for t in r.get('first_stuck', r.get('first_deadlock', {})).get('trace', ()):
                    print('      ', t)
        for rule, words in controls.items():
            hit = []
            for engine in engines:
                r = found[i, engine, rule]
                runs.append(r)
                wrong = sorted({**r['order_violation_events'], **r['model_invariant_errors']})
                if r['stuck_states']:
                    wrong.append('OV:stuck')
                hit += [e[3:] for e in wrong if words in e]
                if rule == 'writers' and r.get('witness_traces'):
                    trace = r['witness_traces'].get('OV:a write that has to show is missing')
            print('   without %-14s %s' % (rule + ':', '; '.join(sorted(set(hit))) or 'NOTHING BREAKS'), flush=True)
            if not hit:
                broken.append((row.name, 'without ' + rule))
            if rule == 'writers':
                print('      the original regression:', *(trace or ['NOT FOUND']), sep='\n        ')
                if not trace:
                    broken.append(('own write', 'the known case'))
    missing = set(RULES) - {rule for _, _, controls in SCHEDULES for rule in controls}
    assert not missing, 'rules without a control: %s' % missing
    if out:
        Path(out).write_text(json.dumps(runs, indent=2) + '\n')
    print('versions model: %s, %d runs, %d states' % ('PASS' if not broken else 'FAIL %s' % broken, len(runs),
                                                     sum(r['states'] for r in runs)))
    return bool(broken)


if __name__ == '__main__':
    if sys.argv[1:2] == ['versions']:
        sys.exit(run_versions(*[a for a in sys.argv[2:3] if a != 'short'], short='short' in sys.argv[2:]))
    run()
