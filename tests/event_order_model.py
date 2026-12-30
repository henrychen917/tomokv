#!/usr/bin/env python3
"""Every order of the steps in which keyspace events reach a subscriber (docs/design/keyspace-events.md).

Two workers. Each serves one connection and is the home of some of the channels. The connections send single writes
and writes over both keys, at once or one after the other. One subscriber listens to all channels, or two share them.
Every step of the code that another worker can see is a step here; what a worker does in one go stays in one go.

Checked in every state: an event is delivered only after those of the earlier changes of its key, and after those of
the earlier commands of its connection, unless such a command waits for somebody else's change. No state may be stuck before everything is delivered. Then each rule is taken out in turn, and each time one of
these must fail. First of all the conditions are looked up in src/, so that the model stays about the code."""
from pathlib import Path
import re
import sys
import time

WAITS, ENDED, SURE = 'waits', 'ended', -1  # SURE: the number of a unit that is sure to end
RULES = {
    'place when changed': 'the place is taken when the connection gets to the event, not when the key is changed',
    'keys closed until placed': 'a write over several keys is decided before it has taken its places',
    'claims': 'a write over several keys does not keep others from them until it is decided',
    'placed when installed': 'a script takes its places while it runs, before its changes keep an old value from lapsing',
    'an MSET is placed with its ticket': 'an MSET takes its places first and its ticket later',
    'a write beside it too': 'a write that draws its ticket beside an undecided MSET takes its place later',
    'numbers': 'whoever comes later stands behind, also if somebody already stands behind it',
    'number grows': 'a number is fixed when the first place is taken',
    'look again under the lock': 'the chain registers without looking again',
    'held back at the home': 'a link goes through its home as soon as it comes, whoever is ahead',
    'said when it goes': 'the home says that a unit has gone through when its link comes, though it holds it back',
    'last home only': 'a unit that has gone through its home lets others go through another home, too',
    'one home at a time': 'the links of a unit to several homes are under way together',
    'behind the ended': 'a unit has ended when its own links are delivered, whoever is still ahead of it',
    'posted before ended': 'a home counts a delivery as placed, and ends the unit, before it has posted the delivery',
    'mail before own': 'a home hands its own subscribers an event past what other homes have posted for them',
    'the dropped keep their place': 'a refused write leaves its places at once',
    'own chains in order': 'the chains of a connection do not know each other',
    'behind the sure': 'a unit that is sure to end can be passed because of its number, like any other',
}
LIMIT = 6_000_000


class Case:
    """conns: for each connection a list of commands. 'aX': write key a, event X. 'a+b': both keys, with claims. 'a!b':
    the same, refused after the places are taken. 'a&b': an MSET. It has no claims, and its ticket says which of the
    writes to its keys come before it. 'a?b': without claims, as with --atomic 0 or a read that meets lapsed values on two
    shards: its places come one by one, and their order beside others is open, but everything has to end. 'a.': the value of the key lapses, which claims do not stop but an installed
    change does. piped: all commands are sent at once and those of different keys run in any
    order. strict: sent at once, run in order. one by one: the next command is sent after the reply to the last.
    channels: (home, subscribers) of the channel of a key or of an event. ticks: the clock moves with every change.
    at_home: the subscribers live on the two workers, so one home reaches them directly and the other by mail."""
    def __init__(self, name, conns, mode, channels, ticks=True, at_home=False):
        self.name, self.mode, self.ticks, self.at_home = name, mode, ticks, at_home
        self.units, self.conn, self.where = [], [], []
        self.keys = ''.join(sorted({key for commands in conns for text in commands for key in text if key.islower()}))
        for c, commands in enumerate(conns):
            self.conn.append(list(range(len(self.units), len(self.units) + len(commands))))
            for text in commands:
                if len(text) == 2:
                    self.units.append(('lapse' if text[1] == '.' else 'write', ((text[0], text[1]),)))
                else:
                    self.units.append(({'!': 'refused', '+': 'group', '&': 'mset', '?': 'loose'}[text[1]],
                                       ((text[0], 'S'), (text[2], 'S'))))
                self.where.append(c)
        self.links = [tuple((key, *channels[name]) for key, event in changes for name in (key, event)
                            if name in channels) if kind != 'refused' else ()
                      for kind, changes in self.units]  # of each unit: (key, home, subscribers)


