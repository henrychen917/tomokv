#!/usr/bin/env python3
"""The room of an inbox (PubSubInbox in src/core/pubsub_event.h), every order of steps.

Each atomic operation of reserve(), ask(), leave(), release() and deal() is a step, what the lock covers included, for
who finds room does not take the lock. The threads:

  producers     have a few messages, or the same ones again and again (`endless`). They sleep until they are called.
                One may have nothing any more while it waits (`leaver`).
  a taker       takes room again and again whenever a message fits, and never waits
  a teller      sends one line after the other to a MONITOR client here. It does not ask for room, it waits while there
                is none (line_waits), and it also looks again without a call.
  the worker    returns the room of its mail, one message or all of it

Checked in every reachable state:

  bounded               the room holds its limit at most, or half of it and one message; lines of a teller come on top
  nobody is forgotten   when nothing can happen any more, everything has been sent and all room is back
  nobody waits forever  no endless run in which all others go on, but a producer or the teller never gets to send

The last runs switch a part of the rule off, one at a time. Each time one of the checks must fail.

Usage: v13_room_model.py (15 s)
"""
import concurrent.futures
import re
import sys
from pathlib import Path

NAMES = ('held', 'due', 'line', 'back', 'lock', 'first', 'wishes', 'calls', 'mail', 'watch')


