"""Waiters card: the ordering edges between blocked commands and everyone who can end their wait
(O.L02, O.N06, L.W01, L.W02).

The edges are read out of the product source, then each protocol runs through the C++ and the x86
model of v13_litmus.py. Then every edge is removed in turn, and each removal must lose something.
"""
from pathlib import Path
import re
import sys

from source_tokens import normalized
from v13_litmus import ACQ, AR, REL, RLX, SC, fence, load, reachable, rmw, selftest, store, tso

SRC = Path(__file__).resolve().parents[1] / 'src'
FULL, BESIDE = 'atomic_thread_fence(std::memory_order_seq_cst)', 'fence_beside_rmw()'
failed = []


def source(path):
    return re.sub(r'//[^\n]*', '', (SRC / path).read_text())


def between(path, start, end):
    body = source(path)
    return body.split(start, 1)[1].split(end, 1)[0] if start in body else ''


def edge(fragment):
    return 'full' if FULL in fragment else 'beside' if BESIDE in fragment else None


def order(kind):
    if kind:
        yield fence(beside_rmw=kind == 'beside')


def verdict(name, found):
    print(f'{name}: ' + ('PASS' if not found else 'FAIL ' + ' and '.join(found)))
    if found:
        failed.append(name)


def check(name, model, bad, names, edges, broken):
    """edges: what the source has. broken: the edge to remove -> the value that removes it."""
    found = reachable(*model(*edges), bad)
    verdict(name, found and [f'lost in {" and ".join(found)}'])
    if found:
        return
    for at, value in broken.items():
        cut = list(edges)
        cut[at] = value
        control = reachable(*model(*cut), bad)
        print(f'  without {names[at]}: lost in {" and ".join(control) or "no model"}')
        assert control, (name, names[at])


# ---- O.L02: an atomic unit commits while a client registers -------------------------------------
# The client enters the counts and looks at the data once more. The committer publishes the data and
# looks at the counts. One of them must see the other: nobody pushes again.
def commit(shape):
    def model(before, after):
        def leave():  # counts from 2 to 0
            return rmw('open', lambda v: max(v - 1, 0), AR)

        def other():  # another owner's part of the unit, with the data
            if shape == 'join':
                yield store('data', 1, REL)
                yield leave()

        def committer():
            if shape == 'queue':
                yield store('data', 1, REL)
                yield leave()
            elif shape == 'cas':
                yield rmw('data', lambda v: 1, AR)
            elif (yield leave()) != 1:
                return 'not last'
            yield from order(before)
            if not (yield load('server')):
                return 'skipped'
            yield from order(after)
            if not (yield load('shard', SC)):
                return 'skipped'
            yield rmw('raised', lambda v: 1, SC)
            return 'signalled'

        def client():
            yield rmw('shard', lambda v: 1, SC)
            yield rmw('server', lambda v: 1, RLX)
            yield fence()
            return (yield load('data', ACQ))
        threads = {'committer': committer, 'client': client}
        if shape == 'join':
            threads['other'] = other
        return threads, {'data': 0, 'open': 2, 'server': 0, 'shard': 0, 'raised': 0}
    return model


def unseen(seen, memory):
    return seen['committer'] == 'skipped' and not seen['client']


# Where each committer decides or joins, and the locked instruction that the model has there.
SITES = {
    'commit queue': ('queue', 'cmd/scatter_engine.inc', 'server.atomic_commit_batch(count', 'notify_xshard_finished'),
    'phase two': ('join', 'cmd/scatter_engine.inc', 'state.pending.fetch_sub(1, std::memory_order_acq_rel) != 1) return ScatterFinish::Waiting;\n', 'if (state.kind == Kind::Pfcount) {'),
    'EXEC group': ('join', 'cmd/txn_group.inc', 'state.pending.fetch_sub(1, std::memory_order_acq_rel) != 1) return ScatterFinish::Waiting;', None),
    'FLUSH': ('queue', 'cmd/flush.inc', 'flush_after_decision(', None),
    'escalated script': ('cas', 'cmd/script_escalation.inc', 'state.epoch.compare_exchange_strong(', None),
}
publish_step = between('core/server.h', 'void atomic_commit_publish() {', '\n    }')
assert 'atomic_commit_inflight_.fetch_sub(1' in publish_step
wake = between('cmd/scatter_engine.inc', 'void blocking_wake_published(', '\n}')
filters = (edge(wake.split('blocking_waiters()')[0]) if wake else None,
           edge(between('cmd/blocking.inc', 'void blocking_atomic_published(', 'has_blocking_waiters')))
for name, (shape, path, start, end) in SITES.items():
    body = source(path)
    assert start in body, name
    step = body.split(start, 1)[1]
    step = step.split(end, 1)[0] if end else step
    call = 'blocking_wake_published(' if wake else 'blocking_atomic_published('
    assert call in step and (not wake or 'server.blocking_waiters()' not in step), name
    check(f'O.L02 {name}', commit(shape), unseen, ('the fence before the filter',), filters, {0: None})