def order(case, off, trace=None, limit=LIMIT):
    """Walk every order. Returns (states, what went wrong or None). trace: a list that gets the way to the fault."""
    n = len(case.units)
    rule = {name: name != off for name in RULES}
    keys = case.keys
    #  done[u]: how far the execution is; hist[k]: the changes of a key; last[k]: the end of its line; clock
    #  unit u: number, somebody behind, at, after, followers, next link, under way, home of those, which worker goes on
    #  when it has waited; for the judge: whether it was sure to end when it retired; at the home: links that are held
    #  back, how many have gone and have no place yet, whether the last one has gone
    #  worker w: doing, inbox, own mail, batch being read, outbox for each subscriber's worker, released
    #  conn c: commands retired, the last unit that was sure to end; got[u]: (link, subscriber) delivered
    start = ((0,) * n, ((),) * len(keys), (-1,) * len(keys), 0,
             tuple((0, False, WAITS, (), (), 0, 0, None, w, False, (), 0, False) for w in case.where),
             ((None, (), (), ((), ()), (), ()),) * 2,
             ((0, None),) * 2, ((),) * n)
    places = ('place 0', 'place 1')
    claimed = ('claim', 'install', 'decide', *places) if not rule['keys closed until placed'] else \
              ('claim', 'install', *places, 'decide') if rule['placed when installed'] else \
              ('claim', *places, 'install', 'decide')
    STEPS = {'write': ('ticket', 'handler'), 'lapse': ('lapse',), 'group': claimed, 'refused': claimed, 'loose': places,
             'mset': ('install 0', 'install 1', *(() if rule['an MSET is placed with its ticket'] else places), 'decide')}

    def tick(clock):
        return clock + 1 if case.ticks else 1

    def finished(done, u):
        return done[u] == len(STEPS[case.units[u][0]])

    def at_key(done, key, but, kinds, begun=lambda u: 1):
        """Is there such a write on this key that has begun and is not decided?"""
        return any(u != but and case.units[u][0] in kinds and any(k == key for k, _ in case.units[u][1]) and
                   begun(u) <= done[u] <= STEPS[case.units[u][0]].index('decide') for u in range(n))

    def closed(done, key, but):
        return rule['claims'] and at_key(done, key, but, ('group', 'refused'))

    def mset(done, key, but):
        return at_key(done, key, but, ('mset',), lambda u: 1 + [k for k, _ in case.units[u][1]].index(key))

    def busy(done, key, but):
        """The owner of the key is in the middle of another command."""
        return any(u != but and case.units[u][0] == 'write' and case.units[u][1][0][0] == key and done[u] == 1
                   for u in range(n))

    def follow(units, u, first):
        """NotifyPlace::follow: units after u has taken its stand behind first, or None if it may not."""
        mine, ahead = units[u], units[first]
        number, fixed = mine[:2]
        if number <= ahead[0]:
            if fixed and rule['numbers']:
                return None
            number = ahead[0] + 1
        units = list(units)
        units[first] = (ahead[0], True) + ahead[2:]
        units[u] = (number, fixed, mine[2], tuple(sorted({*mine[3], first}))) + mine[4:]
        return units

    def settle(units, u):
        """NotifyPlace::settle. The judge notes it, too, whatever the rules are."""
        units = list(units)
        sure = all(units[v][2] == ENDED or units[v][9] for v in units[u][3])
        units[u] = ((SURE, True) if sure and rule['behind the sure'] else units[u][:2]) + units[u][2:9] + (sure,) + units[u][10:]
        return units

    def place(units, last, u, key, clock):
        """notify_take_place: the event of `key` takes its place. Returns units and last."""
        units = list(units)
        if not units[u][0]:
            units[u] = (tick(clock),) + units[u][1:]
        k = keys.index(key)
        if last[k] == u:
            return units, last
        if last[k] >= 0:
            units = follow(units, u, last[k]) or units
            if last[k] not in units[u][3]:
                return units, last
        if not rule['number grows']:
            units[u] = units[u][:1] + (True,) + units[u][2:]
        return units, last[:k] + (u,) + last[k + 1:]

    def change(workers, w, **new):
        names = ('doing', 'inbox', 'batch', 'outbox', 'released', 'mail')
        return tuple(tuple(new.get(name, old) for name, old in zip(names, x)) if y == w else x
                     for y, x in enumerate(workers))

    def post(workers, to, message):
        return change(workers, to, inbox=workers[to][1] + (message,))

    def release(units, workers, u, by, to):
        """NotifyPlace::move: the unit is at `to`, and its followers may look again, each where it has begun to wait."""
        units = tuple(units)
        followers = units[u][4]
        units = units[:u] + (units[u][:2] + (to,) + units[u][3:4] + ((),) + units[u][5:],) + units[u + 1:]
        for f in followers:
            if units[f][8] == by:
                workers = change(workers, by, released=workers[by][4] + (f,))
            else:
                workers = post(workers, units[f][8], ('go on', f))
        return units, workers

    def successors(s):
        done, hist, last, clock, units, workers, conns, got = s

        # ---- the owners: every command that may run now makes one step -----------------------------------------
        for c, commands in enumerate(case.conn):
            for i, u in enumerate(commands):
                kind, changes = case.units[u]
                mine = {k for k, _ in changes}
                ready = (case.mode == 'piped' and all(finished(done, v) or not mine & {k for k, _ in case.units[v][1]}
                                                      for v in commands[:i]) or
                         case.mode == 'strict' and all(finished(done, v) for v in commands[:i]) or
                         case.mode == 'one by one' and conns[c][0] >= i)
                if finished(done, u) or not ready and not done[u]:
                    continue
                step, further = STEPS[kind][done[u]], 1
                h2, l2, c2, u2, w2 = hist, last, clock, units, workers
                if kind == 'write':
                    key = changes[0][0]
                    if busy(done, key, u) or closed(done, key, u):
                        continue
                    c2 = tick(clock)
                    if step == 'ticket' and (rule['a write beside it too'] or not mset(done, key, u)):
                        further = 2                  # nobody can come between
                    if not rule['place when changed']:
                        u2 = units[:u] + ((c2,) + units[u][1:],) + units[u + 1:]
                    elif step == 'handler' or further == 2:
                        u2, l2 = place(units, last, u, key, clock)
                elif step == 'claim':
                    if any(busy(done, k, u) or closed(done, k, u) or rule['claims'] and mset(done, k, u) for k in mine):
                        continue
                elif step == 'lapse':
                    key = changes[0][0]
                    if busy(done, key, u) or mset(done, key, u) or at_key(done, key, u, ('group', 'refused'),
                                                                         lambda x: STEPS['group'].index('install') + 1):
                        continue
                    c2 = tick(clock)
                    u2, l2 = place(units, last, u, key, clock)
                elif step == 'install':
                    pass                             # from here on the old value stays where it is
                elif step.startswith('install'):
                    key = changes[int(step[-1])][0]
                    if busy(done, key, u) or closed(done, key, u):
                        continue
                elif step.startswith('place'):
                    c2 = tick(clock)
                    u2, l2 = place(units, last, u, changes[int(step[-1])][0], clock)
                elif kind == 'mset':
                    c2 = tick(clock)
                    for k, _ in changes if rule['an MSET is placed with its ticket'] else ():
                        u2, l2 = place(u2, l2, u, k, clock)
                elif kind == 'refused':              # it will send nothing: ~NotifyTurn
                    if units[u][3] and rule['the dropped keep their place']:
                        u2, w2 = settle(units, u), change(workers, c, released=workers[c][4] + (u,))
                    else:
                        u2, w2 = release(units, workers, u, c, ENDED)
                        l2 = tuple(-1 if x == u else x for x in last)
                later = done[:u] + (done[u] + further,) + done[u + 1:]
                if step in ('ticket', 'lapse') or step == 'decide' and kind != 'refused' or (kind, step) == ('loose', 'place 1'):
                    h2 = tuple(h + (u,) if k in mine else h for k, h in zip(keys, hist))
                yield (step, u), (later, h2, l2, c2, tuple(u2), w2, conns, got)

        # ---- the workers ---------------------------------------------------------------------------------------
        for w in (0, 1):
            doing, inbox, batch, outbox, released, mail = workers[w]   # mail: posted here for subscriber w
            if doing:
                yield from go_on(s, w, *doing)
                continue

            def then(workers, units=units, last=last, conns=conns, got=got):
                return done, hist, last, clock, tuple(units), workers, conns, got

            def set_(u, **new):
                names = ('link', 'under', 'home', 'waits', 'sure', 'arrived', 'unplaced', 'gone')
                x = units[u]
                return units[:u] + (x[:5] + tuple(new.get(name, old) for name, old in zip(names, x[5:])),) + units[u + 1:]

            def again(u):
                """IoLoop::pubsub_notification_go_on"""
                return (u, 'go' if units[u][10] else 'over' if units[u][12] or not case.links[u] else 'send', 0)
            if released:
                yield ('released', released[0]), then(change(workers, w, released=released[1:], doing=again(released[0])))
            if batch:
                what, u, *_ = message = batch[0]
                if what == 'link':                   # pubsub_link_arrived
                    held = units[u][10]
                    u2, w2 = set_(u, arrived=held + (message[2],)), workers
                    if not rule['said when it goes'] and message[2] == len(case.links[u]) - 1:
                        u2, w2 = release(u2, w2, u, w, w)
                    yield message, then(change(w2, w, batch=batch[1:], doing=None if held else (u, 'go', 0)), u2)
                elif what == 'placed':               # pubsub_notification_continue
                    yield message, then(change(workers, w, batch=batch[1:], doing=(u, 'send', 0) if units[u][6] == 1 else None),
                                        set_(u, under=units[u][6] - 1))
                else:
                    yield message, then(change(workers, w, batch=batch[1:], doing=again(u)))
            elif inbox:
                yield 'mail', then(change(workers, w, batch=inbox, inbox=()))
            if mail:
                yield ('deliver', mail, w), then(change(workers, w, mail=()))
            for e in (0, 1):
                if not outbox[e]:
                    continue
                _, u, i, *counted = outbox[e][0]     # goes when the worker of the subscriber has room
                g2 = got[:u] + (tuple(sorted(got[u] + ((i, e),))),) + got[u + 1:]
                w2, u2 = change(workers, w, outbox=tuple(outbox[x][x == e:] for x in (0, 1))), units
                last_one = all((i, x) in g2[u] for x in case.links[u][i][2])
                if last_one:                         # pubsub_flush_outboxes: when the deliveries are posted
                    w2 = post(w2, case.where[u], ('placed', u))
                if last_one and not counted:
                    u2 = set_(u, unplaced=units[u][11] - 1)
                    if units[u][11] == 1 and units[u][12]:
                        w2 = change(w2, w, doing=(u, 'over', 0))
                if case.at_home and e != w:
                    yield ('post', u, i, e), then(change(w2, e, mail=w2[e][5] + ((u, i),)), u2, got=g2)
                else:
                    seen = (*(mail if rule['mail before own'] else ()), (u, i))
                    yield ('deliver', seen, e), then(change(w2, w, mail=tuple(x for x in mail if x not in seen)), u2, got=g2)
                if last_one and not counted and not rule['posted before ended']:
                    yield ('count', u, i, e), then(change(workers, w, outbox=tuple(
                        ((*outbox[x][0], True), *outbox[x][1:]) if x == e else outbox[x] for x in (0, 1)),
                        doing=(u, 'over', 0) if units[u][11] == 1 and units[u][12] else None), set_(u, unplaced=units[u][11] - 1))
            at, ahead = conns[w]
            if at < len(case.conn[w]) and finished(done, case.conn[w][at]):  # the next reply is done: retire it
                u = case.conn[w][at]
                if case.units[u][0] == 'refused':
                    yield ('retire', u), then(workers, conns=conns[:w] + ((at + 1, ahead),) + conns[w + 1:])
                    continue
                u2, l2 = units, last
                if not rule['place when changed']:
                    for k, _ in case.units[u][1]:
                        u2, l2 = place(u2, l2, u, k, clock)
                # notify_retire_batch_entry: behind the last sure one. Strict order has nobody who could wait in a circle
                if ahead is not None and rule['own chains in order']:
                    u2 = follow(u2, u, ahead) or u2
                u2 = settle(u2, u)
                yield ('retire', u), then(change(workers, w, doing=(u, 'send' if case.links[u] else 'over', 0)), u2, l2,
                                          conns[:w] + ((at + 1, u if u2[u][9] or case.mode == 'strict' else ahead),) + conns[w + 1:])

    def go_on(s, w, u, step, i, read=None):
        """What a worker does with one chain, one visible step at a time. send: the coordinator posts its links. go: its
        home looks who is ahead (i: which of them) and lets a link through. over: the same for the end of the unit."""
        done, hist, last, clock, units, workers, conns, got = s
        number, fixed, at, after, followers, link, under, home, waits, sure, arrived, unplaced, gone = units[u]
        links = case.links[u]

        def to(doing, units=units, workers=workers, last=last):
            return done, hist, last, clock, units, change(workers, w, doing=doing), conns, got

        def me(at=at, after=after, followers=followers, link=link, under=under, home=home, waits=waits, arrived=arrived,
               unplaced=unplaced, gone=gone):
            x = (number, fixed, at, after, followers, link, under, home, waits, sure, arrived, unplaced, gone)
            return units[:u] + (x,) + units[u + 1:]
        if step == 'send':
            if link == len(links) or under and links[link][1] != home and rule['one home at a time']:
                yield ('posted', u), to(None)
            else:
                target = links[link][1]
                yield ('post', u, link), to((u, 'send', 0), me(link=link + 1, under=under + 1, home=target),
                                            post(workers, target, ('link', u, link)))
        elif step == 'register':
            x = units[after[i]]
            if x[2] != read and rule['look again under the lock']:
                yield ('it has moved', u, after[i]), to((u, 'go' if arrived else 'over', i))
            else:
                u2 = me(waits=w)
                x = x[:4] + (x[4] + (u,),) + x[5:]
                yield ('register', u, after[i]), to(None, u2[:after[i]] + (x,) + u2[after[i] + 1:])
        elif step == 'go' and not arrived:
            yield ('through', u), to(None)
        elif i < len(after) and rule['held back at the home' if step == 'go' else 'behind the ended']:
            where = units[after[i]][2]
            if where == ENDED:
                yield ('ended', u, after[i]), to((u, step, i), me(after=after[:i] + after[i + 1:]))
            elif step == 'go' and (where == w or where != WAITS and not rule['last home only']):
                yield ('ahead', u, after[i]), to((u, step, i + 1))
            else:
                yield ('must wait', u, after[i]), to((u, 'register', i, where))
        elif step == 'go':                           # pubsub_links_go: only this worker sees what it does in this step
            final = arrived[0] == len(links) - 1
            u2, w2 = me(arrived=arrived[1:], unplaced=unplaced + 1, gone=final), workers
            if final and rule['said when it goes']:
                u2, w2 = release(u2, w2, u, w, w)
            outbox = w2[w][3]
            w2 = change(w2, w, outbox=tuple(outbox[e] + (('link', u, arrived[0]),) if e in links[arrived[0]][2] else outbox[e]
                                            for e in (0, 1)))
            yield ('goes', u, arrived[0]), to((u, 'go', 0), u2, w2)
        else:
            yield ('over', u), to(None, *release(units, workers, u, w, ENDED), last=tuple(-1 if x == u else x for x in last))

    def wrong(before, step):
        """What is wrong with these deliveries to one subscriber."""
        _, seen, e = step
        done, hist, last, clock, units, workers, conns, got = before
        lie = set(workers[e][5])                     # posted, but the subscriber has not got them
        for u, i in seen:
            lie.discard((u, i))

            def missing(v):
                return [j for j, (_, _, ears) in enumerate(case.links[v])
                        if e in ears and (v, j) != (u, i) and ((j, e) not in got[v] or (v, j) in lie)]
            key = case.links[u][i][0]
            line = hist[keys.index(key)]
            for v in line[:line.index(u)]:
                if any(case.links[v][j][0] == key for j in missing(v)) and 'loose' not in (case.units[u][0], case.units[v][0]):
                    return f'the event of unit {u} on key {key} comes before that of unit {v}'
            if any(j < i for j in missing(u)):
                return f'link {i} of unit {u} comes before an earlier one'
            mine = case.conn[case.where[u]]
            for v in filter(missing, mine[:mine.index(u)]):
                if units[v][9] or case.mode == 'strict':
                    return f'unit {u} passes unit {v} of its connection without a reason'
        return None

    came = {start: None}
    todo = [start]

    def way(s, *more):
        if trace is not None:
            trace[:] = more
            while came[s]:
                trace.insert(0, came[s][1])
                s = came[s][0]

    while todo:
        s = todo.pop()
        ends = True
        for step, after in successors(s):
            ends = False
            if any(ahead is not None and after[4][ahead][2] == ENDED for _, ahead in after[6]):  # it is no longer asked
                after = after[:6] + (tuple((i, None if ahead is None or after[4][ahead][2] == ENDED else ahead)
                                           for i, ahead in after[6]),) + after[7:]
            if step[0] == 'deliver':
                fault = wrong(s, step)
                if fault:
                    way(s, step)
                    return len(came), fault
            if after not in came:
                came[after] = (s, step) if trace is not None else None
                todo.append(after)
        if ends:
            waiting = [u for u in range(n) if len(s[7][u]) != sum(len(ears) for _, _, ears in case.links[u])]
            if waiting or set(s[2]) != {-1} or any(x[2] != ENDED for x in s[4]):
                way(s)
                return len(came), f'stuck: units {waiting} are never delivered' if waiting else 'a place is left behind'
        if len(came) > limit:
            return len(came), 'INCOMPLETE'
    return len(came), None


