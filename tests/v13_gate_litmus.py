"""Strict gate: an owner that sleeps on a deferred write is woken by whoever makes it runnable (ORDER.7).

A pipelined write waits at its owner until the write before it is performed: applied, and visible (its
ticket inside M), or retired. A busy owner looks at every pass and gets no message. Before it sleeps it
registers on the connection (a bit per owner, then the flag in the progress word), arms the M waiters if only
visibility is missing, and looks again. Three others can end the wait: the completer of the write before (its
exchange of the progress word), the connection's worker after it has retired it, and whoever advances M.

The edges are read out of the source, then each protocol runs through the C++ and the x86 model of
v13_litmus.py. The outcome that must be impossible: the owner sleeps and nobody rings it. Then every edge is
removed in turn, and each removal must make that outcome reachable. If this holds, the 1 ms timer of a worker
with gated writes finds nothing (INFO SERVER park_rescues counts what it finds).
"""
from pathlib import Path
import re
import sys

from v13_litmus import ACQ, AR, REL, RLX, SC, fence, load, reachable, rmw, selftest, store

SRC = Path(__file__).resolve().parents[1] / 'src'
failed = []


def between(path, start, end):
    body = re.sub(r'//[^\n]*', '', (SRC / path).read_text())
    assert body.count(start) >= 1, (path, start)
    return body.split(start, 1)[1].split(end, 1)[0]


def check(name, model, bad, names, edges, broken):
    found = reachable(*model(*edges), bad)
    print(f'{name}: ' + ('FAIL lost in ' + ' and '.join(found) if found else 'PASS'))
    if found:
        failed.append(name)
        return
    for at, value in broken.items():
        cut = list(edges)
        cut[at] = value
        control = reachable(*model(*cut), bad)
        print(f'  without {names[at]}: lost in {" and ".join(control) or "no model"}')
        assert control, (name, names[at])


sleep = between('core/strict_poll.inc', 'bool strict_prepare_sleep() {', 'return false;\n}')
ready = between('core/strict_poll.inc', 'bool strict_gate_ready(const Task& task, const Op& op, uint64_t* target) {', '\n}')
bit_first = sleep.index('strict_sleepers(word).fetch_or(me, order::sc)') < sleep.index('strict_progress().fetch_or(1, order::sc)')
looks_after = sleep.index('strict_progress().fetch_or(1, order::sc)') < sleep.index('strict_entry_waits(e, &target)')
completer = between('core/order_watermark.cc', 'void wake_successor(', '\n}')
retirer = between('core/order_watermark.cc', 'void wake_retired(', '\n}')
ringer = between('core/order_watermark.cc', 'void wake_sleepers(', '\n}')


# ---- 1. the completer of the write before --------------------------------------------------------------
# One word holds the progress and the flag of a sleeper: either the owner's look after setting the flag sees
# the progress, or the exchange that publishes it takes the flag. The bit says whom to ring.
def by_completer(same_word, bit_before, looks):
    def owner():
        if bit_before: yield rmw('bits', lambda v: 1, SC)
        if not looks: seen = yield load('progress', SC)
        if same_word: yield rmw('progress', lambda v: v | 1, SC)
        else: yield store('flag', 1, RLX)
        if not bit_before: yield rmw('bits', lambda v: 1, SC)
        if looks: seen = yield load('progress', SC)
        return 'runs' if seen & 2 else 'sleeps'

    def other():
        old = yield rmw('progress', lambda v: 2, SC)
        flag = (old & 1) if same_word else (yield load('flag', RLX))
        if not flag: return 'silent'
        return 'rings' if (yield load('bits', ACQ)) else 'silent'
    return {'owner': owner, 'completer': other}, {'progress': 0, 'bits': 0, 'flag': 0}


check('the write before completes while its successor goes to sleep', by_completer,
      lambda seen, memory: seen['owner'] == 'sleeps' and seen['completer'] == 'silent',
      ('the flag in the progress word itself', 'the bit before the flag', 'the look after the flag'),
      ('word.exchange(mine, sc)' in completer and 'old & 1' in completer, bit_first, looks_after),
      {0: False, 1: False, 2: False})


