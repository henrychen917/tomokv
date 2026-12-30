#!/usr/bin/env python3
"""Every order in which commands meet a key whose lifetime ends (docs/design/keyspace-events.md, "The end of a lifetime").

One key on its shard. Its versions stand in the order of their installation. Each is decided at once, later, or
refused. A step is what the owner does in one go; an MSET gets its ticket on another thread, between any two steps.
Commands, two letters each: Ws SET, Wx SET with a lifetime, Wd DEL, all alone; Ux a unit with claims that stores a value
with a lifetime (RENAME, COPY; it is refused if that has ended when it wants to decide), Ud one that deletes the key,
Ue a STORE without a result, Ms an MSET. Time passes, records are cleaned and the timer ends a lapsed value at any moment.

Checked whenever a command takes its place in the line of the key: a mirror that follows the events holds the key exactly
if the command has found it. An event never ends a key that the mirror does not hold. At rest the mirror and the table
agree. Each rule is switched off once, and then this must fail. The first check looks the rules up in src/."""
from pathlib import Path
import itertools
import re
import sys
import time

RULES = {
    'ask the versions': 'the value that lies in the table is taken for the state of the key',
    'told once': 'an MSET does not note that it has told the end of a state that stays the newest until its ticket',
    'ask again behind the place': 'an MSET does not ask again when its event has its place',
}
OPEN = None


class Fault(Exception):
    pass


class World:
    """versions: [id, ticket, refused, value, told until]; value: None or (name, end), end None: for ever.
    base: what lay in the table before the first version. The table holds the value of the last version."""

    __slots__ = ('now', 'ticket', 'base', 'versions', 'line', 'asked', 'left', 'claimed')

    def __init__(self, base, commands):
        self.now, self.ticket, self.base, self.versions = 0, 0, base, []
        self.line = (('start', base is not None),)  # (event, whether the mirror holds the key behind it)
        self.asked = None  # an MSET between its two questions: (command, state, whether its event has a place)
        self.left, self.claimed = tuple(commands), None

    def copy(self):
        new = World.__new__(World)
        for name in self.__slots__:
            setattr(new, name, getattr(self, name))
        new.versions = [list(v) for v in self.versions]
        return new

    def key(self):
        low = min([v[1] for v in self.versions if v[1]], default=self.ticket)
        return (self.now, self.base, tuple((v[0], v[1] and v[1] - low, v[2], v[3], v[4]) for v in self.versions), self.ticket - low,
                self.line[-1], self.asked, self.left, self.claimed)

    def table(self):
        return self.versions[-1][3] if self.versions else self.base

    def over(self, value):
        return value is not None and value[1] is not None and value[1] < self.now

    def state(self):
        value, newest = self.base, 0
        for _, ticket, refused, made, _ in self.versions:
            if ticket and not refused and ticket >= newest:
                value, newest = made, ticket
        return value

    def held(self):
        return self.line[-1][1]

    def event(self, name, holds):
        if name in ('expired', 'del') and not self.held():
            raise Fault(f'{name} of a key that is not there')
        self.line = self.line[-1:] + ((name, holds),)

    def untold(self, value, rules):
        return self.over(value) and not any(told > value[1] for _, ticket, refused, _, told in self.versions
                                            if ticket is OPEN and not refused and 'told once' in rules)

    def before(self, rules):
        """What a write covers, as the server finds it: the state, or with the first rule off the value in the table."""
        if 'ask the versions' in rules:
            return self.state()
        state = self.state()
        return self.table() if state is None or self.over(state) else state

    def look(self, found, who):
        if self.held() != found:
            raise Fault(f'{who} has found the key {"there" if found else "gone"}, and its mirror not')


EVENT = {'s': ('set', True), 'x': ('set', True), 'd': ('del', False), 'e': ('del', False)}