ALL = {'a': (0, (0,)), 'b': (1, (0,)), 'S': (1, (0,)), 'D': (0, (0,))}
KEYSPACE = {name: ALL[name] for name in 'ab'}
CASES = [
    Case('two connections, two keys, crossed', [['aS', 'bS'], ['bD', 'aD']], 'piped', KEYSPACE),
    Case('the same, one by one, both channels', [['aS', 'bS'], ['bD', 'aD']], 'one by one', ALL),
    Case('the same in strict order, both channels', [['aS', 'bS'], ['bD', 'aD']], 'strict', ALL),
    Case('the same with a clock that stands still', [['aS', 'bS'], ['bD', 'aD']], 'piped', KEYSPACE, ticks=False),
    Case('one key', [['aS', 'aD'], ['aS']], 'piped', ALL),
    Case('paired channels at one home', [['aS'], ['aD']], 'piped',
         {'a': (1, (0, 1)), 'S': (1, (1,)), 'D': (1, (0,))}, at_home=True),
    Case('one connection alone', [['aS', 'aD', 'bS', 'bD'], []], 'piped', KEYSPACE),
    Case('the same, the other one on a key of its own', [['aS', 'bS', 'bD'], ['cS']], 'piped',
         {'a': (0, (0,)), 'b': (1, (0,)), 'c': (0, (0,))}),
    Case('one key, two subscribers', [['aS'], ['aD', 'aE']], 'one by one',
         {'S': (0, (0,)), 'D': (0, (1,)), 'E': (1, (0,))}),
    Case('a write over both keys beside single ones', [['a+b'], ['aD', 'bD']], 'piped', ALL),
    Case('the same with a clock that stands still', [['a+b'], ['bS', 'bD']], 'piped', KEYSPACE, ticks=False),
    Case('two writes over both keys', [['a+b'], ['b+a']], 'piped', ALL),
    Case('single, then both keys; the reverse', [['aS', 'b+a'], ['bD']], 'one by one', KEYSPACE),
    Case('an MSET beside single writes', [['a&b'], ['aD', 'bD']], 'piped', KEYSPACE),
    Case('the same in strict order, both channels', [['a&b'], ['aD', 'bD']], 'strict', ALL),
    Case('two MSETs', [['a&b'], ['b&a']], 'piped', ALL),
    Case('an MSET beside a write with claims', [['a&b'], ['b+a']], 'piped', KEYSPACE),
    Case('single, then an MSET; the reverse', [['aS', 'b&a'], ['bD', 'aD']], 'piped', KEYSPACE),
    Case('a refused write between two others', [['aS', 'a!b'], ['aD', 'bD']], 'piped', KEYSPACE),
    Case('a refused write behind two channels', [['a!b'], ['aS', 'aD']], 'piped', ALL),
    Case('a write over both keys while a value lapses', [['a+b'], ['a.', 'b.']], 'piped', KEYSPACE),
    Case('two writes over both keys without claims', [['a?b'], ['b?a']], 'piped', ALL),
    Case('subscribers on the workers of the homes', [['aS', 'bS'], ['aD']], 'piped', {'a': (0, (0, 1)), 'b': (1, (0,)), 'D': (1, (0, 1))},
         at_home=True),
    Case('three commands, the second waits for somebody else', [['aS', 'bS', 'cS'], ['bD', 'cD']], 'piped',
         {'a': (0, (0,)), 'c': (1, (0,))}),
    Case('the same in strict order', [['aS', 'bS', 'cS'], ['bD', 'cD']], 'strict', {'a': (0, (0,)), 'c': (1, (0,))}),
]