# ---- 2. the connection's worker, for a write that was retired before its completer published it ----------
def by_retirement(fenced, flag_order):
    def owner():
        yield rmw('bits', lambda v: 1, SC)
        yield rmw('progress', lambda v: v | 1, SC)
        return 'runs' if (yield load('flush', SC)) else 'sleeps'

    def worker():
        yield store('flush', 1, REL)
        if fenced: yield fence()
        if not (yield load('progress', flag_order)) & 1: return 'silent'
        return 'rings' if (yield load('bits', ACQ)) else 'silent'
    return {'owner': owner, 'worker': worker}, {'progress': 0, 'bits': 0, 'flush': 0}


assert 'rob.strict_flush_id() > prev' in ready
assert 'flush_.load(std::memory_order_seq_cst)' in between('net/rob.h', 'uint64_t strict_flush_id() const {', '}')
check('the write before retires while its successor goes to sleep', by_retirement,
      lambda seen, memory: seen['owner'] == 'sleeps' and seen['worker'] == 'silent',
      ('the fence after the retirement', 'the flag read in order'),
      ('std::atomic_thread_fence(sc)' in retirer, SC if 'strict_progress().load(sc) & 1' in retirer else RLX),
      {0: False})


# ---- 3. visibility: the ticket of the write before comes inside M ----------------------------------------
def by_visibility(armed_first, m_order, bits_order):
    def owner():
        if armed_first: yield rmw('waiters', lambda v: 1, bits_order)
        seen = yield load('M', m_order)
        if not armed_first: yield rmw('waiters', lambda v: 1, bits_order)
        return 'runs' if seen else 'sleeps'

    def publisher():
        yield rmw('M', lambda v: 1, SC) if m_order == SC else store('M', 1, REL)
        return 'rings' if (yield load('waiters', SC if bits_order == SC else ACQ)) else 'silent'
    return {'owner': owner, 'publisher': publisher}, {'M': 0, 'waiters': 0}


arm = between('core/order_watermark.cc', 'bool MWaiters::arm(', '\n}')
check('M passes the ticket while the successor goes to sleep', by_visibility,
      lambda seen, memory: seen['owner'] == 'sleeps' and seen['publisher'] == 'silent',
      ('the bit before the last look at M', 'M in the one order of all threads', 'the bits in that order'),
      (arm.index('bits_.set(owner)') < arm.rindex('m.load(sc) < target'), SC, SC), {0: False, 1: ACQ})


# ---- 4. the bell itself: the ring finds the owner awake, on its way to sleep, or asleep ------------------
# The owner says that it is blocked before it registers, and looks at its bell flag last.
def bell(blocked_first, flag_last, order):
    def owner():
        if blocked_first: yield rmw('blocked', lambda v: 1, SC)
        yield rmw('progress', lambda v: v | 1, SC)
        seen = yield load('progress', SC)
        rung = yield load('rung', order) if flag_last else load('progress', SC)
        if not blocked_first: yield rmw('blocked', lambda v: 1, SC)
        return 'runs' if seen & 2 or (flag_last and rung) else 'sleeps'

    def other():
        if not (yield rmw('progress', lambda v: 2, SC)) & 1: return 'silent'
        yield store('rung', 1, order)
        return 'rings' if (yield load('blocked', order)) else 'silent'
    return {'owner': owner, 'completer': other}, {'progress': 0, 'rung': 0, 'blocked': 0}


loop = between('core/io_loop.h', 'self_->arm_blocked();', 'wblat::SlowWait slow_wait')
park = between('core/order_watermark.cc', 'bool Iop::prepare_park(', '\n}')
check('the bell rings while the owner goes to sleep', bell,
      lambda seen, memory: seen['owner'] == 'sleeps' and seen['completer'] == 'silent',
      ('"blocked" before the registration',),
      ('ord_prepare_park(self_->id())' in loop, 'wake_flags_[owner]->load(sc)' in park, SC), {0: False})

assert 'strict_sleepers(word).load(acquire)' in ringer
assert not selftest()
sys.exit(1 if failed else 0)
