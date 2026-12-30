"""Exhaustive checks of small atomic protocols, for the v13 progress cards.

Two independent models run every program:

* cxx: RC11 (Lahav et al., PLDI 2017), the repaired C++ model that C++20 [atomics.order]
  follows. All reads-from choices and modification orders are enumerated.
* tso: the x86-TSO machine (one FIFO store buffer per thread), explored state by state. A locked
  read-modify-write and a full fence drain the buffer.

A program is a dict of thread name -> generator function. A thread yields operations and receives
the value read:

    load(loc, order)  store(loc, value, order)  rmw(loc, function, order)  fence()

fence(beside_rmw=True) is fence_beside_rmw(): a seq_cst fence in C++, nothing on x86.
A thread returns its observation. run() returns every reachable (observations, final memory).
"""
import itertools

RLX, ACQ, REL, AR, SC = 'rlx', 'acq', 'rel', 'ar', 'sc'


def load(loc, order=RLX):
    return ('R', loc, None, order)


def store(loc, value, order=RLX):
    return ('W', loc, value, order)


def rmw(loc, function, order=SC):
    return ('U', loc, function, order)


def fence(beside_rmw=False):
    return ('F', None, beside_rmw, SC)


def _paths(body, domain):
    """Every event sequence of one thread, with each read value guessed from the domain."""
    done = []
    pending = [()]
    while pending:
        guesses = pending.pop()
        thread = body()
        events = []
        used = 0
        try:
            op = next(thread)
            while True:
                kind, loc, arg, order = op
                if kind in 'RU':
                    if used == len(guesses):
                        pending += [guesses + (v,) for v in domain[loc]]
                        break
                    value = guesses[used]
                    used += 1
                    events.append((kind, loc, value, arg(value) if kind == 'U' else None, order))
                    op = thread.send(value)
                else:
                    events.append((kind, loc, None, arg if kind == 'W' else None, order))
                    op = next(thread)
        except StopIteration as end:
            done.append((events, end.value))
    return done


def _closure(n, edges):
    reach = [0] * n
    for a, b in edges:
        reach[a] |= 1 << b
    for k in range(n):
        for a in range(n):
            if reach[a] >> k & 1:
                reach[a] |= reach[k]
    return reach


def _cyclic(n, edges):
    return any(row >> i & 1 for i, row in enumerate(_closure(n, edges)))