# Where the code has each rule: file, a text that is there once, and what has to follow it in this order.
CODE = [
    ('place when changed', 'cmd/notify.inc', 'bool notify_append(',
                           'notify_take_place(server, unit, FlatStore::hash_key(key))', 'batch.append(std::move(record))'),
    ('keys closed until placed', 'cmd/scatter_engine.inc', 'void xshard_flush_commits_impl(', 'record_events(false)',
                                 'server.atomic_commit_batch(count,'),
    ('keys closed until placed', 'cmd/multi_execute.inc', 'notify_xshard_finished(shard, *command.op, *command.scatter)',
     'server.atomic_commit_group_cas(state.decision.epoch'),
    ('claims', 'cmd/scatter_engine.inc', 'const bool claimed_mset =',
               'atomic_write && kind != Kind::Mset) || claimed_mset)', 'txn_group_prepare(*state'),
    ('placed when installed', 'cmd/notify.inc', 'bool notify_append(',
                              '!notify_places_last(carrier) && notify_take_place('),
    ('placed when installed', 'cmd/script_escalation.inc', 'ScatterFinish script_group_final(',
                              'notify_place_script(server, state)', 'server.atomic_commit_reserve()'),
    ('an MSET is placed with its ticket', 'cmd/scatter_engine.inc', 'void xshard_flush_commits_impl(',
     'lines = notify_place_mset(server, *head)', 'server.atomic_commit_batch(count,', 'lines.clear()'),
    # in one order for all of them, or two could wait for each other: by shard, whatever the order of the groups
    ('an MSET is placed with its ticket', 'cmd/notify.inc', 'notify_place_mset(Server& server, ScatterState& state) {',
     'for (uint32_t shard = 0; shard < state.shard_slots; ++shard)', 'closed.emplace_back(', 'notify_take_place(unit,'),
    ('a write beside it too', 'cmd/atomics_glue.inc', 'uint64_t origin_conn_id, Op* op) {',
     'store.atomic_group_undecided(hash, key)) hold.emplace(shard, *carrier)',
     'atomic_writes_in_place(hash, key, newest)) { if (hold) hold->place(hash)', 'ticket = draw_over_groups(',
     'if (hold) hold->place(hash)', 'hold.reset()'),
    ('a write beside it too', 'cmd/atomics_glue.inc', 'bool xshard_plain_prepare(', 'hold.emplace(shard, op)',
     'atomic_writes_in_place(', 'if (hold) hold->place(recorded[0].hash)', 'ticket = draw_over_groups(',
     'if (hold && item.written) hold->place(item.hash)', 'hold.reset()'),
    ('numbers', 'core/pubsub_event.h', 'bool follow(', 'first->number.fetch_or(1', 'while (mine <= ahead)',
                'if (mine & 1) return false', 'after.push_back(first)'),
    ('number grows', 'core/pubsub_event.h', 'bool follow(', 'compare_exchange_weak(mine, ahead + 1'),
    ('look again under the lock', 'core/pubsub.inc', 'bool pubsub_notification_follows(', 'after[i]->wait(at, chain)'),
    ('look again under the lock', 'core/pubsub_event.h', 'inline bool NotifyPlace::wait(', 'lock(mutex)',
                                  'if (state.fetch_or(1, std::memory_order_acq_rel) >> 1 != seen) return false',
                                  'followers = chain'),
    ('held back at the home', 'core/pubsub.inc', 'void pubsub_links_go(',
     'if (!pubsub_notification_follows(chain, self_->id())) return pubsub_hold(*chain)', 'chain->arrived = std::exchange(link->next, nullptr)',
     'pubsub_home_publish(*link)'),
    ('said when it goes', 'core/pubsub.inc', 'void pubsub_links_go(', 'pubsub_notification_follows(chain, self_->id())',
     'link->op_id + publications == chain->items.size()', 'chain->turn.place()->move(self_->id())', 'pubsub_home_publish(*link)'),
    ('last home only', 'core/pubsub.inc', 'bool pubsub_notification_follows(', 'if (at == NotifyPlace::kEnded)',
                       'else if (at == home)'),
    ('one home at a time', 'core/pubsub.inc', 'void pubsub_notification_send(',
                           'if (chain->under_way && home != chain->home) return', 'pubsub_notification_post(chain)'),
    ('behind the ended', 'core/pubsub.inc', 'void pubsub_unit_over(',
                         'if (!pubsub_notification_follows(chain, NotifyPlace::kEnded)) return', '->move(NotifyPlace::kEnded)'),
    ('posted before ended', 'core/pubsub.inc', 'uint32_t pubsub_flush_outboxes() {', 'work += pubsub_place_deliveries(io, box)',
                            'pubsub_deliver_batch(box.deliveries, gone)', 'for (PubSubEvent* link : box.links)',
                            'pubsub_unit_over(chain)', 'pubsub_post(io, link)'),
    ('mail before own', 'core/pubsub.inc', 'uint32_t pubsub_flush_outboxes() {', 'const size_t left = box.deliveries.size()',
                        'if (std::exchange(pubsub_links_gone_, false)) { work += pubsub_drain_events()',
                        'pubsub_reserve_room(io, box, left, bytes)', 'pubsub_deliver_batch(box.deliveries, gone)'),
    ('mail before own', 'core/pubsub.inc', 'void pubsub_links_go(', 'pubsub_links_gone_ = true', 'pubsub_home_publish(*link)'),
    ('the dropped keep their place', 'cmd/notify.inc', 'void NotifyTurn::end()', 'if (loop && !unit.after.empty())',
                                     'loop->pubsub_notification_enqueue(', 'unit.move(NotifyPlace::kEnded)'),
    ('own chains in order', 'cmd/notify.inc', 'void notify_retire_batch_entry(', '(void)unit->follow(ahead->sure)',
     'if (unit->settle() || kStrictBuild) ahead->sure = unit', 'loop.pubsub_notification_enqueue('),
    ('behind the sure', 'core/pubsub_event.h', 'bool settle() {',
     'if (after[i]->at() != kEnded && after[i]->number.load(std::memory_order_relaxed) != 1) return false', 'number.store(1,'),
]