def steps(world, rules):
    """Every step that can come next: (what, the world behind it)."""
    if world.now < 3:
        new = world.copy()
        new.now += 1
        yield 'time', new
    # An MSET takes its ticket: its event has its place in the same moment, for the line is closed.
    for i, (name, ticket, refused, _, _) in enumerate(world.versions):
        if name.startswith('M') and ticket is OPEN:
            new = world.copy()
            new.ticket += 1
            new.versions[i][1] = new.ticket
            new.event('set', True)
            yield f'{name} is decided', new
    if world.asked:  # the owner is in the middle of an MSET
        name, state, placed = world.asked
        new = world.copy()
        if not placed:
            new.asked = (name, state, new.line[-1][1] or 'gone')
            new.line = new.line[-1:] + (('expired', False),) if new.held() else new.line
            if new.asked[2] == 'gone':
                new.line = new.line[-1:] + (('expired?', False),)
            yield f'{name} places its event', new
            return
        again = new.state() == state
        if not again and 'ask again behind the place' in rules:
            # Somebody has covered the state before the event had its place: it is taken back.
            new.line = new.line[-1:] + (('taken back', True),)
        elif placed == 'gone' or not again:
            raise Fault('expired of a key that is not there' if placed == 'gone' else 'expired of a state that is covered')
        new.versions.append([name, OPEN, False, (name, None), new.now if again else -1])
        new.asked = None
        yield f'{name} installs', new
        return
    # The unit with claims comes to its end.
    if world.claimed is not None:
        i = next(i for i, v in enumerate(world.versions) if v[0] == world.claimed[0])
        name, _, _, value, _ = world.versions[i]
        new = world.copy()
        new.claimed, new.versions[i][2] = None, True
        yield f'{name} is refused', new
        if not world.over(value):
            new = world.copy()
            _, found, tells = new.claimed
            new.claimed, new.ticket = None, new.ticket + 1
            new.versions[i][1] = new.ticket
            if tells:
                new.event('expired', False)
            new.look(found, name)
            if name[1] == 'x' or found:
                new.event(*EVENT[name[1]])
            yield f'{name} is decided', new
    # The timer and lookups end a value only while no version names the key.
    if not world.versions and world.over(world.base):
        new = world.copy()
        new.base = None
        new.event('expired', False)
        yield 'the timer', new
    # Records go from the front, as far as they are decided or refused; the newest state takes their place.
    done = list(itertools.takewhile(lambda v: v[2] or v[1], world.versions))
    if done and all(v[1] is OPEN or v[1] >= max((d[1] for d in done if d[1] and not d[2]), default=0)
                    for v in world.versions[len(done):]):
        new = world.copy()
        rest = new.versions[len(done):]
        new.versions = [list(v) for v in done]
        new.base, new.versions = new.state(), rest
        yield 'cleaning', new
    for i, command in enumerate(world.left):
        if command in world.left[:i]:
            continue
        name = f'{command}{len(world.left)}'
        rest = world.left[:i] + world.left[i + 1:]
        waiting = any(v[1] is OPEN and not v[2] for v in world.versions)
        if command[0] == 'W':
            if world.claimed is not None:
                continue  # the key is claimed
            new = world.copy()
            new.left = rest
            state = new.state()
            found = state is not None and not new.over(state)
            if not found and new.untold(new.before(rules), rules):
                new.event('expired', False)
            new.look(found, name)
            if command != 'Wd' or found:
                new.event(*EVENT[command[1]])
            new.ticket += 1
            value = {'s': (name, None), 'x': (name, new.now), 'd': None}[command[1]]
            if new.versions:
                new.versions.append([name, new.ticket, False, value, -1])
            else:
                new.base = value
            yield name, new
        elif command[0] == 'U':
            if world.claimed is not None or waiting:
                continue
            new = world.copy()
            new.left = rest
            state, before = new.state(), new.before(rules)
            found = state is not None and not new.over(state)
            tells = not found and new.untold(before, rules)
            if command == 'Ue':  # as in Redis it deletes a lapsed value like any other
                found, tells = before is not None, False
            new.versions.append([name, OPEN, False, (name, new.now) if command == 'Ux' else None, -1])
            new.claimed = (name, found, tells)
            yield f'{name} installs', new
        else:
            if world.claimed is not None:
                continue
            new = world.copy()
            new.left = rest
            # It has not looked at the key: only a lapsed value in the table makes it ask.
            before = new.before(rules) if new.over(new.table()) else None
            newest = max((v[1] for v in new.versions if v[1] and not v[2]), default=0)
            last = next((v[1] for v in reversed(new.versions) if v[1] and not v[2]), 0)
            if new.untold(before, rules) and ('ask the versions' in rules or newest == last):
                new.asked = (name, before, None)
                yield f'{name} asks', new
            else:
                new.versions.append([name, OPEN, False, (name, None), -1])
                yield f'{name} installs', new