def _consistent(ev, tid, rf, mo):
    n = len(ev)
    sb = [(a, b) for a in range(n) for b in range(n)
          if a < b and (tid[a] == tid[b] or tid[a] == -1 and tid[b] != -1)]
    position = {}
    mo_edges = []
    for order in mo.values():
        for i, w in enumerate(order):
            position[w] = i
        mo_edges += list(itertools.combinations(order, 2))
    # fr: read -> every write after the one it read. An RMW does not precede itself.
    fr = [(r, w) for r, src in rf.items() for w in mo[ev[r][1]]
          if position[w] > position[src] and w != r]
    rf_edges = [(w, r) for r, w in rf.items()]
    release = {REL, AR, SC}
    acquire = {ACQ, AR, SC}
    sw = []
    for r, src in rf.items():
        # The release sequence headed by w: w, then the RMWs that read from it in turn.
        chain = [src]
        while ev[chain[-1]][0] == 'U':
            chain.append(rf[chain[-1]])
        heads = []
        for w in chain:
            if ev[w][4] in release:
                heads.append(w)
            heads += [a for a, b in sb if b == w and ev[a][0] == 'F' and tid[a] == tid[w]]
        tails = [r] if ev[r][4] in acquire else []
        tails += [b for a, b in sb if a == r and ev[b][0] == 'F' and tid[a] == tid[b]]
        sw += [(a, b) for a in heads for b in tails]
    hb = _closure(n, sb + sw)
    if any(row >> i & 1 for i, row in enumerate(hb)):
        return False
    eco = _closure(n, rf_edges + mo_edges + fr)
    if any(row >> i & 1 for i, row in enumerate(eco)):
        return False
    for a in range(n):  # coherence
        for b in range(n):
            if hb[a] >> b & 1 and eco[b] >> a & 1:
                return False
    if _cyclic(n, sb + rf_edges):  # no value out of thin air
        return False
    hb_edges = [(a, b) for a in range(n) for b in range(n) if hb[a] >> b & 1]
    same = [(a, b) for a, b in hb_edges if ev[a][1] is not None and ev[a][1] == ev[b][1]]
    cross = {(a, b) for a, b in sb if ev[a][1] != ev[b][1]}
    scb = set(sb) | set(same) | set(mo_edges) | set(fr)
    scb |= {(a, d) for a, b in cross for c, d in cross if hb[b] >> c & 1}
    is_sc = [e[4] == SC for e in ev]
    is_fence = [e[0] == 'F' for e in ev]
    before = {b: [b] if is_sc[b] else [] for b in range(n)}
    after = {b: [b] if is_sc[b] else [] for b in range(n)}
    for a, b in hb_edges:
        if is_fence[a]:
            before[b].append(a)
        if is_fence[b]:
            after[a].append(b)
    psc = {(x, y) for a, b in scb for x in before[a] for y in after[b]}
    for a in range(n):  # fence to fence through communication
        if not is_fence[a]:
            continue
        for b in range(n):
            if is_fence[b] and a != b and (
                    hb[a] >> b & 1 or any(hb[a] >> c & 1 and eco[c] >> d & 1 and hb[d] >> b & 1
                                          for c in range(n) for d in range(n))):
                psc.add((a, b))
    return not _cyclic(n, list(psc))


def cxx(program, init):
    """Every (observations, final memory) that RC11 allows."""
    domain = {loc: {v} for loc, v in init.items()}
    names = list(program)
    while True:  # close the value domain over what the threads can write
        paths = {t: _paths(program[t], domain) for t in names}
        grown = {loc: set(vs) for loc, vs in domain.items()}
        for t in names:
            for events, _ in paths[t]:
                for kind, loc, _r, w, _o in events:
                    if kind in 'WU':
                        grown[loc].add(w)
        if grown == domain:
            break
        domain = grown
    results = set()
    for choice in itertools.product(*(paths[t] for t in names)):
        ev = [('W', loc, None, value, RLX) for loc, value in init.items()]
        tid = [-1] * len(ev)
        for i, (events, _) in enumerate(choice):
            ev += events
            tid += [i] * len(events)
        writes = {loc: [i for i, e in enumerate(ev) if e[1] == loc and e[0] in 'WU'] for loc in init}
        reads = [i for i, e in enumerate(ev) if e[0] in 'RU']
        sources = [[w for w in writes[ev[r][1]] if ev[w][3] == ev[r][2] and w != r] for r in reads]
        if not all(sources):
            continue
        orders = [[(ws[0],) + p for p in itertools.permutations(ws[1:])] for ws in writes.values()]
        for picked in itertools.product(*orders):
            mo = dict(zip(writes, picked))
            for src in itertools.product(*sources):
                rf = dict(zip(reads, src))
                # An RMW reads the write immediately before its own.
                if any(ev[r][0] == 'U' and
                       mo[ev[r][1]].index(rf[r]) + 1 != mo[ev[r][1]].index(r) for r in reads):
                    continue
                final = tuple((loc, ev[order[-1]][3]) for loc, order in mo.items())
                outcome = (tuple(v for _, v in choice), final)
                if outcome not in results and _consistent(ev, tid, rf, mo):
                    results.add(outcome)
    return {(tuple(zip(names, seen)), final) for seen, final in results}


