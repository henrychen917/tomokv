"""A reader's window against an owner that frees what it unlinked (READLOCAL.2).

The orders are read out of the source; every order of steps then runs through the C++ and the x86
model of v13_litmus.py. Two outcomes must be impossible: a reader holds a value that the owner has
judged free, and an owner sleeps for a reader that has left. Then each edge is removed in turn, and
each removal must make its outcome reachable (in one of the two models at least).
"""
from pathlib import Path
import re
import sys

from v13_litmus import ACQ, REL, RLX, SC, cxx, load, rmw, store, tso

SRC = Path(__file__).resolve().parents[1] / 'src'
ORDER = {'seq_cst': SC, 'release': REL, 'acquire': ACQ, 'relaxed': RLX}
LEFT = 100  # the bit that says: outside any window


def body(path, start, end):
    source = re.sub(r'//[^\n]*', '', (SRC / path).read_text())
    assert source.count(start) == 1, (path, start, source.count(start))
    return source.split(start, 1)[1].split(end, 1)[0]


def orders(fragment, call):
    """The memory orders of every `call` in the fragment, in program order."""
    return [ORDER[o] for o in re.findall(re.escape(call) + r'[^;]*?memory_order_(\w+)', fragment)]


resume = body('core/thread.h', 'uint64_t resume_read_local_tick(', 'void refresh_read_local_quiescence')
OPEN, REFRESH = orders(resume, 'word.store(')
LOOK, = orders(resume, 'epoch.load(')
assert resume.index('word.store(left') < resume.index('epoch.load(') < resume.index('word.store(tick')
CLOSE, = orders(body('core/thread.h', 'void publish_read_local_quiescent(', '\n    }'), 'tick.store(')
STAMP, = orders(body('core/server.h', 'uint64_t advance_read_local_epoch() {', '\n    }'), 'epoch.fetch_add(')
SCAN, = orders(body('core/thread.h', 'uint64_t read_local_publication() const {', '\n    }'), 'tick.load(')
SUBSCRIBE, = orders(body('core/server.h', 'bool await_grace(', 'return true;'), 'word.fetch_or(')
WAKE_LOOK, = orders(body('core/server.h', 'void wake_grace_waiters(uint32_t reader) {', '\n    }'), 'word.load(')
window = body('core/read_local.h', 'void close() {', '\n    }')
assert window.index('publish_read_local_quiescent') < window.index('wake_grace_waiters'), 'close, then look'
scope = body('core/server.h', 'void wait_grace(', '\n    }')
assert scope.index('bell.load') < scope.index('await_grace') < scope.index('bell.wait'), 'heard before subscribing'


# The slot holds value 1 until the owner unlinks it. `freed` records the owner's verdict.
# Windows: how many the reader opens one after the other; the last one reads the slot.
def grace(open_order, look, refresh, close, stamp, scan, windows=1, resample=True):
    def reader():
        tick = 1
        value = 0
        for turn in range(windows):
            yield store('tick', tick, open_order)
            if resample:
                epoch = yield load('epoch', look)
                if epoch != tick:
                    tick = epoch
                    yield store('tick', tick, refresh)
            value = yield load('slot', ACQ)
            if turn + 1 < windows:
                yield store('tick', LEFT + tick, close)
        # Still inside the window: whatever it holds is in use.
        return value

    def owner():
        yield store('slot', 0, REL)
        old = yield rmw('epoch', lambda v: 2, stamp)  # one retirement: 1 -> 2
        seen = yield load('tick', scan)
        return seen >= LEFT or seen > old
    return {'reader': reader, 'owner': owner}, {'slot': 1, 'epoch': 1, 'tick': LEFT + 1}


def used_after_free(seen, memory):
    return seen['reader'] == 1 and seen['owner']


# The copy must happen before the owner's verdict, because the owner reuses the bytes. RC11 has no
# out-of-thin-air reads, so the order is shown the other way round: a mark that the reader leaves
# beside the copy is visible to every owner that has seen the reader leave.
def copy(close, scan):
    def reader():
        yield store('copied', 1)
        yield store('tick', LEFT + 1, close)

    def owner():
        if (yield load('tick', scan)) < LEFT:
            return 0
        return 1 - (yield load('copied'))
    return {'reader': reader, 'owner': owner}, {'copied': 0, 'tick': 1}


def torn(seen, memory):
    return seen['owner'] == 1


# The owner subscribes and looks again before it sleeps; the reader leaves and looks for sleepers.
def wake(close, look, subscribe, scan, looks=True):
    def reader():
        yield store('tick', LEFT + 1, close)
        return (yield load('waiter', look)) if looks else 0

    def owner():
        yield rmw('waiter', lambda v: 1, subscribe)
        return (yield load('tick', scan)) < LEFT  # still inside: sleep
    return {'reader': reader, 'owner': owner}, {'tick': 1, 'waiter': 0}


def asleep(seen, memory):
    return seen['owner'] and not seen['reader']


# On x86 a seq_cst store is a locked exchange, which the machine of v13_litmus.py knows as an rmw.
def x86(program):
    def compiled(thread):
        def run():
            machine, value = thread(), None
            try:
                op = next(machine)
                while True:
                    if op[0] == 'W' and op[3] == SC:
                        yield rmw(op[1], lambda _, new=op[2]: new, SC)
                        value = None
                    else:
                        value = yield op
                    op = machine.send(value)
            except StopIteration as end:
                return end.value
        return run
    return {name: compiled(thread) for name, thread in program.items()}


def reachable(program, init, bad):
    return [name for name, results in (('cxx', cxx(program, init)), ('tso', tso(x86(program), init)))
            if any(bad(dict(o), dict(m)) for o, m in results)]


failed = []


def check(name, model, bad, edges, broken):
    found = reachable(*model(**edges), bad)
    print(f'{name}: ' + ('PASS' if not found else 'FAIL in ' + ' and '.join(found)))
    if found:
        failed.append(name)
    for edge, value in broken.items():
        found = reachable(*model(**{**edges, edge: value}), bad)
        print(f'    without {edge}: ' + ('breaks in ' + ' and '.join(found) if found else 'NOT NEEDED'))
        if not found:
            failed.append(f'{name}/{edge}')


edges = dict(open_order=OPEN, look=LOOK, refresh=REFRESH, close=CLOSE, stamp=STAMP, scan=SCAN)
check('no value in use is freed, first window', grace, used_after_free, edges,
      {'open_order': REL, 'look': RLX, 'stamp': RLX, 'scan': RLX, 'resample': False})
check('no value in use is freed, second window', grace, used_after_free, {**edges, 'windows': 2},
      {'open_order': REL})
check('the copy ends before the owner reuses the bytes', copy, torn, dict(close=CLOSE, scan=SCAN),
      {'close': RLX, 'scan': RLX})
check('no owner sleeps for a reader that has left', wake, asleep,
      dict(close=CLOSE, look=WAKE_LOOK, subscribe=SUBSCRIBE, scan=SCAN), {'close': REL, 'looks': False})
sys.exit(1 if failed else 0)
