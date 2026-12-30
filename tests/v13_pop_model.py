#!/usr/bin/env python3
"""Pops from the first of several keys that has something, with values: docs/design/blocking-commands.md. python3 -B, no server.

Every order of the steps, for small sizes. Each key is a shard of its own, its owner does one thing at a time. The parties:

  pop    LMPOP: the visits of txn_pop.inc with their claims, the give-up and the second attempt
  waits  BLPOP: it begins at its first key, with the claims of LMPOP, or by registering at all its keys (blocking_prepare).
         A client that waits is served by the owner to whom something comes, if no owner of a key before that one owes
         it a look; otherwise the command goes the way of LMPOP and keeps its places
  push   a single write, and the look at the clients that wait at its key, in one visit. It waits while a unit has the key
  move   LMOVE a b as a unit: claims on both keys, one part after the other, the decision, then the claims go back
  copy   COPY a b: claims a for reading, b for writing
  exec   WATCH a, and an EXEC that claims it and runs if nobody has said since that it has changed
  swap   SWAPDB or DEBUG RELOAD: every key has another content at once. It begins when nothing else runs, and what comes later waits
         for its end. Each owner marks its keys, and when all have done that, each asks everyone who waits (blocking_swap_step)
A unit that claims sends back a pop that is still looking (the older one does so, and ages can be either way).

Checked:
  WRONG   a pop takes from a key, and from the moment when its owner got hold of it until then there was none at which all keys
          before that one were empty. Or it answers that nothing is there although something is. What is there: whatever
          has been decided; a part of a move does not count alone, and a push counts from the end of its visit.
          Or a move or copy is decided although its source is no longer as it was when it was read.
          Or an EXEC runs although the key has changed since its WATCH
  LOST    everything has come to rest, a client waits, and one of its keys has something
  STUCK   everything has come to rest, and a command has no answer
  OWED    everything has come to rest, and an owner still promises a look: from then on every client at its keys takes the long way
  CIRCLE  from here on nothing ever comes to rest (looked for where the graph is small enough)
Without each of the rules its scenario has to fail.
"""
import concurrent.futures
import os
import sys

