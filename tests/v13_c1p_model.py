"""Bounded U13 state exploration. C's two producer programs plus pre6 validation.

A pending post is already a holder. Control, route reads, queue publication, owner
execution and each list/binding change are separate scheduler choices. Release debt
is explored separately, including immediate reseal with unresolved publishers.
"""
from collections import deque
from typing import NamedTuple

SMALL = ("SvT", "STS")
WIDE = ("STvS", "vST")
PRE6 = ("vS", "TS")  # collect, then IO publishes validation even with no fresh input
BINDINGS = ("store", "retire", "refs", "notify", "registry", "dirty", "expiry",
            "quota", "aof", "service", "rl", "indexes", "config", "releases")
IDLE, SEAL, CLAIM, DETACH, ROUTE, ADOPT, INSERT, FINISH, LIFT = range(9)
A, B = 0, 1


class Custody(NamedTuple):
    stage: int = IDLE
    route: int = A
    lists: tuple = (("S", "T"), ())
    bindings: tuple = (A,) * len(BINDINGS)

    def valid(self):
        source, dest = self.lists
        if "T" not in source or "T" in dest:
            return False
        present = (source.count("S"), dest.count("S"))
        if sum(present) > 1:
            return False
        if self.stage in (DETACH, ROUTE, ADOPT):
            return present == (0, 0)
        return present[self.route] == 1 and all(w == self.route for w in self.bindings)

    def transitions(self, claimed, fault):
        if self.stage == IDLE:
            yield "seal", self._replace(stage=SEAL)
        elif self.stage == SEAL:
            yield "lift", self._replace(stage=LIFT)
            if claimed:
                yield "claim", self._replace(stage=CLAIM)
        elif self.stage == CLAIM:
            yield "detach", self._replace(stage=DETACH, lists=(("T",), ()))
        elif self.stage == DETACH:
            yield "route", self._replace(stage=ROUTE, route=B)
        elif self.stage == ROUTE:
            yield "adopt", self._replace(stage=ADOPT)
        elif self.stage == ADOPT:
            i = self.bindings.count(B)
            if i < len(BINDINGS):
                yield BINDINGS[i], self._replace(bindings=(B,) * (i + 1) + self.bindings[i+1:])
            else:
                yield "insert", self._replace(stage=INSERT, lists=(("T",), ("S",)))
        elif self.stage == INSERT:
            yield "finish", self._replace(stage=FINISH)
        # Actually execute the bad transition. The invariant is checked on its successor.
        if fault == "late-lift" and self.stage in (DETACH, ROUTE, ADOPT):
            yield "lift", self._replace(stage=LIFT)


class IO(NamedTuple):
    pc: int
    ops: tuple   # 0 unfired, 1 collecting, 2 needs validation, 3 validating, 4 done
    post: tuple = ()
    latch: bool = False
    ack: bool = False

    def busy(self, program):
        return (bool(self.post) and program[self.post[0]] != 'T' or
                any(x != 'T' and 0 < st < 4 for st, x in zip(self.ops, program)))

    def set(self, i, status):
        return self._replace(ops=self.ops[:i] + (status,) + self.ops[i+1:])


class History(NamedTuple):
    owner: Custody
    io: tuple
    queues: tuple = ((), (), (), ())  # A0 A1 B0 B1
    last: tuple = (-1, -1)

    def update(self, p, new):
        return self._replace(io=self.io[:p] + (new,) + self.io[p+1:])

    def queue(self, lane, items):
        return self._replace(queues=self.queues[:lane] + (items,) + self.queues[lane+1:])