# The parser's window is independent of which worker ends each unit. Try even orders of ends
# that the delivery model rules out. The two can meet at any load, including a single large unit.
WINDOW = [
    ('every unit', 'cmd/notify.inc', 'void notify_retire_batch_entry(',
     'if (client && !chain->items.empty())', 'ahead->pending.push_back({unit, chain->items.size()})',
     'ahead->events += chain->items.size()', 'if (unit->settle() || kStrictBuild) ahead->sure = unit'),
    ('every publication', 'cmd/notify.inc', 'void NotifyAhead::clear_ended()',
     'std::erase_if(pending,', 'if (entry.place->at() != NotifyPlace::kEnded) return false', 'events -= entry.events'),
    ('all completions', 'cmd/notify.inc', 'bool IoLoop::notify_window_full(',
     'if (ahead.held) return true', 'ahead.clear_ended()', 'if (ahead.events < kRobWindow) return false'),
    ('writes only', 'cmd/climon.cc', 'bool IoLoop::climon_armed_gate(',
     'ahead->held || ahead->events >= kRobWindow', 'command_pause_write(op)', 'multi_pause_writes(*client)',
     'if (notify_window_full(*client)) return true'),
    ('whole prefix', 'cmd/notify.inc', 'bool IoLoop::notify_window_full(', 'size_t left = ahead.events',
     'for (const auto& entry : ahead.pending)', 'if (left <= kRobWindow / 2) break',
     'if (entry.place->at() != NotifyPlace::kEnded) (void)chain->turn.place()->follow(entry.place)', 'left -= entry.events'),
    ('register before sending', 'cmd/notify.inc', 'bool IoLoop::notify_window_full(', 'ahead.held = hold->client',
     'pubsub_notification_enqueue(std::move(chain))', 'return ahead.held != nullptr'),
    ('resume', 'cmd/notify.inc', 'bool IoLoop::notify_window_full(', 'if (!client || client->dead()) return',
     'client->events_ahead()->held.reset()', 'hold.loop->enqueue_serve(client)', 'hold.loop->mark_active(client)'),
    ('keep the owner', 'core/io_loop.h', 'bool client_transfer_ready(', 'client->events_ahead()->held', 'return false'),
    ('forget the client', 'net/conn.h', '~NotifyAhead()', 'if (held) *held = nullptr'),
]