LIMIT = 6_000_000
SMALL = 200_000  # states up to which circles are looked for
RULES = {  # what it says, and the scenario that fails without it
    'claims': ('what a pop has found empty is claimed until it is over', 'two pops, two pushes'),
    'first': ('an owner takes only if it knows that every key before this one is empty', 'three keys, a pop'),
    'settled': ('a key that a unit is changing is not called empty before that unit is over', 'two keys of one owner, a move'),
    'gives up': ('if the element has gone meanwhile, the command begins again and does not go on with the next key',
                 'four keys, a pop and a push'),
    'asked': ('an owner serves a waiting client from a later key only if nobody owes it a look', 'a wait and a move'),
    'claims owe': ('a unit that is about to write to a key where clients wait owes them a look', 'a wait and a move'),
    'late owes': ('so does one that was there before the client was put down', 'a wait and a move'),
    'passed over': ('an owner owes the look as long as it could not ask the client that is first', 'two waits, two pushes'),
    'waits its turn': ('an owner does not serve a client from a key that a unit holds', 'a wait where something is, and a copy'),
    'word': ('who comes to a waiting command while it runs leaves word, and is told to ask again', 'a wait that runs for nothing'),
    'looks back': ('who has left word looks whether the client waits again by now', 'a wait that runs for nothing'),
    'by name': ('the places of a client that is put down anew are called by name, also behind somebody who stays',
                'a wait behind another, and a move'),
    'tells': ('a pop tells who watches its key when it takes, also if it holds claims itself', 'a watch, a pop and a copy'),
    'looks last': ('an EXEC looks at what it watches when it has its claims', 'a watch and a move'),
    'swap says': ('a swap owes everyone who waits a look before anybody is served', 'a wait and a swap'),
    'holds': ('that lasts until the owner has asked them: what is only owed is settled by its next pass', 'a wait and a swap'),
    'hands on': ('whoever takes the claim of a decided unit out of the line asks the clients at the key again', 'a wait and a move'),
    'stays': ('a client that an owner has called keeps its places at the others', 'a wait where something is, and a copy'),
    'round over': ('at the end of such a round the client asks who has left word meanwhile', 'a wait that runs for nothing'),
    'anew': ('each round of putting a client down begins without what was heard in the last one', 'a wait that is called in vain'),
}
# keys: owner of each key. What is there at the start. The commands.
SCENARIOS = {
    'two pops, two pushes': ((0, 1), ('', ''), [('pop', (0, 1)), ('pop', (1, 0)), ('push', 0), ('push', 1)]),
    'pop beside a move': ((0, 1), ('', 'x'), [('pop', (0, 1)), ('move', 1, 0), ('push', 1)]),
    'pop beside two moves': ((0, 1), ('x', ''), [('pop', (0, 1)), ('move', 0, 1), ('move', 1, 0)]),
    'pop beside a copy': ((0, 1), ('', 'x'), [('pop', (0, 1)), ('copy', 1, 0), ('pop', (1,))]),
    'three keys, a move': ((0, 1, 0), ('', '', 'x'), [('pop', (0, 1, 2)), ('move', 2, 1), ('push', 0)]),
    'three keys, a pop': ((0, 1, 2), ('', 'x', 'y'), [('pop', (0, 1, 2)), ('pop', (1,)), ('move', 2, 0)]),
    'four keys, a pop and a push': ((0, 1, 2, 3), ('', '', 'x', 'y'), [('pop', (0, 1, 2, 3)), ('pop', (2,)), ('push', 2)]),
    'two keys of one owner, a move': ((0, 1, 0), ('x', '', 'y'), [('pop', (0, 2)), ('move', 0, 1), ('push', 0)]),
    'a wait and a push': ((0, 1), ('', ''), [('waits', (0, 1)), ('push', 1), ('push', 0)]),
    'a wait and a move': ((0, 1, 2), ('', '', 'x'), [('waits', (0, 1)), ('move', 2, 0), ('push', 1)]),
    'a wait and a move to its last key': ((0, 1, 2), ('', '', 'x'), [('waits', (0, 1)), ('move', 2, 1), ('push', 0)]),
    'two waits, two pushes': ((0, 1), ('', ''), [('waits', (0, 1)), ('waits', (1, 0)), ('push', 0), ('push', 1)]),
    'two waits in one order': ((0, 1), ('', ''), [('waits', (0, 1)), ('waits', (0, 1)), ('push', 0), ('push', 1)]),
    'two waits, a push': ((0, 1), ('', ''), [('waits', (0, 1)), ('waits', (1, 0)), ('push', 1)]),
    'a wait at two keys of one owner': ((0, 1, 0), ('', '', ''), [('waits', (0, 1, 2)), ('push', 2), ('push', 0)]),
    'a wait beside a pop': ((0, 1), ('', ''), [('waits', (0, 1)), ('pop', (1, 0)), ('push', 1), ('push', 1)]),
    'a wait that runs for nothing': ((0, 1, 2), ('', '', ''), [('waits', (0, 1)), ('move', 0, 2), ('push', 1), ('pop', (1,)), ('push', 0)]),
    'a wait that is called in vain': ((0, 1), ('', ''), [('waits', (0, 1)), ('push', 0), ('pop', (0,)), ('push', 1)]),
    'a wait where something is': ((0, 1), ('', 'x'), [('waits', (0, 1)), ('pop', (1,)), ('push', 0), ('push', 1)]),
    'a wait where something is, and a copy': ((0, 1), ('', 'x'), [('waits', (0, 1)), ('copy', 1, 0), ('push', 1)]),
    'a wait behind another, and a move': ((0, 1, 2), ('x', '', ''), [('waits', (1,)), ('waits', (0, 1)), ('move', 0, 2), ('push', 1)]),
    'a watch, a pop and a copy': ((0, 1, 2), ('x', '', ''), [('pop', (1, 0)), ('exec', 0), ('copy', 0, 2)]),
    'a watch and a move': ((0, 1), ('x', ''), [('move', 0, 1), ('exec', 0), ('pop', (1, 0))]),
    'a watch and a wait': ((0, 1), ('', ''), [('waits', (1, 0)), ('exec', 0), ('push', 0)]),
    'a wait and a swap': ((0, 1), ('', ''), [('waits', (0, 1)), ('swap', ('x', 'y'))]),
    'two waits, a swap and a push': ((0, 1), ('', ''), [('waits', (0, 1)), ('waits', (1, 0)), ('swap', ('x', 'y')), ('push', 0)]),
    'a wait, a swap and a move': ((0, 1, 2), ('', '', 'x'), [('waits', (0, 1)), ('swap', ('', 'y', 'z')), ('move', 2, 0)]),
    'a wait and two swaps': ((0, 1), ('', ''), [('waits', (0, 1)), ('swap', ('', 'y')), ('swap', ('x', '')), ('push', 1)]),
}
IDLE, LOOK, ACT, OVER, PLACE, CALLED, SERVED, PARKED, ANSWERED = (
    'idle', 'look', 'act', 'over', 'place', 'called', 'served', 'parked', 'answered')