def transitions(h, programs, fault):
    c, pair, queues, last = h
    for label, moved in c.transitions(all(io.ack for io in pair), fault):
        yield label, h._replace(owner=moved)
    for p, io in enumerate(pair):
        program = programs[p]
        if io.post:
            i, step, target = io.post
            at = 2 * target + p
            sent = io.set(i, step)._replace(post=(), pc=io.pc + (step == 1))
            yield "post", h.update(p, sent).queue(at, queues[at] + ((i, step),))
            continue
        if c.stage == SEAL and not io.ack:
            if not io.latch:
                yield "begin", h.update(p, io._replace(latch=True))
            if not io.busy(program) or fault == "early":
                yield "ack", h.update(p, io._replace(ack=True, latch=fault != "no-latch"))
        if c.stage in (LIFT, FINISH) and io.latch:
            yield "refresh", h.update(p, io._replace(latch=False))
        if io.pc < len(program):
            unrelated = program[io.pc] == "T"
            if unrelated or not io.latch:
                post = (io.pc, 1, A if unrelated else c.route)
                yield "read", h.update(p, io._replace(post=post))
        for i, step in enumerate(io.ops):
            if step == 2:
                yield "validate", h.update(p, io._replace(post=(i, 3, c.route)))
    for lane, q in enumerate(queues):
        if not q:
            continue
        who, p = divmod(lane, 2)
        i, step = q[0]
        kind = programs[p][i]
        moved = h.queue(lane, q[1:])
        if kind != "T":
            if c.stage in (CLAIM, DETACH, ROUTE, ADOPT, INSERT):
                continue
            assert c.route == who and "S" in c.lists[who]
            if step == 1:
                assert i > last[p]
                moved = moved._replace(last=last[:p] + (i,) + last[p+1:])
        status = 2 if step == 1 and kind == 'v' else 4
        yield "execute " + kind, moved.update(p, pair[p].set(i, status))


def explore(program, fault=""):
    start = History(Custody(), tuple(IO(0, (0,) * len(s)) for s in program))
    seen, work = {start}, deque([start])
    moved = peers = 0
    while work:
        h = work.popleft()
        if not h.owner.valid():
            assert fault == "late-lift" and h.owner.stage == LIFT
            return "membership"
        if h.owner.stage == CLAIM and any(io.busy(p) for io, p in zip(h.io, program)):
            assert fault in ("early", "no-latch")
            return "unfinished"
        edges = 0
        for label, n in transitions(h, program, fault):
            edges += 1
            peers += label == "execute T" and h.owner.stage == ADOPT
            if n not in seen:
                seen.add(n)
                work.append(n)
        if not edges:
            assert h.owner.stage in (LIFT, FINISH)
            assert all(all(x == 4 for x in io.ops) for io in h.io)
            moved += h.owner.stage == FINISH
    assert moved and peers and not fault
    print(program, "states", len(seen), "terminal B", moved, "peer executions in Adopt", peers)


# ---- core/handoff.h as it is written: one word, tagged answers, debts kept by their producers ----
#
# Worker A owns the shard, B takes it, P is a peer. P runs one operation on the shard and owes it
# one borrow; A owes it one WATCH. Every worker reads the word in one step and acts on that value
# in a later one, so each answer, lift and claim can be stale. A producer reads the route in one
# step and posts in a later one, so it can stall in between. Two epochs, both directions.
P = 2
W_IDLE, W_ROUND, W_SEAL, W_SURRENDER, W_ADOPT = range(5)
NOT_YET, OWED, QUEUED, SETTLED = range(4)


class Violation(Exception):
    pass


def check(ok, what):
    if not ok:
        raise Violation(what)


class Word(NamedTuple):
    epoch: int = 0
    stage: int = W_IDLE
    giver: int = A

    def at(self, stage):
        return self._replace(stage=stage)

    @property
    def live(self):
        return self.stage != W_IDLE


class Worker(NamedTuple):
    seen: Word = Word()
    latched: bool = False
    answered: bool = False   # also: posts nothing that names the shard
    look: object = None      # the word this worker has read and not yet acted on
    post: object = None      # (what, target): the route is read, the queue not yet written
    debt: int = NOT_YET
    op: int = NOT_YET
    claim: int = 0           # the giver's uninterrupted steps after the claim


class World(NamedTuple):
    word: Word = Word()
    route: int = A
    holder: int = A          # whose list has the shard; -1 while detached
    arrivals: tuple = (0, W_IDLE, 0)
    workers: tuple = (Worker(), Worker(debt=SETTLED, op=SETTLED), Worker())
    lanes: tuple = ((), ())

    def put(self, i, worker, **more):
        return self._replace(workers=self.workers[:i] + (worker,) + self.workers[i+1:], **more)

    def lane(self, i, items):
        return self._replace(lanes=self.lanes[:i] + (items,) + self.lanes[i+1:])


