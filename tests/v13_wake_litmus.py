"""Wake card: no busy pass may miss a handoff (O.O01-O.O04, O.O17, O.P02, O.P04, O.P05).

The ordering edges are read out of the product source, then each protocol runs through the C++ and
the x86 model of v13_litmus.py. The outcome that must be impossible is always the same: the
payload is unseen and no signal is left for the consumer's next busy pass. Every edge of the
repaired protocols is then removed in turn; each removal must make that outcome reachable.
"""
from pathlib import Path
import re
import sys

from v13_litmus import ACQ, AR, REL, RLX, SC, fence, load, reachable, rmw, selftest, store

SRC = Path(__file__).resolve().parents[1] / 'src'
FULL, BESIDE = 'atomic_thread_fence(std::memory_order_seq_cst)', 'fence_beside_rmw()'


def text(path, start, end):
    source = re.sub(r'//[^\n]*', '', (SRC / path).read_text())
    assert source.count(start) >= 1, (path, start)
    return source.split(start, 1)[1].split(end, 1)[0]


def edge(fragment):
    return 'full' if FULL in fragment else 'beside' if BESIDE in fragment else None


def order(kind):
    if kind:
        yield fence(beside_rmw=kind == 'beside')


# ---- one payload behind one coalescing bit ------------------------------------------------------
# The bit is still set from an earlier handoff. The producer adds a payload while a busy consumer
# takes the bit and probes the payload.
def mask(before, publish, after, counted=False):
    def producer():
        yield store('payload', 1, REL)
        if counted:  # the log lane also counts the chunk here; x86 orders with it, C++ does not
            yield rmw('count', lambda v: 1, REL)
        yield from order(before)
        if not publish and (yield load('bit')):
            return 'coalesced'
        yield rmw('bit', lambda v: 1, SC)
        return 'signalled'

    def consumer():
        if not (yield load('bit')):
            return 0
        yield rmw('bit', lambda v: 0, ACQ)
        yield from order(after)
        return (yield load('payload', ACQ))
    return {'producer': producer, 'consumer': consumer}, {'payload': 0, 'bit': 1, 'count': 0}


def buried(seen, memory):
    return not seen['consumer'] and not memory['bit']


# ---- the claimed channel route ------------------------------------------------------------------
def claim(publish, take):
    def owner():
        yield store('done', 1, REL)
        if not publish:  # a refused CAS only reads the old claim
            return (yield load('claimed', ACQ))
        return (yield rmw('claimed', lambda v: 1, AR))

    def io():
        if take:
            yield rmw('claimed', lambda v: 0, AR)
        else:
            yield store('claimed', 0, REL)
        return (yield load('done', ACQ))
    return {'owner': owner, 'io': io}, {'done': 0, 'claimed': 1}


def stranded(seen, memory):
    return seen['owner'] == 1 and not seen['io']


# ---- the retry lane -----------------------------------------------------------------------------
def retry(always_exchange):
    def io():
        yield store('pending', 0, REL)
        if not always_exchange and not (yield load('head')):
            return 0
        return (yield rmw('head', lambda v: 0, AR))

    def owner():
        yield rmw('head', lambda v: 1, SC)
        yield store('pending', 1, REL)
    return {'io': io, 'owner': owner}, {'head': 0, 'pending': 1}


def unflagged(seen, memory):
    return not seen['io'] and not memory['pending']


# ---- the AOF send gate --------------------------------------------------------------------------
def gate(registered, recheck, frontier):
    def io():
        yield rmw('waiting', lambda v: 1, SC)
        yield from order(registered)
        return (yield load('frontier', ACQ)) if recheck else 0

    def writer():
        yield store('frontier', 1, REL)
        yield from order(frontier)
        if not (yield load('waiting')):
            return 0
        return (yield rmw('waiting', lambda v: 0, ACQ))
    return {'io': io, 'writer': writer}, {'waiting': 0, 'frontier': 0}


def unwoken(seen, memory):
    return not seen['io'] and not seen['writer']


def mask_edges(name, method):
    body = text('core/signal.h', 'class ' + name + ' {', 'private:')
    put = body.split('bool ' + method + '(', 1)[1].split('}', 1)[0]
    take = body.split('uint64_t take(', 1)[1].split('}', 1)[0]
    assert 'fetch_or(bit, std::memory_order_seq_cst)' in put
    assert '.exchange(0, std::memory_order_acquire)' in take
    call = 'ready_.set(slot)' if name == 'ReadyMask' else '.publish('
    return call, '.load(' not in put, edge(take.split('.exchange(0,')[1])


ready = mask_edges('ReadyMask', 'set')
notify = mask_edges('NotifyMask', 'publish')
failed = []


def check(name, model, bad, names, edges, broken):
    """edges: what the source has. broken: edge -> the value that removes it."""
    found = reachable(*model(*edges), bad)
    print(f'{name}: ' + ('PASS' if not found else 'FAIL lost handoff in ' + ' and '.join(found)))
    if found:
        failed.append(name)
        return
    for at, value in broken.items():
        cut = list(edges)
        cut[at] = value
        control = reachable(*model(*cut), bad)
        print(f'  without {names[at]}: lost in {" and ".join(control) or "no model"}')
        assert control, (name, names[at])