class Fault(Exception):
    pass


class Unit:
    """A command. `todo` are the owners that have yet to look, to act or to put the client down in this wave."""
    names = ('at', 'phase', 'todo', 'wrote', 'empty', 'there', 'take', 'attempt', 'took', 'placed', 'owed', 'step', 'good')

    def __init__(self, values):
        for n, v in zip(self.names, values):
            setattr(self, n, v)

    def freeze(self):
        return tuple(getattr(self, n) for n in self.names)


FRESH = (IDLE, 'placing', (), (), frozenset(), frozenset(), -1, 1, False, False, False, 0, False)


class World:
    def __init__(self, state):
        vals, decided, claims, units, line, marks, busy, left = state
        self.vals, self.decided, self.claims = list(vals), list(decided), [set(c) for c in claims]
        self.units = [Unit(u) for u in units]
        self.line = [list(q) for q in line]
        # Of each key: it has a turn to come, somebody was passed over in the last one, its owner owes a look.
        self.dirty, self.passed, self.owes = ([m[i] for m in marks] for i in range(3))
        self.busy = list(busy)  # of each owner: the client that it is serving, or -1
        self.left = left        # (command, key, stage): about to leave word (0), to look back (1), to take a place away (2)

    def freeze(self):
        return (tuple(self.vals), tuple(self.decided), tuple(frozenset(c) for c in self.claims),
                tuple(u.freeze() for u in self.units), tuple(tuple(q) for q in self.line),
                tuple(zip(self.dirty, self.passed, self.owes)), tuple(self.busy), self.left)