def arrive(w, word, fault):
    epoch, stage, count = w.arrivals
    if fault != "untagged" and (epoch, stage) != (word.epoch, word.stage):
        return w
    return w._replace(arrivals=(epoch, stage, count + 1))


def full(w, word):
    return w.arrivals == (word.epoch, word.stage, 2)


def claimable(w, word):
    """What the giver can know: its own lane holds nothing for the shard."""
    return full(w, word) and not w.lanes[word.giver]


def act(w, i, fault):
    me, word = w.workers[i], w.workers[i].look
    me = me._replace(look=None)
    if me.seen.live and (not word.live or word.epoch != me.seen.epoch):
        me = me._replace(seen=Word(), latched=False, answered=False)
    giver, taker = word.giver, 1 - word.giver
    if word.stage == W_ROUND:
        if me.seen != word:
            w = w.put(i, me._replace(seen=word))
            if i != giver:
                yield "answer round", arrive(w, word, fault)
                return
            me = w.workers[i]
        if i == giver and full(w, word) and w.word == word:
            yield "seal", w.put(i, me, word=word.at(W_SEAL), arrivals=(word.epoch, W_SEAL, 0))
        yield "wait", w.put(i, me)
    elif word.stage == W_SEAL:
        if me.seen != word:
            me = me._replace(seen=word, latched=True)
        if not me.answered and me.op in (NOT_YET, SETTLED) and me.debt != OWED:
            me = me._replace(answered=True)
            w = w.put(i, me)
            if i != giver:
                w = arrive(w, word, fault)
        w = w.put(i, me)
        if i == giver and me.answered and claimable(w, word) and w.word == word:
            yield "claim", w.put(i, me._replace(claim=1), word=word.at(W_SURRENDER))
        # Any worker may find the deadline expired in the word that it read.
        if fault == "blind-lift" or w.word == word:
            yield "lift", w._replace(word=word.at(W_IDLE))
        yield "wait", w
    elif word.stage == W_ADOPT and i == taker and w.word == word:
        yield "adopt", w.put(i, me._replace(seen=Word(), latched=False, answered=False),
                             word=word.at(W_IDLE), holder=i)
    else:
        yield "wait", w.put(i, me)


def steps(w, fault):
    word = w.word
    if not word.live and word.epoch < 2:
        yield "install", w._replace(word=Word(word.epoch + 1, W_ROUND, w.route),
                                    arrivals=(word.epoch + 1, W_ROUND, 0))
    for i, me in enumerate(w.workers):
        if me.claim:  # one uninterrupted run on the giver
            if me.claim == 1:
                yield "detach", w.put(i, me._replace(claim=2), holder=-1)
            elif me.claim == 2:
                yield "route", w.put(i, me._replace(claim=3), route=1 - i)
            else:
                yield "publish", w.put(i, me._replace(claim=0), word=word.at(W_ADOPT))
            continue
        if me.post:
            what, target = me.post
            queued = me._replace(post=None, **{what: QUEUED})
            yield "post", w.put(i, queued).lane(target, w.lanes[target] + ((i, what),))
            continue
        if me.look is not None:
            yield from act(w, i, fault)
            continue
        if word.live or me.seen.live:
            yield "look", w.put(i, me._replace(look=word))
        # The latch binds while the word is live. Afterwards the route is published.
        if me.op == NOT_YET and not (word.live and me.latched):
            yield "start", w.put(i, me._replace(op=OWED, post=("op", w.route)))
        if me.debt == NOT_YET:
            yield "owe", w.put(i, me._replace(debt=OWED))
        if me.debt == OWED and (fault == "unheld" or not (word.live and me.answered)):
            yield "read route", w.put(i, me._replace(post=("debt", w.route)))
        if i < 2 and w.lanes[i]:
            who, what = w.lanes[i][0]
            check(w.holder == i and w.route == i, "the shard ran on a worker that does not hold it")
            check(word.stage not in (W_SURRENDER, W_ADOPT), "the shard ran during its transfer")
            owner = w.workers[who]
            check(getattr(owner, what) == QUEUED, "settled twice")
            yield "run", w.lane(i, w.lanes[i][1:]).put(who, owner._replace(**{what: SETTLED}))