def window(off=None):
    """One connection on either worker. The home of any retired unit can end it between any two
    steps, including the check for room and registration. A held client can close at any time."""
    total = 0
    for capacity, sizes, reads in [(2, (1, 1, 1, 2, 1), (2,)), (4, (2, 2, 1, 1, 5, 1), (3,)), (2, (3, 1, 1), ())]:
        def count(units):
            return sum(1 if off == 'every publication' else sizes[u] for u in units)

        # Admitted and retired frontiers, unended units, charged units (may include ended ones),
        # IO, selected prefix, IO owed a callback, client gone, callback still names client.
        # During registration the callback has no IO yet. -1 means it already ran.
        todo = [(0, 0, (), (), 0, (), None, False, False)]
        seen = set()
        while todo:
            state = todo.pop()
            if state in seen:
                continue
            seen.add(state)
            total += 1
            a, r, live, charged, io, prefix, wake, closed, named = state
            for u in live:
                todo.append((a, r, tuple(v for v in live if v != u), charged, io, prefix, wake, closed, named))
            if prefix and wake is None:  # the IO is still registering, the homes may be running
                immediate = not set(prefix).intersection(live)
                # A synchronous wake that runs before registration cannot clear the later mark.
                target = -1 if immediate and off == 'register before sending' else io
                todo.append((a, r, live, charged, io, prefix, target, False, True))
                continue
            if prefix and not set(prefix).intersection(live):
                if named and wake != -1:
                    if closed:
                        return total, 'completion touches a destroyed client'
                    if io != wake:
                        return total, 'completion on the wrong worker'
                    ready = off != 'resume'
                    todo.append((a, r, live, charged, io, () if ready else prefix,
                                 None if ready else -1, False, False))
                elif not closed and r == a and not live:
                    return total, 'room with no wake'
            if closed:
                continue
            if r < a:  # admitted work may always retire, even while the next write waits
                paid = charged if off == 'every unit' and r == 0 else charged + (r,)
                todo.append((a, r + 1, live + (r,), paid, io, prefix, wake, False, named))
            if not prefix or off == 'keep the owner':
                todo.append((a, r, live, charged, 1 - io, prefix, wake, False, named))
            if prefix:
                todo.append((a, r, live, charged, io, prefix, wake, True, named and off == 'forget the client'))
                continue
            if a == len(sizes) or a - r == capacity:
                continue
            check = (a not in reads or off == 'writes only') and count(charged) >= capacity
            remaining = charged
            if check:
                if off == 'all completions':
                    while remaining and remaining[0] not in live:
                        remaining = remaining[1:]
                else:
                    remaining = tuple(u for u in charged if u in live)
            park = check and count(remaining) >= capacity
            if park != (a not in reads and sum(sizes[u] for u in live) >= capacity):
                return total, 'write admitted with a full window, or unnecessary hold'
            if not park:
                todo.append((a + 1, r, live, remaining, io, (), None, False, False))
                continue
            n = 1
            while off != 'whole prefix' and count(remaining[n:]) > capacity // 2:
                n += 1
            if sum(sizes[u] for u in remaining[n:]) > capacity // 2:
                return total, 'more than half the original window can remain at wake'
            todo.append((a, r, live, remaining, io, remaining[:n], None, False, False))
    return total, None