# ---- another thread signals a shard's owner ------------------------------------------------------
def taken(late):
    def producer(name):
        def run():
            yield store(name, 1, REL)
            yield rmw('raised', lambda v: min(v + 1, 2), SC)
        return run

    def owner():
        if not (yield load('raised', SC)):
            return 0, 0, 0
        seen = 0 if late else (yield load('raised', SC))
        one, two = (yield load('one', ACQ)), (yield load('two', ACQ))
        if late:
            seen = yield load('raised', SC)
        return seen, one, two
    return {'a': producer('one'), 'b': producer('two'), 'owner': owner}, {'raised': 0, 'one': 0, 'two': 0}


def forgotten(seen, memory):
    count, one, two = seen['owner']
    return count == memory['raised'] and not (one and two)


take = between('core/server.h', 'inline bool Shard::take_blocking_dirty() {', '\n}')
if take:
    assert re.search(r'seen = signal\.raised\.load\(std::memory_order_seq_cst\)', take)
    check('a signal while the owner takes one', taken, forgotten, ('the count before the queues',), (False,), {0: True})
else:
    print('a signal while the owner takes one: foreign threads store into the owner\'s flag')


def asleep(armed, signalled):
    def owner():
        yield store('parked', 1, REL)
        yield from order(armed)
        return (yield load('raised', SC))

    def producer():
        yield rmw('raised', lambda v: 1, SC)
        yield from order(signalled)
        return (yield load('parked', ACQ))
    return {'owner': owner, 'producer': producer}, {'parked': 0, 'raised': 0}


check('a signal while the owner goes to sleep', asleep,
      lambda seen, memory: not seen['owner'] and not seen['producer'],
      ('the fence after parking', 'the fence after the signal'),
      (edge(between('core/thread.h', 'void arm_blocked() {', '\n    }')),
       edge(between('core/server.h', 'inline void Shard::signal_blocking_ready() const {', '\n}'))),
      {0: None, 1: None})


# ---- a wait has changed: a note for the owner of its key ------------------------------------------
# The note is counted among what waits at the shard, put on its list, and then the owner is woken if
# it sleeps. The owner looks at the count, and at the list if there is something. Each of the two
# words is raised before the worker's fence and read after the owner's: the shape above, twice.
note = between('cmd/blocking.inc', 'void blocking_note(Server& server,', '\n}')
assert re.search(r'blocking_waiter_added\(\);.*compare_exchange_weak\(key\.next_note, &key, std::memory_order_seq_cst.*'
                 r'fence_beside_rmw\(\);.*\.tell\(from, \*ring\)', note, re.S), 'blocking_note'
check('a note while the owner goes to sleep', asleep,
      lambda seen, memory: not seen['owner'] and not seen['producer'],
      ('the fence after parking', 'the fence after the note'),
      (edge(between('core/thread.h', 'void arm_blocked() {', '\n    }')), edge(note)), {0: None, 1: None})


# A participant still holds the wait when its IO retires it. Each key may have
# registered or missed registration. An owner can unlink between the IO's test
# and its post. At quiescence only a registry can take a note off its shard.
def stranded_note(rule):
    for registered in range(4):
        def visit(places, checked, owed, posted):
            if checked == 3 and not owed:
                return bool(posted & ~registered or places & ~posted)
            for key in (1, 2):
                if places & key and visit(places ^ key, checked, owed, posted):
                    return True
                if owed & key and visit(places, checked, owed ^ key, posted | key):
                    return True
                if not checked & key:
                    send = rule == 'always' or (rule == 'placed' and places & key)
                    if visit(places, checked | key, owed | (key if send else 0), posted):
                        return True
            return False

        if visit(registered, 0, 0, 0):
            return True
    return False


gate = 'if (!std::atomic_ref(key.place).load(std::memory_order_acquire)) return;'
assert note.index(gate) < note.index('std::atomic_ref(key.noted)') < note.index('blocking_state_retain')
for place in ('std::atomic_ref(key.place).store(&entry, std::memory_order_release)',
              'std::atomic_ref(state->keys[entry.key_index].place).store(nullptr, std::memory_order_release)'):
    assert normalized(place) in normalized(source('cmd/blocking.inc')), place  # wherever a line breaks
verdict('O.N05 notes require a place', stranded_note('placed') and ['stranded note or place'])
assert stranded_note('always') and stranded_note('never')


# The wait changes again while its note still stands: no second one is left, so the owner that takes
# the first one off must see the change. It clears the mark and then looks.
def standing_note(cleared_first, taken):
    def worker():
        yield store('phase', 1, REL)
        return (yield rmw('noted', lambda v: 1, AR))

    def owner():
        if not cleared_first:
            seen = yield load('phase', ACQ)
        yield rmw('noted', lambda v: 0, taken)
        return (yield load('phase', ACQ)) if cleared_first else seen
    return {'worker': worker, 'owner': owner}, {'phase': 0, 'noted': 1}