def epochs(fault=""):
    start = World()
    seen, work = {start}, deque([start])
    ends, stale, stalled = {}, 0, 0
    try:
        while work:
            w = work.popleft()
            if w.word.stage in (W_SURRENDER, W_ADOPT):
                check(not any(w.lanes), "a queue still names the claimed shard")
                check(not any(x.post for x in w.workers), "a post is on its way to the giver")
                check(not any(x.op in (OWED, QUEUED) for x in w.workers), "an operation is unfinished")
                stalled += any(x.debt == OWED for x in w.workers)
            if not w.word.live:
                check(w.holder == w.route, "idle, and the owner does not hold the shard")
            edges = 0
            for label, n in steps(w, fault):
                edges += 1
                for x in w.workers:
                    stale += x.look is not None and x.look.live and x.look.epoch < w.word.epoch
                if n not in seen:
                    seen.add(n)
                    work.append(n)
            if not edges:
                check(w.word == Word(2, W_IDLE, w.word.giver), "stuck")
                check(all(x.debt == SETTLED and x.op == SETTLED for x in w.workers), "a debt was lost")
                ends[w.route] = ends.get(w.route, 0) + 1
    except Violation as bad:
        return str(bad)
    assert not fault, fault
    assert set(ends) == {A, B} and stale and stalled
    print("two epochs, tagged answers and kept debts: states", len(seen), "ends", ends,
          "stale looks", stale, "claims with a debt outstanding", stalled)


# ---- wakes. One pass is one step; publishing and ringing are two, and so are arming and sleeping ----
#
# P is also the log writer, and a reader whose window can open at any time while it is awake. Its
# clients can wake it until it has started both handoffs, made one key ready and read once. Nothing
# else wakes anybody but a ring, and there is no timer: when all three sleep, the handoffs are over
# and the shard's readiness mark is served, or a ring is missing.
AWAKE, ARMED, ASLEEP = range(3)
RINGS = ("install", "seal", "answer", "chunk", "log", "reader", "adopt", "idle", "lift", "ready")


class Sleeper(NamedTuple):
    state: int = AWAKE
    seen: Word = Word()
    answered: bool = False
    rings: tuple = ()        # owed before this worker does anything else


class Night(NamedTuple):
    word: Word = Word()
    route: int = A
    answers: int = 0
    log: int = 2             # 0 not posted, 1 the writer has not taken it, 2 taken
    window: int = 0          # 0 not read yet, 1 inside, 2 has left
    dirty: bool = False
    marked: bool = False
    workers: tuple = (Sleeper(),) * 3

    def put(self, i, worker, **more):
        return self._replace(workers=self.workers[:i] + (worker,) + self.workers[i+1:], **more)


def due(n, i):
    me, word = n.workers[i], n.word
    if n.dirty and n.route == i and not (word.stage == W_SEAL and word.giver == i and me.answered
                                         and n.answers == 2) and word.stage not in (W_SURRENDER, W_ADOPT):
        return True
    if i == P and (n.log == 1 or n.window == 1):
        return True
    if not word.live:
        return me.seen.live
    if word.stage == W_ADOPT:
        return i != word.giver and i != P
    if me.seen != word:
        return True
    return i == word.giver and n.answers == 2 and n.log != 1 and n.window != 1


def from_outside(n):
    """What the clients of P can still cause."""
    me = n.workers[P]
    if me.rings or n.window == 1:
        return
    if me.state == ASLEEP and (not n.marked or n.window == 0 or n.word.epoch < 2):
        yield n.put(P, me._replace(state=AWAKE))
    if me.state != AWAKE:
        return
    if not n.marked:
        yield n.put(P, me._replace(rings=(("ready", n.route),)), dirty=True, marked=True)
    if n.window == 0:
        yield n._replace(window=1)
    if not n.word.live and n.word.epoch < 2:
        yield n.put(P, me._replace(rings=(("install", A), ("install", B))),
                    word=Word(n.word.epoch + 1, W_ROUND, n.route), answers=0)