def run(base, commands, rules):
    """The number of worlds, or the shortest way to a fault."""
    start = World(base, commands)
    seen, front = {start.key()}, [(start, ())]
    while front:
        later = []
        for world, way in front:
            it = steps(world, rules)
            quiet = True
            while True:
                try:
                    what, new = next(it)
                except StopIteration:
                    break
                except Fault as fault:
                    return len(seen), way + (f'!! {fault}',)
                quiet &= what == 'time'
                if new.key() not in seen:
                    seen.add(new.key())
                    later.append((new, way + (what,)))
            if quiet and world.now == 3 and not world.left:
                holds = world.table() is not None
                if world.versions or holds != world.held():
                    return len(seen), way + (f'!! at rest the table {"holds" if holds else "has lost"} the key, the mirror not',)
        front = later
    return len(seen), None


def in_source(root):
    """The conditions of the model are those of the code."""
    def body(path, start):
        text = (root / path).read_text()
        at = text.index(start)
        return text[at:text.index('\n}\n', at)]
    apply = (root / 'src/cmd/atomics_glue.inc').read_text()
    group = (root / 'src/cmd/scatter_engine.inc').read_text()
    mset = body('src/cmd/notify.inc', 'void notify_mset_displaced(')
    checks = {
        'a single write asks for the state of the key': 'store.atomic_state_before(hash, key);\n    store.atomic_install_plain(' in apply,
        'so does EXEC': 'shard.store().atomic_state_before(hash, key);\n    shard.store().atomic_install_transaction(' in body('src/cmd/multi.inc', 'MultiPrepareWrite prepare_write_key('),
        'and DEL': 'notify_state_over(shard, notify ? &op : nullptr, key.hash, key_slice,\n' in group,
        'and units with claims': 'notify_displaced(shard, notify ? &op : nullptr, key.hash, op.arg(key.arg), old);' in apply,
        'an MSET asks before and after its event has its place': re.search(r'deadline_elapsed.hash, in_table.*atomic_state_before.*atomic_end_untold.*notify_record_keyless.*atomic_state_before.*pop_back.*atomic_note_told', mset, re.S) is not None,
        'the end is told once': 'entry.epoch > uint64_t(state->expire_at_ms())' in (root / 'src/store/flatstore_atomic.inc').read_text(),
    }
    for name, ok in checks.items():
        print(('ok   ' if ok else 'FAIL ') + 'in src/: ' + name)
    return all(checks.values())


def main():
    began, good = time.monotonic(), in_source(Path(__file__).resolve().parent.parent)
    most = int(sys.argv[1]) if len(sys.argv) > 1 else 4
    kinds = ('Ws', 'Wx', 'Wd', 'Ux', 'Ud', 'Ue', 'Ms')
    cases = [(base, c) for n in range(1, most + 1) for c in itertools.combinations_with_replacement(kinds, n)
             for base in (None, ('old', 0))]
    worlds = 0
    for base, commands in cases:
        count, fault = run(base, commands, set(RULES))
        worlds += count
        if fault:
            print('FAIL', 'a lapsing value' if base else 'nothing', ' '.join(commands), ':', ' | '.join(fault))
            good = False
            break
    else:
        print(f'ok   {len(cases):,} sets of up to {most} commands, {worlds:,} states: every event is true, once')
    for rule, without in RULES.items():
        for base, commands in cases:
            _, fault = run(base, commands, set(RULES) - {rule})
            if fault:
                print(f'ok   it fails if {without}: ' + ' | '.join(fault))
                break
        else:
            print(f'FAIL nothing goes wrong if {without}')
            good = False
    print(f'{time.monotonic() - began:.0f} s')
    return 0 if good else 1


if __name__ == '__main__':
    sys.exit(main())