COVER = [
    ('remember only every key', 'cmd/notify.inc', 'bool notify_heard(uint8_t route,',
     'coverage.heard(db)', 'table.visit(channel,', 'length <= channel.size() - key.n',
     'entry.first.size() == length + 1', "entry.first.back() == '*'", 'coverage.learn(db)'),
    ('one database and event', 'cmd/notify.inc', 'bool notify_heard(uint8_t route,',
     'route ? g_notify_events[static_cast<uint8_t>(event)] : g_notify_space', 'coverage.heard(db)'),
    ('forget on removal', 'cmd/notify.inc', 'void notify_subscription(',
     'g_notify_interest[route].change(', 'if (!added)', 'event.clear()', 'g_notify_space.clear()'),
    ('learn under the lock', 'cmd/prefix_table.h', 'void visit(std::string_view key,',
     'std::lock_guard lock(readers_[slot()].mutex)', 'take(length, found->second)'),
]


def coverage(off=None):
    """One bit per database for keyspace and per (database, kind) for keyevent. A narrow
    keyspace pattern matches just the first key. Visits and changes exclude each other."""
    todo = [(0, 0, 0)]  # subscriptions, learned bits, a learning visit that let go of its lock too soon
    seen = set()
    while todo:
        state = todo.pop()
        if state in seen:
            continue
        seen.add(state)
        active, learned, pending = state
        # space db0, space db1, event SET db0, event DEL db0 and a narrow pattern in db0
        for s in (1, 2, 4, 8, 16):
            if active & s:
                clear = (3 if s in (1, 2, 16) else 12) if off != 'forget on removal' else 0
                todo.append((active ^ s, learned & ~clear, pending))
            else:
                todo.append((active | s, learned, pending))
        if pending:
            todo.append((active, learned | pending, 0))
        for group in (1, 2, 4, 8):
            for key in (0, 1):
                match = active & group or (group == 1 and not key and active & 16)
                if learned & group and not match:
                    return len(seen), 'a subscription inferred for a channel nobody hears'
                if learned & group or not match:
                    continue
                if active & group or off == 'remember only every key':
                    bits = group if off != 'one database and event' else (3 if group < 4 else 12)
                    if off == 'learn under the lock':
                        todo.append((active, learned, bits))
                    else:
                        todo.append((active, learned | bits, pending))
    return len(seen), None


GROUP = [
    ('one destination', 'core/pubsub.inc', 'bool pubsub_notification_post(',
     '!chain->counted && !chain->completed && !item.reply', '!chain->items[end].reply',
     'pubsub_home_for(chain->items[end].channel) == chain->home', 'request->publications = end - chain->index'),
    ('each in order', 'core/pubsub.inc', 'void pubsub_links_go(', 'const uint32_t publications = link->publications',
     'pubsub_home_publish(*link)', 'i < publications', 'chain->items[link->op_id + i]', 'pubsub_home_publish(*link)'),
    ('one answer', 'core/pubsub.inc', 'void pubsub_publication_placed(',
     'if (!link->last_publication()) return', 'PubSubEventKind::NotificationContinue'),
    ('one deletion', 'core/pubsub.inc', 'void pubsub_blob_unref(',
     'blob->link && blob->link->last_publication()', 'pubsub_delete_event(blob->link)'),
]