class Model:
    def __init__(self, scenario, without=None):
        self.owner, self.first, self.cmds = SCENARIOS[scenario]
        self.on = {r: r != without for r in RULES}

    def start(self):
        n = len(self.owner)
        return (self.first, self.first, (frozenset(),) * n, tuple(FRESH for _ in self.cmds), ((),) * n,
                ((False,) * 3,) * n, (-1,) * (max(self.owner) + 1), frozenset())

    # ---------------- claims ----------------
    def held(self, w, pid, k, modes='RW'):
        return any(p != pid and m in modes for p, m in w.claims[k])

    def give_back(self, w, pid):
        for k, c in enumerate(w.claims):
            if any(e[0] == pid for e in c):
                self.release(w, pid, k)

    def release(self, w, pid, k):
        w.claims[k] -= {e for e in w.claims[k] if e[0] == pid}
        if self.on['hands on']:
            w.dirty[k] |= bool(w.line[k])
        elif w.line[k]:
            w.left |= {(pid, k, 3)}   # any command took it out: only the word of the commit is still to come
        self.settle(w, k)

    def make_way(self, w, pid, wanted):
        """Claims of others that stand against these. A pop that still looks is sent back, the others are waited for."""
        against = {p for k, m in wanted for p, n in w.claims[k] if p != pid and 'W' in (m, n)}
        if any(self.cmds[p][0] not in ('pop', 'waits') or w.units[p].phase != 'placing' or w.units[p].at == ACT
               for p in against):
            return False
        for p in against:
            self.again(w, p)
        for k, m in wanted:
            w.claims[k].add((pid, m))
            if m == 'W' and w.line[k] and self.on['claims owe']:
                w.owes[k] = True
        return True

    # ---------------- the way with claims (txn_pop.inc) ----------------
    def begin(self, w, pid, attempt):
        u, keys = w.units[pid], self.cmds[pid][1]
        kept = (u.placed, u.owed)
        u.__init__(FRESH)
        u.placed, u.owed = kept
        u.at, u.attempt = LOOK, attempt
        u.todo = self.owners(keys, range(len(keys)))
        if attempt == 1:
            u.todo = u.todo[:1]

    def owners(self, keys, positions):
        return tuple(dict.fromkeys(self.owner[keys[i]] for i in positions))

    def again(self, w, pid):
        self.give_back(w, pid)
        self.begin(w, pid, 2)

    def nothing(self, w, keys, i):
        return not any(w.decided[keys[j]] for j in range(i))

    def take(self, w, pid, i):
        u, keys = w.units[pid], self.cmds[pid][1]
        k = keys[i]
        o = self.owner[k]
        if not w.vals[k]:
            if self.on['gives up']:
                return self.again(w, pid)
            u.there -= {i}
            if not u.there:
                return self.again(w, pid)
            u.at, u.phase, u.take = ACT, 'acting', min(u.there)
            u.todo = (o, self.owner[keys[u.take]])
            return
        if not self.nothing(w, keys, i) or w.decided[k] != w.vals[k]:
            raise Fault('WRONG: %d takes from key %d, decided is %s' % (pid, k, w.decided))
        w.vals[k] = w.decided[k] = w.vals[k][1:]
        self.changed(w, k, self.on['tells'] or not any(p == pid for p, _ in w.claims[k]))
        u.took, u.phase = True, 'taken'

    def changed(self, w, k, told=True):
        """Others can see the change of this key from here on. Who watches it is told in the same step."""
        for pid, cmd in enumerate(self.cmds):
            if cmd == ('exec', k) and w.units[pid].at in (PLACE, ACT):
                w.units[pid].good = True
                w.units[pid].owed |= told

    def look(self, w, pid, o, out):
        """One visit of owner o. It ends, or the claims are written down and it can have to wait for them."""
        u, keys = w.units[pid], self.cmds[pid][1]
        here = [i for i, k in enumerate(keys) if self.owner[k] == o]
        written = dict(u.wrote)
        free = lambda i: not self.on['first'] or all(j in here or j in u.empty for j in range(i))
        if u.attempt == 1 and o not in written:
            there = next((i for i in here if w.vals[keys[i]]), None)
            before = [i for i in here if there is None or i < there]
            settled = not self.on['settled'] or not any(self.held(w, pid, keys[i], 'W') for i in before)
            wants = [(keys[i], 'R') for i in before] if self.on['claims'] else []
            if there is not None and settled and free(there):
                if self.held(w, pid, keys[there]):
                    wants.append((keys[there], 'W'))
                else:
                    self.take(w, pid, there)
                    return self.visited(w, pid, o, out)
            u.wrote += ((o, tuple(wants)),)
            out.append(w)
            return
        wants = written[o] if u.attempt == 1 else tuple((keys[i], 'W') for i in here)
        if not self.make_way(w, pid, wants):
            return
        there = None
        for i in here:
            if w.vals[keys[i]]:
                there = i
                break
            if self.on['claims'] and not any(keys[i] == k for k, _ in wants):
                self.again(w, pid)
                out.append(w)
                return
            u.empty |= {i}
        if there is not None:
            u.there |= {there}
            if u.attempt == 1 and free(there) and not self.held(w, pid, keys[there]):
                self.take(w, pid, there)
        self.visited(w, pid, o, out)

    def visited(self, w, pid, o, out):
        u = w.units[pid]
        if o in u.todo:
            u.todo = tuple(x for x in u.todo if x != o)
        out.append(w)

    def decide(self, w, pid):
        """The last visit of a wave has ended."""
        u, (kind, keys) = w.units[pid], self.cmds[pid]
        if u.took:
            return self.answered(w, pid)
        if u.at == LOOK:
            rest = self.owners(keys, range(len(keys)))[1:]
            if u.attempt == 1 and u.step == 0 and rest:
                u.step, u.todo = 1, rest
                return
            u.phase = 'acting'
            if u.there:
                u.at, u.take = ACT, min(u.there)
                u.todo = (self.owner[keys[u.take]],)
                return
            if not self.nothing(w, keys, len(keys)):
                raise Fault('WRONG: %d finds nothing, decided is %s' % (pid, w.decided))
        if kind == 'pop':
            self.answered(w, pid)
        else:
            u.at = OVER

    def act(self, w, pid, o, out):
        u, keys = w.units[pid], self.cmds[pid][1]
        if u.attempt == 1 and self.held(w, pid, keys[u.take]):
            self.again(w, pid)
            out.append(w)
            return
        before = u.attempt
        self.take(w, pid, u.take)
        if u.attempt != before:   # it has begun again: this owner has to look anew
            out.append(w)
            return
        self.visited(w, pid, o, out)

    def answered(self, w, pid):
        w.units[pid].at = ANSWERED
        for k in self.cmds[pid][1]:
            if pid in w.line[k]:
                w.left |= {(pid, k, 2)}

    # ---------------- the client that waits (blocking.inc) ----------------
    def register(self, w, pid):
        u, keys = w.units[pid], self.cmds[pid][1]
        kept, heard = u.owed, u.there if not self.on['anew'] else frozenset()
        u.__init__(FRESH)
        u.at, u.owed, u.there, u.todo = PLACE, kept, heard, self.owners(keys, range(len(keys)))

    def put_down(self, w, pid, o, out):
        """The visit of the registering wave: it is put into the line of each key that is empty."""
        u, keys = w.units[pid], self.cmds[pid][1]
        for i, k in enumerate(keys):
            if self.owner[k] != o:
                continue
            if w.decided[k]:
                u.there |= {i}
            elif pid not in w.line[k]:
                w.line[k].append(pid)
                if self.held(w, pid, k, 'W') and self.on['late owes']:
                    w.owes[k] = True
        self.visited(w, pid, o, out)

    def call(self, w, pid):
        """Everybody has put it down. It waits, or the owner of the first key that has something is called."""
        u = w.units[pid]
        if u.there:
            u.at, u.take = CALLED, min(u.there)
        else:
            u.at, u.placed = PARKED, True
            if self.on['round over']:
                self.told(w, pid)

    def serve(self, w, pid, i):
        """An owner has got hold of the client: from here on it is busy with it."""
        u, keys = w.units[pid], self.cmds[pid][1]
        u.at, u.take, u.step, u.good = SERVED, i, 0, self.nothing(w, keys, i)
        w.busy[self.owner[keys[i]]] = pid

    def serving(self, w, pid):
        """Its next step: a look at one of the keys before, or the element."""
        u, keys = w.units[pid], self.cmds[pid][1]
        i, k = u.take, keys[u.take]
        o = self.owner[k]
        u.good |= self.nothing(w, keys, i)
        if u.step < i:
            j = keys[u.step]
            away = w.owes[j] if self.owner[j] != o else self.held(w, pid, j, 'W')
            if self.owner[j] == o and w.vals[j] and not away:
                u.take = u.step   # this one comes first
            elif away and self.on['asked']:
                w.busy[o] = -1
                self.begin(w, pid, 1)
                self.over_here(w, pid, k)
            else:
                u.step += 1
            return
        if w.vals[k] and self.held(w, pid, k) and self.on['waits its turn']:
            w.busy[o] = -1
            self.begin(w, pid, 1)
            self.over_here(w, pid, k)
            return
        if not w.vals[k]:
            w.busy[o] = -1
            if u.placed:
                u.at = PARKED
                self.told(w, pid)
            else:
                self.register(w, pid)
            return
        if not u.good:
            raise Fault('WRONG: %d takes from key %d, decided is %s' % (pid, k, w.decided))
        w.vals[k] = w.vals[k][1:]
        self.changed(w, k)
        w.busy[o] = -1
        self.answered(w, pid)
        if pid in w.line[k]:
            w.left -= {(pid, k, 2)}
            w.line[k].remove(pid)
        self.turn(w, k)

    def turn(self, w, k):
        """The owner asks whoever is first at this key, as long as there is something."""
        w.dirty[k] = w.passed[k] = False
        pid = w.line[k][0] if w.line[k] and w.vals[k] else -1
        if pid >= 0 and w.units[pid].at == PARKED:
            if self.held(w, pid, k) and self.on['waits its turn']:
                w.passed[k] = w.owes[k] = True   # the end of those claims wakes the key
            else:
                self.serve(w, pid, self.cmds[pid][1].index(k))
                return
        elif pid >= 0 and w.units[pid].at == CALLED and not self.on['stays']:
            w.line[k].remove(pid)
        elif pid >= 0 and w.units[pid].at != ANSWERED:
            if w.units[pid].at == PLACE:
                w.units[pid].there |= {self.cmds[pid][1].index(k)}
            self.over_here(w, pid, k)
        self.visible(w, k)
        self.settle(w, k)

    def over_here(self, w, pid, k):
        """The first client here is busy elsewhere: whoever holds it is told, and nobody behind it was asked."""
        if self.on['passed over'] and pid in w.line[k]:
            w.passed[k] = w.owes[k] = True
        w.left |= {(pid, k, 0)}
        self.visible(w, k)

    def visible(self, w, k):
        if not any(m == 'W' for _, m in w.claims[k]):
            w.decided[k] = w.vals[k]   # a push counts from here on

    def settle(self, w, k):
        if w.owes[k] and not w.dirty[k] and not w.passed[k] and not any(m == 'W' for _, m in w.claims[k]) and \
                not any(x[1] == k and x[2] < 3 for x in w.left):
            w.owes[k] = False

    def told(self, w, pid):
        """It waits again. Whoever has left word is told to ask."""
        u = w.units[pid]
        if u.owed:
            u.owed = False
            for k in self.cmds[pid][1]:
                w.dirty[k] = True

    # ---------------- the databases change places (blocking_swap_step) ----------------
    def swap(self, state, pid, u, content, out):
        w = World(state)
        waited = tuple(dict.fromkeys(self.owner[k] for k, line in enumerate(state[4]) if line))
        if u.at == IDLE:
            if any(v[0] not in (IDLE, PARKED, ANSWERED) and self.cmds[p][0] != 'exec' or v[0] == PARKED and v[11] == 9 or v[0] == ACT
                   for p, v in enumerate(state[3])) or any(state[2]) or any(p >= 0 for p in state[6]) or any(x[2] < 2 for x in state[7]):
                return   # it waits for what has begun
            for k, v in enumerate(content):
                w.vals[k] = w.decided[k] = v
                self.changed(w, k)
            w.units[pid].at, w.units[pid].todo = LOOK, waited
            out.append(w)
        elif u.at in (LOOK, ACT) and u.todo:
            for o in u.todo:
                w = World(state)
                w.units[pid].todo = tuple(x for x in u.todo if x != o)
                for k, line in enumerate(state[4]):
                    if line and self.owner[k] == o:
                        w.owes[k] |= self.on['swap says'] or u.at == ACT
                        w.dirty[k] |= self.on['swap says'] and self.on['holds'] or u.at == ACT
                out.append(w)
        elif u.at in (LOOK, ACT):
            w.units[pid].at, w.units[pid].todo = (ACT, waited) if u.at == LOOK else (ANSWERED, ())
            out.append(w)

    # ---------------- every next state ----------------
    def successors(self, state):
        out = []
        fresh = lambda: World(state)
        idle = lambda o: state[6][o] < 0
        # A swap: LOOK is DatabasePlace, nobody is served. ACT is DatabaseServe. No command begins before its end.
        steps = [state[3][pid][0] for pid, cmd in enumerate(self.cmds) if cmd[0] == 'swap']
        boundary, kept = any(at in (LOOK, ACT) for at in steps), LOOK in steps
        for pid, cmd in enumerate(self.cmds):
            u = Unit(state[3][pid])
            kind = cmd[0]
            if kind == 'swap':
                self.swap(state, pid, u, cmd[1], out)
            elif boundary and u.at == IDLE:
                continue
            elif kind in ('pop', 'waits'):
                if u.at == IDLE:
                    w = fresh()
                    self.begin(w, pid, 1)
                    out.append(w)
                    if kind == 'pop':              # or all owners look at once
                        w = fresh()
                        self.begin(w, pid, 1)
                        w.units[pid].step, w.units[pid].todo = 1, self.owners(cmd[1], range(len(cmd[1])))
                        out.append(w)
                    else:
                        w = fresh()
                        self.register(w, pid)
                        out.append(w)
                        k = cmd[1][0]
                        if idle(self.owner[k]) and w.vals[k] and not self.held(fresh(), pid, k):  # its first key alone
                            w = fresh()
                            self.take(w, pid, 0)
                            self.answered(w, pid)
                            out.append(w)
                elif u.at in (LOOK, ACT) and (not u.todo or u.took):
                    w = fresh()
                    self.decide(w, pid)
                    out.append(w)
                elif u.at == PLACE and not u.todo:
                    w = fresh()
                    self.call(w, pid)
                    out.append(w)
                elif u.at in (LOOK, ACT, PLACE):
                    for o in u.todo:
                        if idle(o):
                            {LOOK: self.look, ACT: self.act, PLACE: self.put_down}[u.at](fresh(), pid, o, out)
                elif u.at == CALLED and idle(self.owner[cmd[1][u.take]]):
                    w = fresh()
                    self.serve(w, pid, u.take)
                    out.append(w)
                elif u.at == SERVED:
                    w = fresh()
                    self.serving(w, pid)
                    out.append(w)
                elif u.at == OVER:                 # the IO lets it wait again, and then looks whether it is owed a turn
                    w = fresh()
                    here = [k for k, q in enumerate(w.line) if pid in q]
                    if u.placed:
                        w.units[pid].at, w.units[pid].step = PARKED, 9
                    elif here:                     # it is put down anew when its old places are gone
                        if u.step != 8:
                            w.units[pid].step = 8
                            w.left |= {(pid, k, 2) for k in here}
                    elif not any(p == pid for c in w.claims for p, _ in c):
                        self.register(w, pid)
                    out.append(w)
                elif u.at == PARKED and u.step == 9:
                    w = fresh()
                    w.units[pid].step = 0
                    self.told(w, pid)
                    out.append(w)
                for k, c in enumerate(state[2]):   # the claims of a finished unit go back, owner by owner
                    if u.at in (OVER, PARKED, ANSWERED) and any(p == pid for p, _ in c) and idle(self.owner[k]):
                        w = fresh()
                        self.release(w, pid, k)
                        out.append(w)
            elif kind == 'push':
                k = cmd[1]
                if u.at == IDLE and not state[2][k] and idle(self.owner[k]):
                    w = fresh()
                    w.vals[k] += 'p'
                    self.changed(w, k)
                    w.units[pid].at = ANSWERED
                    self.turn(w, k)
                    out.append(w)
            elif kind == 'exec':
                k = cmd[1]
                if u.at == IDLE and idle(self.owner[k]) and not self.held(fresh(), pid, k):
                    w = fresh()
                    w.units[pid].at = PLACE        # it watches
                    out.append(w)
                elif u.at == PLACE and idle(self.owner[k]):
                    w = fresh()
                    if not self.on['looks last'] and not u.step:
                        w.units[pid].step, w.units[pid].took = 1, u.owed
                        out.append(w)
                    elif self.make_way(w, pid, [(k, 'W')]):
                        w.units[pid].at = ACT
                        out.append(w)
                elif u.at == ACT and idle(self.owner[k]):
                    w = fresh()
                    if u.good and not (u.owed if self.on['looks last'] else u.took):
                        raise Fault('WRONG: EXEC %d runs, and key %d has changed since its WATCH' % (pid, k))
                    w.units[pid].at = ANSWERED
                    out.append(w)
                if u.at == ANSWERED and any(p == pid for p, _ in state[2][k]) and idle(self.owner[k]):
                    w = fresh()
                    self.release(w, pid, k)
                    out.append(w)
            else:                                  # move and copy
                a, b = cmd[1:]
                if u.at == IDLE:
                    w = fresh()
                    if self.make_way(w, pid, [(a, 'W' if kind == 'move' else 'R'), (b, 'W')]):
                        w.units[pid].at = ACT
                        w.units[pid].wrote = (w.vals[a][:1] if kind == 'move' else w.vals[a],)
                        out.append(w)
                elif u.at == ACT and u.step < 2:   # its two parts, in both orders
                    for part in (0, 1):
                        if part not in u.todo and idle(self.owner[(a, b)[part]]):
                            w = fresh()
                            v = w.units[pid]
                            v.todo += (part,)
                            v.step += 1
                            if u.wrote[0] and part == 0 and kind == 'move':
                                w.vals[a] = w.vals[a][1:]
                            if u.wrote[0] and part == 1:
                                w.vals[b] = w.vals[b] + u.wrote[0] if kind == 'move' else u.wrote[0]
                            out.append(w)
                elif u.at == ACT:
                    w = fresh()
                    if w.vals[a] != (u.wrote[0] if kind == 'copy' else w.decided[a][1:]):
                        raise Fault('WRONG: %s %d is decided, and its source is %s by now' % (kind, pid, w.vals[a]))
                    for k in (a, b):
                        if w.decided[k] != w.vals[k]:
                            w.decided[k] = w.vals[k]
                            self.changed(w, k)
                    w.units[pid].at = ANSWERED
                    out.append(w)
                for k, c in enumerate(state[2]):
                    if u.at == ANSWERED and any(p == pid for p, _ in c) and idle(self.owner[k]):
                        w = fresh()
                        self.release(w, pid, k)
                        out.append(w)
        for k, (dirty, passed, owes) in enumerate(state[5]):
            if idle(self.owner[k]) and (dirty and not kept or owes and not dirty):
                w = fresh()
                self.turn(w, k) if dirty else self.settle(w, k)
                out.append(w)
        for pid, k, stage in state[7] if not kept else ():
            w = fresh()
            w.left -= {(pid, k, stage)}
            if stage == 0:
                w.units[pid].owed |= self.on['word']
                w.left |= {(pid, k, 1)}
            elif stage == 1:
                w.dirty[k] |= self.on['looks back'] and w.units[pid].at == PARKED
            elif stage == 3:
                w.dirty[k] = True
            elif not idle(self.owner[k]):
                continue
            else:                                  # the note that the wait has ended, or is put down anew
                if pid in w.line[k] and (self.on['by name'] or w.line[k][0] == pid or w.units[pid].at != OVER):
                    w.line[k].remove(pid)
                w.dirty[k] = True
            self.settle(w, k)
            out.append(w)
        return {s for s in (w.freeze() for w in out) if s != state}

    def rest(self, state):
        """Nothing goes on any more: is that right?"""
        for pid, cmd in enumerate(self.cmds):
            at = state[3][pid][0]
            if at == PARKED and cmd[0] == 'waits':
                if any(state[1][k] for k in cmd[1]):
                    raise Fault('LOST: %d waits at %s, decided is %s' % (pid, cmd[1], state[1]))
            elif at != ANSWERED:
                raise Fault('STUCK: %d is at %s' % (pid, at))
        for k, (_, passed, _) in enumerate(state[5]):   # (a flag without a reason is taken back by the owner's next pass)
            if passed and state[4][k]:
                raise Fault('OWED: the look at key %d that nobody will take' % k)