class Model:
    def __init__(self, limit, boxes, taker=0, teller=0, leaver=False, endless=False, without=''):
        self.limit, self.half, self.boxes, self.taker, self.teller = limit, limit // 2, boxes, taker, teller
        self.leaver, self.endless, self.without, self.count = leaver, endless, without, len(boxes)
        largest = max([taker, *(size for box in boxes for size in box)])
        self.bound = max(limit, self.half + largest + teller) + teller

    # A state is (shared, threads). A wish is (least, want, given, again). A thread is (place, *locals); in place of
    # a producer's box stands the number of messages it has sent. Bit `count` of the calls is the teller's.
    def start(self):
        shared = (0, False, 0, 0, None, 0, ((0, 0, 0, False),) * self.count, 0, (), False)
        return shared, (*((('look', 0),) * self.count), ('take',) if self.taker else ('end',),
                        ('full?', False) if self.teller else ('end',), ('mail',))

    def free(self, held):
        return max(0, self.limit - held)

    def reserve(self, held, due, least, want):
        top = self.half if due else self.limit
        free = max(0, top - held)
        grant = min(want, max(least, free // 2))
        any_size = held <= self.half and (not due or self.without == 'due_any_size')
        return grant if grant <= free or any_size else 0

    def steps(self, state):
        """All (thread, next state). A thread with no step here waits or has ended."""
        shared, threads = state
        for me in range(len(threads)):
            for new, thread in self.step(me, shared, threads[me]):
                yield me, (new, threads[:me] + (thread,) + threads[me + 1:])

    def step(self, me, shared, thread):
        held, due, line, back, lock, first, wishes, calls, mail, watch = shared
        place, *rest = thread

        def with_(**change):
            return tuple(change.get(name, value) for name, value in zip(NAMES, shared))

        def wish(who, **change):
            old = dict(zip(('least', 'want', 'given', 'again'), wishes[who]))
            old.update(change)
            return wishes[:who] + (tuple(old.values()),) + wishes[who + 1:]

        def deal(word, waits, order, after):
            """What a deal does first with the room it has found; `waits` are those in line."""
            if word > self.half:
                return ('high', after)
            count = bin(waits).count('1')
            line_up = tuple((order + n) % self.count for n in range(self.count)
                            if waits >> (order + n) % self.count & 1)
            return ('deal', line_up, self.free(word) // (count + 1), due, 0, -1, after)

        def ended(shared_, called, after):
            """The end of what the lock covers, and the calls after it."""
            new = dict(zip(NAMES, shared_))
            new['lock'] = None
            if after[0] == 'joined':
                if new['line'] >> me & 1:
                    after = ('asleep', after[1])
                else:
                    least, want, given, _ = new['wishes'][me]
                    new['wishes'] = wish_of(new['wishes'], me, (least, want, 0, given < want))
                    after = ('got', after[1], given)
            return tuple(new.values()), ('call', called, after) if called else after

        # ---- release(size), then `after` ----
        if place == 'release':
            yield shared, ('locked', *rest) if line else ('watch?', *rest)
        elif place == 'watch?':
            yield shared, ('locked', *rest) if watch else ('alone', *rest)
        elif place == 'alone':
            size, after = rest
            yield with_(held=held - size), after if self.without == 'no_second_look' else ('line again?', after)
        elif place == 'line again?':
            yield shared, ('locked', 0, *rest) if line else ('watch again?', *rest)
        elif place == 'watch again?':
            yield shared, ('locked', 0, *rest) if watch else rest[0]
        elif place == 'locked':
            size, after = rest
            if self.without == 'release_unlocked' and size:
                yield with_(held=held - size, back=min(back + size, self.half)), ('locked', 0, after)
            elif lock is None:
                yield (with_(lock=me, back=min(back + size, self.half), held=held - size),
                       deal(held - size, line, first, after))
        elif place == 'call':
            yield with_(calls=calls | rest[0]), rest[1]

        # ---- deal() ----
        elif place == 'high':
            if back >= self.half and (line or watch) and self.without != 'never_due':
                yield shared, ('due!', rest[0])
            else:
                yield ended(shared, 0, rest[0])
        elif place == 'due!':
            yield ended(with_(due=True), 0, rest[0])
        elif place == 'deal':
            order, part, begins, called, stays, after = rest
            if not order:
                stay = stays >= 0
                yield (with_(back=0, first=stays if stay else first, due=stay and self.without != 'skipped_not_due'),
                       ('watchers', called, after))
                return
            who, order = order[0], order[1:]
            least, want = wishes[who][:2]
            grant = min(want, max(least, min(part, self.free(held))))
            if grant <= self.free(held) or held <= self.half or (begins and self.without != 'first_may_not_fit'):
                yield (with_(held=held + grant, wishes=wish(who, given=grant)),
                       ('given', who, order, part, called, stays, after))
            else:
                yield shared, ('deal', order, part, False, called, stays if stays >= 0 else who, after)
        elif place == 'given':
            who, order, part, called, stays, after = rest
            yield with_(line=line & ~(1 << who)), ('deal', order, part, False, called | 1 << who, stays, after)
        elif place == 'watchers':
            called, after = rest
            yield ended(with_(watch=False), called | (1 << self.count if watch else 0), after)

        # ---- the worker ----
        elif place == 'mail':
            if mail:
                yield with_(mail=mail[1:]), ('release', mail[0], thread)
                if len(mail) > 1:
                    yield with_(mail=()), ('release', sum(mail), thread)

        # ---- a teller: may it send, then the line ----
        elif place in ('full?', 'full again?'):
            turn = rest[0]
            if not (held > self.half if due and self.without != 'teller_not_due' else held >= self.limit):
                yield shared, ('charge',)
            else:
                yield shared, ('turn?', turn) if place == 'full?' else ('asleep', turn)
        elif place == 'turn?':
            if not rest[0]:
                yield shared, ('watch!',)
            elif not watch and self.without != 'teller_no_turn':
                yield shared, ('charge',)
            else:
                yield shared, ('watch!',) if self.without == 'watch_again' else ('full again?', True)
        elif place == 'watch!':
            yield with_(watch=True), ('full again?', True)
        elif place == 'charge':
            yield with_(held=held + self.teller), ('post', self.teller, ('full?', False))
        elif place == 'post':
            yield with_(mail=tuple(sorted((*mail, rest[0])))), rest[1]
        elif place == 'asleep' and me == self.count + 1:
            if calls >> self.count & 1:
                yield with_(calls=calls & ~(1 << self.count)), ('full?', rest[0])

        # ---- who never waits: reserve() again and again ----
        elif place == 'take' and me == self.count:
            if self.reserve(held, due, self.taker, self.taker):
                yield with_(held=held + self.taker), ('post', self.taker, thread)

        # ---- a producer: ask() until everything has gone ----
        elif place == 'look':
            sent = rest[0]
            box = self.boxes[me][sent:]
            if not box:
                return
            least, want, given, again = box[0], sum(box), *wishes[me][2:]
            if line >> me & 1:
                yield shared, ('asleep', sent)
            elif given:
                yield with_(wishes=wish(me, given=0, again=given < want)), ('got', sent, given)
            elif again:
                yield shared, ('join', sent)
            elif grant := self.reserve(held, due, least, want):
                yield with_(held=held + grant, wishes=wish(me, again=grant < want)), ('got', sent, grant)
            else:
                yield shared, ('join', sent)
        elif place == 'join':
            if lock is None:
                box = self.boxes[me][rest[0]:]
                yield (with_(lock=me, wishes=wish(me, least=box[0], want=sum(box)), line=line | 1 << me),
                       ('joined?', rest[0]))
        elif place == 'joined?':
            after = ('joined', rest[0])
            yield (ended(shared, 0, after) if self.without == 'joins_blind'
                   else (shared, deal(held, line, first, after)))
        elif place == 'got':
            sent, grant = rest
            box = self.boxes[me]
            gone, size = sent, 0
            while gone < len(box) and size + box[gone] <= grant:
                size += box[gone]
                gone += 1
            after = ('look', 0 if self.endless and gone == len(box) else gone)
            after = ('post', size, after) if size else after
            yield shared, ('release', grant - size, after) if grant > size else after
        elif place == 'asleep':
            if calls >> me & 1:
                yield with_(calls=calls & ~(1 << me)), ('look', rest[0])
            if self.leaver and me == 0 and lock is None:
                yield with_(lock=me, line=line & ~1), ('leave',)
        elif place == 'leave':
            yield shared, ('left', line or watch)
        elif place == 'left':
            yield (with_(lock=None, due=due and bool(rest[0]), wishes=wish(0, given=0, again=False)),
                   ('release', wishes[0][2], ('look', len(self.boxes[0]))))

    def restless(self, me, state):
        """The teller also looks again without a call. It need not."""
        shared, threads = state
        if me == self.count + 1 and threads[me][0] == 'asleep':
            yield shared, threads[:me] + (('full?', threads[me][1]),) + threads[me + 1:]

    def explore(self):
        """Returns (states, what failed)."""
        start = self.start()
        number, order, edges = {start: 0}, [start], []
        for state in order:
            if state[0][0] > self.bound:
                return len(order), 'bounded'
            out = []
            moves = list(self.steps(state))
            extra = [(-1, new) for new in self.restless(self.count + 1, state)]
            for me, new in moves + extra:
                if new not in number:
                    number[new] = len(order)
                    order.append(new)
                out.append((me, number[new]))
            if not moves:
                sent = all(self.has_ended(p, state[1][p]) for p in range(self.count))
                if not sent or state[0][0]:
                    return len(order), 'forgotten'
            edges.append(out)
        for who in [*range(self.count)] + ([self.count + 1] if self.teller else []):
            inside = {n for n, (_, threads) in enumerate(order)
                      if threads[who][0] not in ('got', 'charge', 'post') and not self.has_ended(who, threads[who])}
            if self.endless_run(inside, order, edges):
                return len(order), 'waits forever'
        return len(order), ''

    def has_ended(self, who, thread):
        return who < self.count and thread == ('look', len(self.boxes[who]))

    def endless_run(self, inside, order, edges):
        """Is there a run that stays inside for ever and leaves nobody out who could go on? The lock goes to everybody
        who waits for it at some time; the taker may stop coming."""
        for part in components(inside, edges):
            moves, can = set(), {}
            for node in part:
                for me, target in edges[node]:
                    if me >= 0:
                        can.setdefault(me, set()).add(node)
                        if target in part:
                            moves.add(me)
            if not moves:
                continue
            for me, nodes in can.items():
                place = order[next(iter(part))][1][me][0]
                if me in moves or place == 'take':
                    continue
                if place in ('join', 'locked'):
                    if self.endless_run(part - nodes, order, edges):
                        return True
                    break
                if len(nodes) == len(part):
                    break
            else:
                return True
        return False


def wish_of(wishes, who, new):
    return wishes[:who] + (new,) + wishes[who + 1:]


def components(inside, edges):
    """The strongly connected parts with an edge inside (Tarjan)."""
    index, low, on, stack = {}, {}, set(), []
    for root in inside:
        if root in index:
            continue
        index[root] = low[root] = len(index)
        stack.append(root)
        on.add(root)
        work = [(root, iter(edges[root]))]
        while work:
            node, targets = work[-1]
            for _, target in targets:
                if target not in inside:
                    continue
                if target not in index:
                    index[target] = low[target] = len(index)
                    stack.append(target)
                    on.add(target)
                    work.append((target, iter(edges[target])))
                    break
                if target in on:
                    low[node] = min(low[node], index[target])
            else:
                work.pop()
                if work:
                    low[work[-1][0]] = min(low[work[-1][0]], low[node])
                if low[node] == index[node]:
                    part = set()
                    while node not in part:
                        part.add(last := stack.pop())
                        on.discard(last)
                    if len(part) > 1 or any(target == node for _, target in edges[node]):
                        yield part


def case(limit, *boxes, **more):
    return dict(limit=limit, boxes=boxes, **more)


RUNS = [
    case(4, (1, 1, 1), (1, 1)),
    case(4, (3, 1), (2, 2)),
    case(4, (7,), (1, 1, 1)),
    case(4, (1, 1), (3,), (2,)),
    case(6, (1, 5), (4, 2), (9,)),
    case(4, (7,), taker=1),
    case(4, (2,), (6,), taker=2),
    case(5, (2, 1), (7,), taker=2),
    case(4, (3, 1), (2, 2), leaver=True),
    case(4, (7,), (3,), taker=2, leaver=True),
    case(4, (3,), (7,), endless=True),
    case(4, (1, 2), (5,), endless=True),
    case(4, (3,), taker=1, endless=True),
    case(4, (7,), teller=3),
    case(4, (5,), teller=3, endless=True),
    case(4, (3,), teller=1, taker=2),
]
WITHOUT = [
    ('no_second_look', case(4, (3, 1), (2, 2)), 'forgotten'),
    ('joins_blind', case(4, (3, 1), (2, 2)), 'forgotten'),
    ('never_due', case(4, (7,), taker=1), 'waits forever'),
    ('due_any_size', case(4, (7,), taker=3), 'bounded'),
    ('skipped_not_due', case(4, (3,), taker=1), 'waits forever'),
    ('release_unlocked', case(4, (7,), teller=3), 'waits forever'),
    ('first_may_not_fit', case(4, (7,), teller=3), 'waits forever'),
    ('teller_not_due', case(4, (7,), teller=3), 'bounded'),
    ('teller_no_turn', case(4, (5,), teller=3, endless=True), 'waits forever'),
    ('watch_again', case(4, (5,), teller=3, endless=True), 'waits forever'),
]


def run(job):
    return Model(**job).explore()


def source():
    """The model follows the source: these are the places it is made from."""
    root = Path(__file__).resolve().parent.parent
    wanted = {
        'src/core/pubsub_event.h': [
            'if (grant > free && (word & kDue || held > half)) return 0;',
            'if (!grant && !wish.again) grant = reserve(least, want, limit);',
            'add(line_, io); deal(room_.load(std::memory_order_seq_cst), limit, called);',
            'if (!waited_for()) { room_.fetch_sub(bytes, std::memory_order_seq_cst); if (!waited_for()) return called;',
            'back_ += bytes; deal(room_.fetch_sub(bytes, std::memory_order_seq_cst) - bytes, limit, called);',
            'if (back_ >= half && waited_for()) room_.fetch_or(kDue, std::memory_order_seq_cst);',
            'const uint64_t part = free() / (count + 1);',
            'goes = first || grant <= free() || (word & ~kDue) <= half;',
            'return word & kDue ? (word & ~kDue) > limit / 2 : word >= limit;',
            'if (!full(limit)) return false; if (!waited) add(watch_, io); else if (!has(watch_, io)) return false; '
            'return full(limit);',
        ],
        'src/cmd/climon.cc': [
            'line_waits(self_->id(), limit, monitor_waited_.contains(io))) continue; monitor_waited_.add(io); return true;',
            'charge(event->bytes); monitor_waited_.remove(io);',
        ],
    }
    missing = []
    for name, lines in wanted.items():
        text = re.sub(r'\s+', ' ', re.sub(r'\s*//[^\n]*', '', (root / name).read_text()))
        missing += [line for line in lines if line not in text]
    return missing


def main():
    failed = source()
    for line in failed:
        print('FAIL the source has changed:', line)
    jobs = RUNS + [dict(run_, without=name) for name, run_, _ in WITHOUT]
    wanted = [''] * len(RUNS) + [want for _, _, want in WITHOUT]
    with concurrent.futures.ProcessPoolExecutor() as pool:
        for job, want, (states, found) in zip(jobs, wanted, pool.map(run, jobs)):
            ok = found == want
            failed += [] if ok else [job]
            what = ' '.join(f'{name}={value}' for name, value in job.items())
            print('ok  ' if ok else 'FAIL', f'{states:9,d} states', what, '|', found or 'nothing found')
    print(f'{len(failed)} failed')
    return bool(failed)


if __name__ == '__main__':
    sys.exit(main())