def work_once(n, i):
    """One pass of an awake worker. None: nothing to do."""
    me, word = n.workers[i], n.word
    everyone = tuple(x for x in range(3) if x != i)
    if i == P and n.window == 1:  # a reader does nothing else before it leaves
        return n.put(i, me._replace(rings=(("reader", word.giver),) if word.live else ()), window=2)
    if me.seen.live and (not word.live or word.epoch != me.seen.epoch):
        return n.put(i, me._replace(seen=Word(), answered=False))
    frozen = word.stage == W_SEAL and word.giver == i and me.answered and n.answers == 2
    if n.dirty and n.route == i and not frozen and word.stage not in (W_SURRENDER, W_ADOPT):
        return n._replace(dirty=False)
    if i == P and n.log == 1:
        return n.put(i, me._replace(rings=(("log", word.giver),) if word.live else ()), log=2)
    if word.stage in (W_ROUND, W_SEAL):
        if me.seen != word:
            me = me._replace(seen=word, answered=word.stage == W_SEAL)
            if i == word.giver:
                return n.put(i, me)
            rings = (("answer", word.giver),) if n.answers == 1 else ()
            return n.put(i, me._replace(rings=rings), answers=n.answers + 1)
        if i == word.giver and n.answers == 2 and n.log != 1 and n.window != 1:
            if word.stage == W_ROUND:
                return n.put(i, me._replace(rings=tuple(("seal", x) for x in everyone)),
                             word=word.at(W_SEAL), answers=0, log=0)
            if n.log == 0:  # the shard's last chunk
                return n.put(i, me._replace(rings=(("chunk", P),)), log=1)
            return n.put(i, me._replace(rings=(("adopt", 1 - i),)), word=word.at(W_ADOPT), route=1 - i)
    if word.stage == W_ADOPT and i == 1 - word.giver:
        return n.put(i, me._replace(seen=Word(), answered=False,
                                    rings=tuple(("idle", x) for x in everyone)),
                     word=word.at(W_IDLE), dirty=True)
    return None


def night(missing=""):
    start = Night()
    seen, work = {start: None}, deque([start])
    n, ends = start, {}
    try:
        while work:
            n = work.popleft()
            edges = list(from_outside(n))
            for i, me in enumerate(n.workers):
                if me.rings:
                    (kind, target), rest = me.rings[0], me.rings[1:]
                    rung = n.put(i, me._replace(rings=rest))
                    if kind != missing and rung.workers[target].state != AWAKE:
                        rung = rung.put(target, rung.workers[target]._replace(state=AWAKE))
                    edges.append(rung)
                    continue
                if me.state == AWAKE:
                    done = work_once(n, i)
                    edges.append(done if done is not None else n.put(i, me._replace(state=ARMED)))
                    if n.word.stage == W_SEAL and me.seen == n.word:
                        others = tuple(("lift", x) for x in range(3) if x != i)
                        edges.append(n.put(i, me._replace(rings=others), word=n.word.at(W_IDLE)))
                elif me.state == ARMED:
                    edges.append(n.put(i, me._replace(state=AWAKE if due(n, i) else ASLEEP)))
            if not edges:
                check(not n.word.live, "asleep in stage %d" % n.word.stage)
                check(not n.dirty, "a ready key waits on a sleeping owner")
                check(not any(x.seen.live for x in n.workers), "a latch was never put down")
                ends[n.route] = ends.get(n.route, 0) + 1
            for m in edges:
                if m not in seen:
                    seen[m] = n
                    work.append(m)
    except Violation as bad:
        if not missing:  # the shortest way there
            path = []
            while n is not None:
                path.append(n)
                n = seen[n]
            print("\n".join(map(str, reversed(path))))
        return str(bad)
    assert not missing, missing
    assert set(ends) == {A, B}, ends  # one move or none, and two or none
    print("every wake, no timer: states", len(seen), "quiet ends by owner", ends)


if __name__ == "__main__":
    for program in (SMALL, WIDE, PRE6):
        explore(program)
        for fault in ("early", "no-latch", "late-lift"):
            print(program, fault, explore(program, fault))
    # A violation comes back as text. The protocol itself must return none.
    assert epochs() is None
    for fault in ("untagged", "unheld", "blind-lift"):
        found = epochs(fault)
        assert found, fault
        print("fault", fault, "->", found)
    found = night()
    assert found is None, found
    for ring in RINGS:
        found = night(ring)
        assert found, ring
        print("without the", ring, "ring ->", found)