def tso(program, init):
    """Every (observations, final memory) of the x86 store-buffer machine."""
    names = list(program)
    results = set()
    seen = set()
    start = (tuple(() for _ in names), tuple(() for _ in names), tuple(sorted(init.items())))
    stack = [start]

    def replay(body, values):
        thread = body()
        try:
            op = next(thread)
            for value in values:
                op = thread.send(value) if op[0] in 'RU' else next(thread)
            return op, None
        except StopIteration as end:
            return None, (end.value,)

    while stack:
        state = stack.pop()
        if state in seen:
            continue
        seen.add(state)
        done, buffers, memory = state
        mem = dict(memory)
        live = False
        for i, name in enumerate(names):
            if buffers[i]:  # the oldest buffered store reaches memory
                live = True
                (loc, value), rest = buffers[i][0], buffers[i][1:]
                stack.append((done, buffers[:i] + (rest,) + buffers[i + 1:],
                              tuple(sorted({**mem, loc: value}.items()))))
            op, _ = replay(program[name], done[i])
            if op is None:
                continue
            live = True
            kind, loc, arg, _order = op
            after = None
            if kind == 'R':
                held = [v for at, v in buffers[i] if at == loc]
                after = (held[-1] if held else mem[loc], buffers, memory)
            elif kind == 'W':
                after = (None, buffers[:i] + (buffers[i] + ((loc, arg),),) + buffers[i + 1:], memory)
            elif kind == 'F' and arg:  # fence_beside_rmw: no instruction on x86
                after = (None, buffers, memory)
            elif not buffers[i]:  # a full fence or a locked RMW waits for its own buffer
                after = (None, buffers, memory) if kind == 'F' else \
                    (mem[loc], buffers, tuple(sorted({**mem, loc: arg(mem[loc])}.items())))
            if after:
                value, new_buffers, new_memory = after
                stack.append((done[:i] + (done[i] + (value,),) + done[i + 1:], new_buffers, new_memory))
        if not live:
            seen_by = tuple((n, replay(program[n], done[i])[1][0]) for i, n in enumerate(names))
            results.add((seen_by, memory))
    return results


def reachable(program, init, bad):
    """Which of the two models lets the bad(observations, memory) outcome happen."""
    return [model.__name__ for model in (cxx, tso)
            if any(bad(dict(o), dict(m)) for o, m in model(program, init))]


def selftest():
    """The models agree with the published verdicts on the classic shapes."""
    def sb(order, fences):
        def one():
            yield store('x', 1, order)
            if fences:
                yield fence()
            return (yield load('y', order if order == SC else RLX))

        def two():
            yield store('y', 1, order)
            if fences:
                yield fence()
            return (yield load('x', order if order == SC else RLX))
        return {'one': one, 'two': two}

    both = lambda o, m: o == {'one': 0, 'two': 0}
    zero = {'x': 0, 'y': 0}
    assert reachable(sb(RLX, False), zero, both) == ['cxx', 'tso']
    assert reachable(sb(RLX, True), zero, both) == []

    def mp(write, read):
        def one():
            yield store('x', 1)
            yield store('y', 1, write)

        def two():
            return (yield load('y', read)), (yield load('x'))
        return {'one': one, 'two': two}
    stale = lambda o, m: o['two'] == (1, 0)
    assert reachable(mp(RLX, RLX), zero, stale) == ['cxx']
    assert reachable(mp(REL, ACQ), zero, stale) == []

    def locked(fenced):
        def one():
            yield rmw('x', lambda v: 1, ACQ)
            if fenced:
                yield fence(beside_rmw=True)
            return (yield load('y'))

        def two():
            yield rmw('y', lambda v: 1, ACQ)
            if fenced:
                yield fence(beside_rmw=True)
            return (yield load('x'))
        return {'one': one, 'two': two}
    assert reachable(locked(False), zero, both) == ['cxx']  # x86's XCHG already orders it
    assert reachable(locked(True), zero, both) == []


if __name__ == '__main__':
    selftest()
    print('litmus models agree with the classic shapes')