def lane(name, path, start, end, edges, counted=False):
    fragment = text(path, start, end)
    assert not counted or 'fetch_add(' in fragment, name
    call, publish, take = edges
    assert call in fragment, (name, call)
    before = edge(re.split(r'\.(?:set|publish)\(', fragment)[0])
    names = ('the producer fence', 'the unconditional publish', 'the fence after the take')
    # An unconditional publish needs neither fence: the RMW chain on the bit orders both sides.
    broken = {1: False} if publish and not before else {0: None, 2: None}
    check(name, lambda *edges: mask(*edges, counted), buried, names, (before, publish, take), broken)


selftest()
# One completion of an owner, and the reply of a blocked client.
assert '.post_ready(' in text('core/ex_loop.h', 'void notify_sender(Client* c) {', 'notify_sender_to(c, target);')
assert '.post_ready(' in text('cmd/blocking.inc', 'void blocking_notify_sender(', 'retire_queued()')
lane('O.O02 ready slot, one reply', 'core/thread.h', 'void post_ready(', '\n    }', ready)
lane('O.O02 ready slot, batch', 'core/thread.h', 'class ReadyBatch {', 'raised_[id >> 6]', ready)
lane('O.O04 completion and pub/sub marker', 'core/thread.h', 'Posted post(ThreadCtx& from', 'return Posted::Yes;', notify)
lane('O.O04 connection transfer', 'core/thread.h',
     'bool post_client_transfer(', 'return true;', notify)
lane('O.O03 borrow release', 'core/thread.h', 'Posted post(ThreadCtx& from', 'return Posted::Yes;',
     notify)
lane('O.P02 last snapshot chunk', 'snapshot/snapshot.cc',
     'if (!writer_->channels[producer].offer(raw, signals,', 'return true;', notify)
lane('O.P05 log chunk', 'persist/aof.cc',
     'if (!channel.offer(raw, signals,', 'return true;', notify, counted=True)

pickup = text('core/io_loop.h', 'adopt_accept_handoff<kEp>(c);', 'if (c->dead()) return;')
take = 'retire_queued().exchange(false, std::memory_order_acq_rel)' in pickup
for name, path, start in (('owner', 'core/ex_loop.h', 'void notify_sender_to('),
                          ('blocked reply', 'cmd/blocking.inc', 'void blocking_notify_sender(')):
    fragment = text(path, start, '.post<Door::Client>(')
    publish = 'retire_queued().exchange(true, std::memory_order_acq_rel)' in fragment
    check(f'O.O01 claimed route, {name}', claim, stranded,
          ('the unconditional producer exchange', 'the IO exchange'),
          (publish, take), {0: False, 1: False})

body = text('cmd/multi.inc', 'multi_retry_signal.pending.store(false,', 'MultiRetryNode* pending')
assert body.count('inbox.exchange(nullptr, std::memory_order_acq_rel)') == 1
check('O.O17 retry lane', retry, unflagged, ('the unconditional exchange',), ('inbox.load(' not in body,),
      {0: False})

register = text('persist/aof.cc', 'void AofManager::register_send_gate_wait(', '\n}')
frontier = text('persist/aof.cc', 'void AofManager::wake_gate_waiters(', 'gate_waiters_.take')
assert register.count('gate_waiters_.publish(tid)') == 1 and notify[1]
# Whoever waits for the log registers first and looks again after it: the replies of a connection
# (covered), WAITAOF, replies that a first rewrite holds, and a shard that changes its worker.
sites = (('persist/aof.cc', 'bool AofManager::covered(', 'if (!reached(front.target))', 'continue;'),
         ('persist/aof.cc', 'bool AofManager::await_local_ack(', 'local_ack(client_id) || failed()', 'return local_ack(client_id);'),
         ('persist/aof.cc', 'if (queue.empty()) return 0;', 'if (holding_replies())', 'if (holding_replies()) return 0;'),
         ('core/io_loop.h', 'bool handoff_frontier_passed(', 'consumed_through(tid, drain.log)', 'consumed_through(tid, drain.log)'))
again = True
for path, start, first, second in sites:
    site = text(path, start, '\n}' if path != 'core/io_loop.h' else '\n    }')
    before, after = site.split('register_send_gate_wait(', 1)
    assert first in before, (path, start)
    again = again and second in after
calls = sum(re.sub(r'//[^\n]*', '', (SRC / f).read_text()).count('register_send_gate_wait(') for f in ('persist/aof.cc', 'core/io_loop.h'))
assert calls == len(sites) + 1, ('a new wait for the log that this list does not know', calls)
check('O.P04 send gate', gate, unwoken,
      ('the fence after registering', 'the recheck', 'the fence after the frontier store'),
      (edge(register.split('gate_waiters_.publish(tid)')[1]), again, edge(frontier)),
      {0: None, 1: False, 2: None})
sys.exit(1 if failed else 0)