def grouped(off=None):
    """One request. The home visits all its items in one step. An item without listeners
    counts as placed during that step. Each of the other items owes its last delivery,
    or at shutdown the release of its last blob reference."""
    from itertools import product
    states = 0
    for homes in ((0,), (0, 0), (0, 1), (0, 0, 0, 1), (0, 0, 0, 0)):
        end = next((i for i, h in enumerate(homes) if h != homes[0]), len(homes))
        if off == 'one destination':
            end = len(homes)
        if len(set(homes[:end])) != 1:
            return states, 'request crosses a home'
        for listeners in product((0, 1, 2), repeat=end):
            posted = list(range(end))
            if off == 'each in order':
                posted = posted[::-1]
            if posted != sorted(posted):
                return states, 'publication out of order'
            left = sum(bool(n) for n in listeners)
            todo = [(listeners, left, False, int(not left))]
            seen = set()
            while todo:
                state = todo.pop()
                if state in seen:
                    continue
                seen.add(state)
                states += 1
                pending, count, shutdown, done = state
                if done != int(not any(pending)):
                    return states, 'premature, missing or repeated answer or deletion'
                if not shutdown:
                    todo.append((pending, count, True, done))
                for i, n in enumerate(pending):
                    if n:
                        rest = pending[:i] + (n - 1,) + pending[i + 1:]
                        last = count == 1 or off == ('one deletion' if shutdown else 'one answer')
                        todo.append((rest, count - (n == 1), shutdown, done + (n == 1 and last)))
    return states, None


# The indivisible steps used by the smaller models.
ATOMIC = [
    ('read, learn and invalidate', 'cmd/notify.inc', 'struct NotifyCoverage {',
     'databases[db / bits].load(std::memory_order_acquire) & bit(db)',
     'databases[db / bits].fetch_or(bit(db), std::memory_order_relaxed)',
     'word.store(0, std::memory_order_release)'),
    ('exclude all visits on removal', 'cmd/prefix_table.h', 'void change(const std::string& prefix,',
     'i < std::size(readers_)', 'held[i] = std::unique_lock(readers_[i].mutex)', 'apply(entry->second)'),
    ('one atomic decrement per publication', 'core/pubsub_event.h', 'bool last_publication()',
     'std::atomic_ref(publications).fetch_sub(1, std::memory_order_acq_rel) == 1'),
    ('one return per blob', 'core/pubsub.inc', 'void pubsub_delivery_placed(',
     'if (--blob.unplaced == 0)', 'std::exchange(blob.link, nullptr)'),
]


def missing_in_code():
    """The rules that src/ does not have where CODE says."""
    texts = {}
    for name, path, start, *parts in CODE + WINDOW + COVER + GROUP + ATOMIC:
        if path not in texts:
            source = (Path(__file__).resolve().parents[1] / 'src' / path).read_text()
            texts[path] = re.sub(r'\s+', ' ', re.sub(r'//[^\n]*', '', source))
        at = texts[path].find(start) if texts[path].count(start) == 1 else -1
        for part in (start, *parts):
            at = texts[path].find(part, at) if at >= 0 else -1
        if at < 0:
            yield f"src/{path} no longer has the rule '{name}' where this model looks for it (CODE)"


def main():
    only = [a for a in sys.argv[1:] if not a.startswith('-')]
    trace = [] if '--trace' in sys.argv else None
    assert {name for name, *_ in CODE} == RULES.keys()
    gone = list(missing_in_code())
    if gone:
        print(*(f'FAIL {line}' for line in gone), sep='\n')
    else:
        print(f'ok   src/ has the {len(RULES)} delivery and {len(WINDOW)} window rules, '
              f'{len(COVER)} interest checks, {len(GROUP)} group checks and {len(ATOMIC)} atomic steps')
    failed = len(gone)
    started = time.monotonic()
    for model, rules in ((window, WINDOW), (coverage, COVER), (grouped, GROUP)):
        for off in [None, *(entry[0] for entry in rules)]:
            states, fault = model(off)
            ok = bool(fault) == bool(off)
            failed += not ok
            print(f"{'ok  ' if ok else 'FAIL'} {model.__name__} {off or 'intact'}: {states} states, "
                  f"{fault or 'no fault'}", flush=True)
    for case in CASES:
        if only and not any(o in case.name for o in only):
            continue
        t = time.monotonic()
        states, fault = order(case, None, trace)
        failed += fault is not None
        for step in trace or ():
            print('     ', *step if isinstance(step, tuple) else (step,))
        print(f"{'ok  ' if not fault else 'FAIL'} {case.name} ({case.mode}): {states} states{', ' + fault if fault else ''}"
              f'  ({time.monotonic() - t:.1f} s)', flush=True)
    for name, without in RULES.items() if not only else ():
        for case, limit in ((case, limit) for limit in (10_000, 100_000, LIMIT) for case in CASES):
            states, fault = order(case, name, limit=limit)  # a fault is often near: look a little into every case first
            if fault and fault != 'INCOMPLETE':
                break
        broken = fault and fault != 'INCOMPLETE'
        failed += not broken
        print(f"{'ok  ' if broken else 'FAIL'} without '{name}' ({without}): "
              f"{case.name + ': ' + fault if broken else 'nothing breaks, so the rule is not needed'}", flush=True)
    print(f'{failed} failed, {time.monotonic() - started:.0f} s')
    return bool(failed)


if __name__ == '__main__':
    sys.exit(main())