read = between('cmd/blocking.inc', 'void read_note(Shard& shard, ThreadCtx& self, Ring& ring) {', '\n    }')
cleared = 'std::atomic_ref(key.noted).exchange(false, std::memory_order_acq_rel);'
assert cleared in read and 'standing(state' in read
assert 'if (std::atomic_ref(key.noted).exchange(true, std::memory_order_acq_rel)) return;' in note
check('a change that finds the last note standing', standing_note,
      lambda seen, memory: seen['worker'] == 1 and seen['owner'] == 0,
      ('the mark cleared before the look', 'the mark taken with acquire'),
      (read.index(cleared) < read.index('standing(state'), AR), {0: False, 1: RLX})


# ---- L.W02: a database swap begins while an owner claims a parked waiter --------------------------
# The connection's IO reports the waiter as parked, so that the databases may change. No owner may
# serve it after that.
def swap(claimed, recheck, judged):
    def coordinator():
        yield store('stage', 1, REL)

    def owner():
        if not recheck:
            if (yield load('stage', ACQ)):
                return 'held'
        yield rmw('phase', lambda v: 1, SC)
        yield from order(claimed)
        if recheck and (yield load('stage', ACQ)):
            return 'held'
        return 'serves'

    def io():
        if not (yield load('stage', ACQ)):
            return 'runs'
        yield from order(judged)
        return 'claimed' if (yield load('phase', ACQ)) else 'parked'
    return {'coordinator': coordinator, 'owner': owner, 'io': io}, {'stage': 0, 'phase': 0}


claim = between('cmd/blocking.inc', 'BlockingPhase::Serving,', 'state.selected = entry.key_index;')
drain = between('core/io_loop.h', 'if (stage == BoundaryStage::DatabaseIoDrain) {', 'multidb_io_drained(')
check('L.W02 a swap begins during a claim', swap,
      lambda seen, memory: seen['owner'] == 'serves' and seen['io'] == 'parked',
      ('the fence after the claim', 'the second look at the stage', 'the fence before the judgement'),
      (edge(claim), 'database_waiters_held()' in claim, edge(drain)), {0: None, 1: False, 2: None})


# ---- O.N06: who settles a wait ------------------------------------------------------------------
# Owner 1 parked the command and leaves. Owner 0 claims it for an element. The connection closes.
# Every step below is one seq_cst operation in the source, so the x86 machine explores them all.
PARKED, SERVING, COMPLETED, CANCELLED, FINISHED = range(5)


def settle(by_swap):
    def swap_phase(want, to):
        return rmw('phase', lambda v: to if v == want else v)

    def leave():
        if (yield rmw('active', lambda v: v - 1)) != 1:
            return
        phase = yield load('phase', SC)
        if (yield load('close', SC)):
            if by_swap:
                while phase == PARKED:
                    was = yield swap_phase(PARKED, CANCELLED)
                    phase = CANCELLED if was == PARKED else was
            else:
                yield store('phase', CANCELLED, REL)
                phase = CANCELLED
        if phase in (COMPLETED, CANCELLED):
            if by_swap and (yield swap_phase(phase, FINISHED)) != phase:
                return
            yield rmw('done', lambda v: v + 1)

    def owner():
        if (yield swap_phase(PARKED, SERVING)) != PARKED:
            return 'no', 0
        early = yield load('done', SC)  # the pop writes its reply here
        yield rmw('active', lambda v: v + 1)
        yield store('phase', COMPLETED, SC)
        yield fence()
        yield from leave()
        return 'popped', early

    def registrar():
        yield from leave()

    def io():
        yield store('close', 1, SC)
        yield fence()
        if (yield load('phase', SC)) == PARKED and (yield swap_phase(PARKED, CANCELLED)) == PARKED:
            yield rmw('active', lambda v: v + 1)
            yield from leave()
            return 'closed'
        return 'no'
    return {'owner': owner, 'registrar': registrar, 'io': io}, {'phase': PARKED, 'active': 1, 'close': 0, 'done': 0}


def unsettled(seen, memory):
    outcome, early = seen['owner']
    winners = (outcome == 'popped') + (seen['io'] == 'closed')
    closed = memory['phase'] == FINISHED and not winners  # the registrar honoured the close
    return early or memory['done'] != 1 or winners > 1 or (not winners and not closed)


def explore(by_swap):
    return any(unsettled(dict(seen), dict(memory)) for seen, memory in tso(*settle(by_swap)))


leave = between('cmd/blocking.inc', 'void blocking_leave(', '\n}') or \
    between('cmd/blocking.inc', 'void blocking_task_done(', '\n}')
by_swap = 'BlockingPhase::Finished' in leave and 'phase.store(' not in leave
verdict('O.N06 one winner, one end', explore(by_swap) and ['the command ended early, twice or never'])
if by_swap:
    assert explore(False)
    print('  with a plain store of the cancellation: it ends early, twice or never')
selftest()
sys.exit(1 if failed else 0)