def circle(graph):
    """From every state an end can be reached, or some of the commands go round for ever."""
    before = {}
    for state, after in graph.items():
        for s in after:
            before.setdefault(s, []).append(state)
    todo = [state for state, after in graph.items() if not after]
    fine = set(todo)
    while todo:
        for s in before.get(todo.pop(), ()):
            if s not in fine:
                fine.add(s)
                todo.append(s)
    if len(fine) < len(graph):
        raise Fault('CIRCLE: from %d of %d states on nothing comes to rest' % (len(graph) - len(fine), len(graph)))


def explore(scenario, without=None):
    m = Model(scenario, without)
    start = m.start()
    seen, todo = {start}, [start]
    n = {'ends': 0, 'waits': 0, 'again': 0, 'served': 0}
    fault, graph = '', {}
    try:
        while todo and len(seen) <= LIMIT:
            state = todo.pop()
            after = m.successors(state)
            if len(seen) > SMALL:
                graph = None
            if graph is not None:
                graph[state] = after
            if not after:
                m.rest(state)
                n['ends'] += 1
                n['waits'] += any(u[0] == PARKED for u in state[3])
            n['again'] += any(u[7] > 1 for u in state[3])
            n['served'] += any(p >= 0 for p in state[6])
            for s in after - seen:
                seen.add(s)
                todo.append(s)
        if todo:
            fault = 'INCOMPLETE'
        elif graph:
            circle(graph)
    except Fault as e:
        fault = str(e)
    return len(seen), n, fault


def main():
    ok = True
    names = sys.argv[1:] or list(SCENARIOS)
    with concurrent.futures.ProcessPoolExecutor(len(os.sched_getaffinity(0))) as pool:
        runs = [pool.submit(explore, name) for name in names]
        without = [pool.submit(explore, scenario, rule) for rule, (_, scenario) in RULES.items()]
        for name, run in zip(names, runs):
            states, n, fault = run.result()
            ok &= not fault
            print('%-37s %7d states, %4d ends (%2d with a client that waits), %6d in a second attempt, %6d while an owner serves  %s' % (
                name, states, n['ends'], n['waits'], n['again'], n['served'], fault or 'ok'), flush=True)
        for (rule, (words, _)), run in zip(RULES.items(), without):
            fault = run.result()[2]
            ok &= bool(fault) and fault != 'INCOMPLETE'
            print('without "%s" (%s): %s' % (rule, words, fault or 'NO FAULT'), flush=True)
    print('PASS' if ok else 'FAIL')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
