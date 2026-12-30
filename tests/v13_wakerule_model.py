"""The wake rule of docs/design/sleep-and-wakeup.md, tried in every order of steps.

Part 1 (memory orders). One worker hands work over while another decides to sleep. Every door of the
server is run through the C++ and the x86 model of v13_litmus.py, with the orders, the read-first
shortcut, the wake and the look before sleeping read out of src/. Impossible must be: the sleeper
sleeps, has not seen the work, and nobody rang.

Part 2 (whole rule). Workers with bounded channels, sleeping whenever nothing is visible, and no
timer at all. Every interleaving is walked. From every reachable state the end must be reachable, and
no state may be stuck before the end. Each part of the rule is then removed in turn. One state more is
forbidden: a sleeper whose message still lies with a sender that has gone on to other work.

Part 3 (inventory). Every stage in which an owner runs commands sends its messages at its end. The one
function that sends a wake, who calls it, and every place in src/ that hands something over without a
channel, counted by file with the word behind which it lies. Every time that ends a sleep, and nothing
else does: a sleep has no limit. A new wake or time fails here until it is named.

BROKEN names the pairs that do not keep the rule today. Each must still break: the repair of a pair
takes its name out of the list, and from then on the pair is required to hold.

--mutate weakens every source file that part 1 reads, one file at a time; each must be noticed.
"""
from pathlib import Path
import re
import sys
from typing import NamedTuple

from v13_litmus import (ACQ, AR, REL, RLX, SC, cxx, fence, load, reachable, rmw, selftest, store,
                        tso)

SRC = Path(__file__).resolve().parents[1] / 'src'
ORDER = {'relaxed': RLX, 'acquire': ACQ, 'release': REL, 'acq_rel': AR, 'seq_cst': SC}
FULL = 'atomic_thread_fence(std::memory_order_seq_cst)'
BROKEN = {}  # pair: why it does not keep the rule yet


class Unproved(Exception):
    pass


def need(condition, *what):
    if not condition:
        raise Unproved(' '.join(map(str, what)))


class Source:
    """Product text without comments. `weaken` = (path, function) replaces one file's text."""
    def __init__(self, weaken=None):
        self.weaken, self.files = weaken, {}

    def read(self, path):
        if path not in self.files:
            body = re.sub(r'//[^\n]*', '', (SRC / path).read_text())
            if self.weaken and self.weaken[0] == path:
                body = self.weaken[1](body)
            self.files[path] = body
        return self.files[path]

    def part(self, path, start, end='\n}\n'):
        source = self.read(path)
        need(source.count(start) >= 1, path, 'has no', start)
        return source.split(start, 1)[1].split(end, 1)[0]


def order_of(fragment, call):
    # A long argument list can wrap immediately after its opening parenthesis.
    spelling = re.escape(call).replace(r'\(', r'\(\s*')
    found = re.search(spelling + r'[^;]*?memory_order_(\w+)', fragment, re.S)
    need(found, 'no order behind', call)
    return ORDER[found[1]]


# ---- part 1: one hand-over against one decision to sleep -----------------------------------------
class Door:
    """How a producer writes one door: an RMW or a store, its order, and whether it looks first."""
    def __init__(self, how, order, read_first=False):
        self.how, self.order, self.read_first = how, order, read_first


def handover(door, wake, sleeper, already, second=False, x86=False):
    """wake: None, 'edge' (only the producer that raised the door) or 'always'.
    sleeper: (order of the parked store, fence after it, look at the door before sleeping).
    already: the door is still up from an earlier hand-over. second: another producer uses it too.
    x86: a seq_cst store is a locked instruction there, which the machine model must be told."""
    locked = door.how == 'rmw' or x86 and door.order == SC
    arm, fenced, look, parked = sleeper

    def post(payload):
        def producer():
            if payload:
                yield store(payload, 1, REL)
            if door.read_first and (yield load('door', ACQ)):
                return 'joined'
            before = 0
            if locked:
                before = yield rmw('door', lambda v: 1, door.order)
            else:
                yield store('door', 1, door.order)
            if wake is None or wake == 'edge' and before:
                return 'joined'
            return 'rang' if (yield load('parked', parked)) else 'awake'
        return producer

    def consumer():
        if (yield load('door')):                      # a busy pass: take the door, then look
            yield rmw('door', lambda v: 0, ACQ)
            if (yield load('payload', ACQ)):
                return 'served'
        yield store('parked', 1, arm)
        if fenced:
            yield fence()
        if look and (yield load('door')):
            return 'awake'
        return 'asleep'
    threads = {'producer': post('payload'), 'consumer': consumer}
    if second:
        threads['second'] = post(None)
    return threads, {'payload': 0, 'door': int(already), 'parked': 0}


def lost(seen, memory):
    return seen['consumer'] == 'asleep' and 'rang' not in seen.values()


def losing(*edges, **more):
    """The models that lose this hand-over."""
    return [model.__name__ for model in (cxx, tso)
            if any(lost(dict(o), dict(m)) for o, m in
                   model(*handover(*edges, x86=model is tso, **more)))]


def registration(waiter_side, recheck, maker_side, rings):
    """Waiting for a thing that has no item: room, a barrier. The waiter registers, then looks
    again; the maker makes it true, then looks for waiters and rings them. A side is ordered by a
    'fence' between its write and its look, or because both are seq_cst ('sc'), or not (None)."""
    def waiter():
        yield rmw('waiting', lambda v: 1, SC if waiter_side else RLX)
        if waiter_side == 'fence':
            yield fence()
        return (yield load('true', SC if waiter_side == 'sc' else ACQ)) if recheck else 0

    def maker():
        if maker_side == 'sc':
            yield rmw('true', lambda v: 1, SC)
        elif maker_side == 'store':
            yield store('true', 1, SC)
        else:
            yield store('true', 1, REL)
        if maker_side == 'fence':
            yield fence()
        return (yield load('waiting', SC if maker_side else ACQ)) if rings else 0
    return {'waiter': waiter, 'maker': maker}, {'waiting': 0, 'true': 0}


def one_word(flag, recheck, publish, rings):
    """Strict order: progress and the sleeper's flag share one word (bit 0 is the flag)."""
    def waiter():
        yield rmw('word', lambda v: v | 1, SC if flag else RLX)
        return (yield load('word', SC)) >> 1 if recheck else 0

    def maker():
        if publish:
            old = yield rmw('word', lambda v: 2, SC)
        else:
            old = yield load('word')
            yield store('word', 2, REL)
        return old & 1 if rings else 0
    return {'waiter': waiter, 'maker': maker}, {'word': 0}


def watched(remembers_first, rings):
    """What nobody announces, one worker watches for the others: he remembers how things stand, tells
    them to look, and rings when anything differs from what he remembers. He never stops looking."""
    def source():
        yield store('true', 1, SC)

    def waiter():
        if not (yield load('told', ACQ)):
            return 1                                      # it looks when it has been told
        return (yield load('true', SC))

    def maker():
        known = (yield load('true', SC)) if remembers_first else 0
        yield store('told', 1, REL)
        if not remembers_first:
            known = yield load('true', SC)
        return rings and not known
    return {'source': source, 'waiter': waiter, 'maker': maker}, {'true': 0, 'told': 0}


def unheard(seen, memory):
    return not seen['waiter'] and not seen['maker']


def binding(gated):
    """wake_if_parked reads the peer's ring, then its parked word."""
    def producer():
        if gated:
            yield load('ring', ACQ)
            yield fence()
        peer = 1 if gated else (yield load('ring', ACQ))
        yield rmw('door', lambda v: 1, SC)
        return bool(peer and (yield load('parked', SC)))

    def peer():
        yield store('ring', 1, REL)
        yield store('parked', 1, REL)
        yield fence()
        return (yield load('door'))
    return {'producer': producer, 'peer': peer}, {'ring': int(gated), 'parked': 0, 'door': 0}


def pairs(src):
    """name -> (check, edges, what breaks when it is removed). All values come from src/."""
    thread, signal = 'core/thread.h', 'core/signal.h'
    arm = src.part(thread, 'void arm_blocked() {', '\n    }')
    wake = src.part(thread, 'void wake_if_parked(', '\n    }')
    need('parked()' in wake and 'send_wake(my_ring, sig, peer)' in wake and
         'msg_to(*peer' in src.part(signal, 'inline void send_wake(', '\n}'),
         'wake_if_parked does not ring a parked peer')
    tell = src.part(thread, 'void tell(ThreadCtx& from, Ring& my_ring) {', '\n    }')
    need('wake_if_parked(' in tell, 'tell() rings nobody')
    ready_post = src.part(thread, 'void post_ready(', '\n    }')
    RINGS = r'wake_if_parked\(|\.tell\('
    parked = order_of(src.part(thread, 'bool parked() const {', '}'), 'parked_.load')
    fused = src.part(thread, 'bool any_fused_inbound(bool tasks = true) const {', '\n    }')
    idle = src.part('core/io_loop.h', 'bool idle_work_pending(', '\n    }')
    loop = src.read('core/io_loop.h').split('self_->arm_blocked();', 1)[1].split('if (sleep) {', 1)[0]
    looks = 'idle_work_pending(wb_groups)' in loop and 'any_fused_inbound()' in idle
    words, up = src.part(thread, 'static auto& door_of(', '\n    }'), src.part(thread, 'bool door_up() const {', '\n    }')
    whole = ('any_door_up(tasks)' in fused and 'Door::Count' in src.part(thread, 'bool any_door_up(bool tasks = true) const {', '}')
             and '.any()' in up and '.load(' in up)

    def listed(door, word):
        need(re.search(r'D == Door::%s\b' % door, words) and word in words, 'no door', door, word)
        return whole

    def sleeper(seen):
        return (order_of(arm, 'parked_.store'), FULL in arm, bool(seen and looks), parked)

    def mask(name, method):
        body = src.part(signal, 'class ' + name + ' {', 'private:')
        put = body.split('bool ' + method + '(', 1)[1].split('}', 1)[0]
        take = body.split('uint64_t take(', 1)[1].split('}', 1)[0]
        need(order_of(take, '.exchange(0,') in (ACQ, AR, SC), name, 'take')
        return Door('rmw', order_of(put, 'fetch_or('), '.load(' in put)

    notify, ready = mask('NotifyMask', 'publish'), mask('ReadyMask', 'set')
    out = {}

    def post(name, path, start, end, call, door, seen, wake=RINGS, edge=True):
        fragment = src.part(path, start, end)
        need(call in fragment, name, 'does not use', call)
        after = fragment.split(call, 1)[1]
        rung = 'edge' if edge and door.how == 'rmw' else 'always'
        out[name] = ('post', (door, rung if re.search(wake, after) else None, sleeper(seen)))

    for name, start, door in (('task', 'bool post_task(', 'task_notify_'),
                              ('task, private queue', 'bool post_iofused_task(', 'task_notify_'),
                              ('task, end of a batch', 'void flush_task_notify(', 'task_notify_'),
                              ('connection transfer', 'bool post_client_transfer(', 'transfer_notify_')):
        post(name, thread, start, '\n    }', door + '.publish(', notify,
             listed(door.split('_')[0].capitalize(), 'self.' + door))
    for name, door in (('completion, marker, accept', 'Client'), ('loan return', 'Release')):
        post(name, thread, 'Posted post(ThreadCtx& from', '\n    }', 'door<D>().publish(', notify,
             listed(door, f'self.{door.lower()}_notify_'))
    seen = listed('Ready', 'self.ready_')
    for name, path, start, end in (
            ('reply slot', 'core/ex_loop.h', 'void notify_sender(Client* c) {', '\n    }'),
            ('reply slot, blocked client', 'cmd/blocking.inc', 'void blocking_notify_sender(', '\n}\n')):
        need('.post_ready(' in src.part(path, start, end), name, 'is not posted')
        post(name, thread, 'void post_ready(', '\n    }', '.set(slot)', ready, seen)
    batch = src.part('core/ex_loop.h', 'notify_batch_n_ = 0;\n', '\n    }')
    doors = src.part(thread, 'class ReadyBatch {', '\n    };')
    need(-1 < batch.find('doors.post(') < batch.find('doors.ring(') and '.set(slot)' in doors, 'replies of a batch')
    out['reply slot, batch'] = ('post', (ready, 'edge' if '.wake_if_parked(' in doors.split('void ring(', 1)[1] else None,
                                        sleeper(seen)))

    # The retry lane: the node is the item and the door in one.
    push = src.part('cmd/multi.inc', 'void multi_enqueue_node(')
    lane = Door('rmw', order_of(push, 'compare_exchange_weak(prior, &node,'))
    seen = re.search(r'multi_retry_lane\(self_->id\(\)\)\.head\.load\(', idle)
    given = src.part('cmd/multi.inc', 'void multi_post_node(')
    back = src.part('cmd/multi.inc', 'void multi_post_retry(')
    rung = -1 < given.find('multi_enqueue_node(') < given.find('.tell(from')
    for name, path, start, how in (
            ('retry: EXEC', 'cmd/multi_execute.inc', 'if (state.doomed ||', 'multi_post_retry('),
            ('retry: multi-key group', 'cmd/txn_group.inc', 'ScatterFinish txn_group_retry(', 'multi_post_node('),
            ('retry: script group', 'cmd/script_escalation.inc',
             'if (!script_group_prepare(state, server, state.owner_io, op)) {', 'multi_post_node('),
            ('retry: FLUSH', 'cmd/flush.inc', 'void flush_after_decision(', 'multi_post_node(')):
        told = how in src.part(path, start) and (how == 'multi_post_node(' or 'multi_post_node(' in back)
        out[name] = ('post', (lane, 'always' if rung and told else None, sleeper(seen)))

    # A level raised by a counter: the clients that wait for a key.
    raised = src.part('core/server.h', 'inline void Shard::signal_blocking_ready() const {')
    count = Door('rmw', order_of(raised, 'raised.fetch_add('))
    seen = 'blocking_owner_dirty_pending(' in idle
    post('key ready', 'cmd/blocking.inc', 'void blocking_post_ready(', '\n}\n',
         'signal_blocking_ready()', count, seen, edge=False)
    for path, start in (('cmd/blocking.inc', 'void blocking_atomic_published('), ('cmd/blocking.inc', 'bool blocking_scatter_repark('),
                        ('cmd/multi_execute.inc', 'Shard::blocking_publish_fence();')):
        need('blocking_post_ready(' in src.part(path, start), path, start, 'counts a key up without telling its owner')
    # A wait that ended, or goes on after it was held: a note for the owner of its key.
    leave = src.part('cmd/blocking.inc', 'void blocking_note(', '\n}\n')
    note = Door('rmw', order_of(leave, 'compare_exchange_weak(key.next_note, &key,'))
    need('notes' in src.part('cmd/blocking.inc', 'bool pending(', '}'), 'the owner does not look at its notes')
    rung = '.tell(from' in leave.split('compare_exchange_weak(key.next_note, &key,', 1)[1]
    # Both the look and the turn ask only while something waits in the server. A note does until it is read.
    need('srv_->blocking_waiters()' in idle and
         -1 < leave.find('server.blocking_waiter_added();') < leave.find('compare_exchange_weak(key.next_note, &key,') and
         'server.blocking_waiter_removed();' in src.part('cmd/blocking.inc', 'void read_note(', '\n    }'),
         'nobody looks at a note when no client waits any more')
    out['wait ended, note'] = ('post', (note, 'always' if rung else None, sleeper(seen)))

    # The owner bell has two kinds of producer.
    seen = listed('Owner', 'fused_owner_bells[self.id_].runnable')
    raised = src.part(thread, 'bool raise(ThreadCtx& from) {', '\n    }')
    bell = Door('rmw', order_of(raised, 'door<D>().exchange(true,'), '.load(' in raised)
    rung = 'edge' if 'wake_if_parked(' in raised else None
    for name, path, start, end in (
            ('bell: local reads, their log is full', 'core/ex_loop.h', 'void hurry_access(', '\n    }'),
            ('bell: a wait to register again, nobody else holds it', 'cmd/blocking.inc', 'void blocking_state_release(', '\n}\n'),
            ('bell: EXEC', 'cmd/multi.inc', 'void multi_ring_participants(', '\n}\n')):
        body = src.part(path, start, end)
        need('raise<Door::Owner>(' in body and 'runnable' not in body, name, 'rings by hand')
        out[name] = ('post', (bell, rung, sleeper(seen)))

    # Waiting for something that is not an item.
    want = src.part(thread, 'bool await_task_room(', '\n    }')
    made = src.part(thread, 'void retire_task(', '\n    }')
    told = src.part(thread, 'void signal_task_room(', '\n    }')
    out['room: task lane'] = ('wait', (FULL in want and 'fence',
        'task_free_slots(id_) >= n' in want.split(FULL)[-1],
        FULL in made and 'fence', 'publish_task_room(' in made and rung == 'edge'
        and 'raise<Door::Room>(' in told and listed('Room', 'task_in_->changed')))
    # The other channels: the wish is an item behind the door of the full channel, and the answer is
    # news behind the door Room of the producer. The visit must empty the channel before it looks.
    wish = src.part(thread, 'void want_lane_room(ThreadCtx& from', '\n    }')
    grant = src.part(thread, 'void grant_lane_room(uint32_t from) {', '\n    }')
    need('want_lane_room<D>(from, my_ring)' in src.part(thread, 'Posted post(ThreadCtx& from', '\n    }'),
         'a refusal does not ask for room')
    need(-1 < wish.find('lanes.fetch_or(') < wish.find('door<D>().publish('), 'the wish comes before the door')
    need(-1 < grant.find('lanes.fetch_and(') < grant.find('raise<Door::Room>('), 'the wish ends before the news')
    need('want_lane_room<Door::Transfer>(from, my_ring)' in src.part(thread, 'bool client_transfer_room(', '\n    }') and
         'client_transfer_room(*self_, ring_)' in src.part('core/io_loop.h', 'bool finish_client_transfer(', '\n    }'),
         'a move without room does not ask for it')
    for lane, function in (('Client', 'uint32_t drain_clients('), ('Release', 'uint32_t drain_releases('),
                           ('Transfer', 'uint32_t drain_client_transfers(')):
        visit = src.part(thread, function, '\n    }')
        need(-1 < visit.find(f'door<Door::{lane}>().take(') < visit.find('.recv(') <
             visit.find(f'grant_lane_room<Door::{lane}>(p)'), 'visit of', lane)
        out[f'room: {lane.lower()} channel, wish'] = ('post', (notify,
            'edge' if 'wake_if_parked(' in wish else None, sleeper(listed(lane, f'self.{lane.lower()}_notify_'))))
    out['room: these channels, answer'] = ('post', (bell, rung, sleeper(listed('Room', 'task_in_->changed'))))
    raise_ = src.part('core/server.h', 'bool atomic_credit_wait_arm(', '\n    }')
    lower = src.part('core/server.h', 'void census_barrier_lower(', '\n    }')
    armed = order_of(raise_, 'atomic_credit_waiters_.fetch_or(') == SC and 'sc'
    dropped = order_of(lower, 'snapshot_atomic_barrier_.fetch_sub(') == SC and 'sc'
    rings = 'atomic_ring_credit_waiters(' in lower and '.tell(self, *mine)' in src.part(
        'core/server.h', 'void atomic_ring_credit_waiters(', '\n    }')
    recheck = 'return atomic_line_ready(io)' in raise_
    # No local completion is needed to raise the limit. The park check (only)
    # reads the new limit in the same order as the waiter bit and the doorbell.
    ready = src.part('core/server.h', 'bool atomic_line_ready(', '\n    }')
    room = src.part('core/server.h', 'bool atomic_window_room(', '\n    }')
    turn = src.part('core/server.h', 'void window_turn(', '\n    }')
    bell_body = src.part('core/server.h', 'void atomic_credit_doorbell(', '\n    }')
    writes = re.findall(r'limit\.store\([^;]*;', src.read('core/atomic_admission.h'))
    # Match the outer store, which can contain a relaxed load of the old limit.
    sc_limit = bool(writes) and all(w.endswith('memory_order_seq_cst);') for w in writes)
    out['room: multi-key limit rises'] = ('wait', (
        armed and 'atomic_window_room(io, std::memory_order_seq_cst)' in ready and
        'limit.load(order)' in room and 'sc',
        recheck and 'line.reads || !group_barred(io)' in ready,
        sc_limit and order_of(bell_body, 'atomic_credit_waiters_.load(') == SC and 'store',
        rings and 'if (raised) atomic_credit_doorbell(io)' in turn and
        'atomic_ring_credit_waiters(' in bell_body))
    give = src.part('core/atomic_admission.h', 'bool give(Standing&', '\n    }')
    running = src.part('core/atomic_admission.h', 'uint64_t running(', '\n    }')
    tell = src.part('core/server.h', 'void atomic_return_room(', '\n    }')
    out['room: EXEC waiting at its key'] = ('wait', (
        armed and 'atomic_window_room(io, std::memory_order_seq_cst)' in ready and
        'standing_[io].running(local.keys, order)' in room and 'keys.load(order)' in running and 'sc',
        recheck,
        order_of(give, 'line.keys.fetch_add(') == order_of(tell, 'atomic_credit_waiters_.load(') == SC
        and 'sc',
        -1 < tell.find('mark.give(') < tell.find('atomic_credit_waiters_.load(') <
        tell.find('thread(io).tell(self, *mine)') and 'io & 63' in tell))
    rings = rings and 'blocking_bound_executor()' in lower  # every caller: none can leave it out
    out['census barrier, claims placed'] = ('wait', (armed, recheck, dropped, rings and
        'census_barrier_lower()' in src.read('cmd/multi.inc')))
    out['census barrier, reader destroyed'] = ('wait', (armed, recheck, dropped, rings and
        'census_barrier_lower()' in src.part('cmd/multi.inc', 'void destroy_multi_state(')))

    # A part of a multi-key command waits for a step of another worker (core/step_wait.h). A step is no
    # item: the worker registers in one line for all, looks at its parts once more, and sleeps.
    enter = src.part('core/step_wait.h', 'void enter(uint32_t worker) {', '\n    }')
    asked = src.part('core/step_wait.h', 'bool any() const {', '\n    }')
    before = src.read('core/io_loop.h').split('StepSleep step_sleep(', 1)[1].split('if (swept) {', 1)[0]
    last = src.part('core/ex_loop.h', '/* TOMO_TOOL_BIND sweep */ sweep() {', '\n    }')
    step = src.part('cmd/scatter_engine.inc', 'void step_taken(', '\n}')
    server = 'core/server.h'
    by_door = ('raise<Door::Owner>(' in src.part(server, 'void ring_owner(', '\n    }') and rung == 'edge' and
               listed('Owner', 'fused_owner_bells[self.id_].runnable'))
    out['step of a multi-key command'] = ('wait', (
        -1 < enter.find('fetch_or(') < enter.find(FULL) and 'fence',
        'sweep<' in before and 'service_multi_retries<IofusedPrivateQueue>(true)' in last and
        'service_atomic_deferred<IofusedPrivateQueue>(true)' in last,
        -1 < asked.find(FULL) < asked.find('.load(') and 'fence',
        'step_sleepers().any()' in step and 'ring_step_sleepers(' in step and
        'ring_owner(' in src.part(server, 'void ring_step_sleepers(', '\n    }') and by_door))
    # Writes over several keys wait until the last read from before has ended: its worker's read floor
    # passes the point that the waiting worker has named.
    named = src.part(server, 'bool version_room_full(', '\n    }')
    names = src.part(server, 'void name_read_floor(', '\n    }')
    floor = src.part(server, 'void publish_atomic_read_floor(', '\n    }')
    turn = src.part('core/ex_loop.h', 'uint32_t spend_maintenance(', '\n    }')
    out['old versions: the last old read ends'] = ('wait', (
        order_of(named, '.fetch_or(') == order_of(names, 'compare_exchange_weak(named, until,') == SC and
        'name_read_floor(until)' in named and 'sc',
        turn.count('version_room(state);') == 1 and -1 < turn.find('version_room(state);') < turn.find('version_room_again();') and
        'atomic_read_floor() <= version_room_.until' in src.part('core/ex_loop.h', 'void version_room_again() {', '\n    }') and
        order_of(src.part(server, 'uint64_t atomic_read_floor() const {', '\n    }'), 'atomic_read_floors_[i].load(') == SC,
        order_of(floor, '.store(floor,') == order_of(floor, 'version_room_until_.load(') == SC and 'sc',
        'ring_version_rooms(' in floor and
        'ring_owner(' in src.part(server, 'void ring_version_rooms(', '\n    }') and by_door))
    # Two refusals without a unit behind them: a commit that is still open holds the watermark below a
    # ticket, and a read from before holds a FLUSH. The worker enters a line in its last look.
    line = src.part('core/step_wait.h', 'struct alignas(64) WaitLine {', '\n};')
    entered = -1 < line.find('fetch_or(') < line.find(FULL) and order_of(line, 'fetch_or(') == SC and 'fence'
    last_look = -1 < last.find('LastLook last;') < last.find('service_multi_retries<IofusedPrivateQueue>(true)')
    ticket = src.part(server, 'bool await_commit(uint64_t ticket) {', '\n    }')
    close = src.part(server, 'void atomic_commit_publish_from(', '\n    }')
    closed = src.part(server, 'void commit_closed() {', '\n    }')
    rings_line = 'ring_owner(' in src.part(server, 'void ring_line(', '\n    }') and by_door
    need('.await_commit(ticket)' in src.part('cmd/multi.inc', 'bool txn_ticket_decided(') and
         'await_commit(ticket)' in src.part('cmd/flush.inc', 'ScatterTaskResult execute_flush('), 'who waits for a ticket does not say so')
    out['refusal: a commit is still open'] = ('wait', (
        entered, last_look and -1 < ticket.find('.enter(self)') < ticket.find('return atomic_commit_decided(ticket, true)'),
        -1 < close.find('commit_close(slot, drawn);') < close.find('atomic_commit_inflight_.fetch_sub(') < close.find('commit_closed();') and
        -1 < closed.find('fence_beside_rmw();') < closed.find('.any()') and 'fence',
        close.count('commit_closed();') == close.count('return;') == 2 and 'ring_line(CommitLine)' in closed and rings_line))
    until = src.part(server, 'bool await_read_floor(uint64_t until) {', '\n    }')
    out['refusal: a read from before'] = ('wait', (
        order_of(line, 'fetch_or(') == order_of(names, 'compare_exchange_weak(named, until,') == SC and 'sc',
        last_look and -1 < until.find('.enter(') < until.find('name_read_floor(until)') < until.find('return atomic_read_floor() > until') and
        order_of(src.part(server, 'uint64_t atomic_read_floor() const {', '\n    }'), 'atomic_read_floors_[i].load(') == SC,
        order_of(floor, '.store(floor,') == order_of(floor, 'version_room_until_.load(') == SC and 'sc',
        'ring_version_rooms(' in floor and 'wait_lines_[FloorLine].take(' in src.part(server, 'void ring_version_rooms(', '\n    }') and by_door))

    # Without a limit on a sleep these need their ring as well. A worker of another kind asks for something
    # that this one does at a time of its own: the look for the deadline reads the word after `parked`.
    io = 'core/io_loop.h'
    wanted = src.part(server, 'bool save_look_wanted() const {', '\n    }')
    limit = src.part(io, 'uint64_t idle_deadline_ns(', '\n    }')
    asked = FULL in arm and 'fence'
    looks_at = 'srv_->save_look_wanted()' in limit and 'idle_deadline_ns(' in loop
    made = src.part(server, 'void save_changed(ThreadCtx& from, Ring& my_ring) {', '\n    }')
    out['save schedule: changes were made'] = ('wait', (
        asked, looks_at and order_of(wanted, 'save_changed_.load(') == SC,
        order_of(made, 'save_changed_.exchange(true,') == parked == SC and 'sc', '.tell(from, my_ring)' in made))
    look = src.part(server, 'uint32_t save_cron_pass(', '\n    }')
    cleared = look.split('save_changed_.exchange(false', 1)[1]
    out['save schedule: changes after the look'] = ('wait', (
        -1 < cleared.find(FULL) < cleared.find('save_changes_since_last_save()') and 'fence', 'eligible' in cleared,
        -1 < made.find(FULL) < made.find('save_changed_.load(') and 'fence', '.exchange(true' in made))
    need(src.part(io, 'uint32_t client_cron_pass(', '\n    }').count('srv_->save_changed(*self_, ring_)') == 1,
         'the cron does not say that this worker has changed something')
    told = src.part('persist/aof.cc', 'void Server::schedule_bgsave() {')
    out['a save was asked for during another one'] = ('wait', (
        asked, looks_at and order_of(wanted, 'live_save_armed_.load(') == SC,
        order_of(told, 'live_save_armed_.fetch_or(') == parked == SC and 'sc', 'interrupt_parked(save_cron_tid_' in told))
    owed = src.part('persist/aof.cc', 'void AofManager::owe_sync(')
    out['the log owes a sync'] = ('wait', (
        asked, 'srv_->aof().writer_runnable()' in idle and 'owed_sync_.load(' in src.part('persist/aof.cc', 'bool AofManager::writer_runnable('),
        -1 < owed.find('compare_exchange_weak(owed, sequence,') < owed.find(FULL) < owed.find('interrupt_parked(') and 'fence',
        'interrupt_parked(writer_tid_)' in owed))
    # The memory budget asks every owner for a turn: to give headroom back, or to evict.
    ask = src.part(server, 'uint64_t ask_for_memory(uint32_t from, uint64_t seen) {', '\n    }')
    turn = src.part('core/ex_loop.h', 'MemoryDue settle_memory(', '\n    }')
    out['the memory budget asks for a turn'] = ('wait', (
        asked, 'fused_executor_->memory_turn_owed()' in idle and
        order_of(src.part(server, 'uint64_t memory_asks() const {', '}'), 'memory_asks_.load(') == SC and
        -1 < turn.find('state.memory_asks = srv_->memory_asks();') < turn.find('budget.free_bytes()'),
        order_of(ask, 'memory_asks_.fetch_add(') == parked == SC and 'sc', 'interrupt_parked(tid)' in ask))
    # The writer of a save sleeps when it has taken every frame. An owner first works off what had waited for its capture, and
    # is counted in a later pass, without a frame. The last one completes the save.
    snap = 'snapshot/snapshot.cc'
    left = src.part(snap, 'void SnapshotManager::owner_left(', '\n}')
    runnable = src.part(snap, 'bool SnapshotManager::writer_runnable(', '\n}')
    due = src.part(snap, 'bool SnapshotManager::footer_due() const {', '\n}')
    out['a save: the last owner is through'] = ('wait', (
        asked, 'srv_->snapshot().writer_runnable(self_->id())' in idle and '|| footer_due()' in runnable and
        'finished_owners_.load(' in due and 'return !io_inflight_ && all_owners_left();' in runnable,
        -1 < left.find('count.fetch_add(1, std::memory_order_seq_cst)') < left.find('finished_owners_.load(std::memory_order_seq_cst)') and 'sc',
        'raise<Door::Owner>(owner)' in left and rung == 'edge' and listed('Owner', 'fused_owner_bells[self.id_].runnable') and
        src.read('core/ex_loop.h').count('->owner_finished(snapshot_epoch_, *self_)') == 2 and
        '->owner_cancelled(snapshot_epoch_, *self_)' in src.read('core/ex_loop.h')))
    # The main thread rests when nobody has counted anything. The counters come first, then the cron rings.
    main, bell_ = src.part('core/main_wait.h', 'bool rest() {', '\n    }'), src.part('core/main_wait.h', 'void ring() {', '\n    }')
    monitor = src.part('core/lbplanner.cc', 'monitor_controllers() {')
    out['INFO: a worker has counted something'] = ('wait', (
        -1 < main.find('rests_.store(true') < main.find(FULL) and 'fence',
        -1 < monitor.find('main_wait_.rest()') < monitor.find('info_stats_quiet(*this)') < monitor.find('main_wait_.wait(MainWait::kNoTime)'),
        -1 < bell_.find(FULL) < bell_.find('rests_.load(') and 'fence',
        '::write(bell_' in bell_ and 'srv_->ring_main()' in src.part(io, 'uint32_t client_cron_pass(', '\n    }')))
    # A save waits until every table is settled. That takes the end of older reads and commits, which only
    # the worker that runs the save watches.
    start = src.part('snapshot/snapshot.cc', 'SnapshotManager::StartResult SnapshotManager::start(')
    before = start.find('uint64_t floor = server.atomic_read_floor(), watermark = server.atomic_snapshot();')
    changed = start.find('if (floor != server.atomic_read_floor() || watermark != server.atomic_snapshot())')
    need(-1 < before < changed and 'snapshot_manager_->groups_drained()' in src.read('core/ex_loop.h'),
         'the save does not watch the read points')
    out['a save: older reads and commits have ended'] = ('watch', (
        before < start.find('groups_drained_.store(true,'),
        changed < start.find('raise<Door::Owner>(writer)', changed)))
    # The kernel sets the wall clock and then tells the main thread, who looks at everybody.
    clock = src.part('core/lbplanner.cc', 'void Server::wake_for_clock() {')
    out['the wall clock was set'] = ('wait', (
        asked, 'clock_gettime(CLOCK_REALTIME' in limit, FULL in clock and 'fence', 'interrupt_parked(tid)' in clock and
        monitor.count('wake_for_clock()') == monitor.count('main_wait_.wait(')))

    # Strict order: an owner sleeps on a write that must come first.
    marks, poll = 'core/order_watermark.cc', 'core/strict_poll.inc'
    need(re.search(r'\bsc = std::memory_order_seq_cst', src.read('core/order_watermark.h')), 'order::sc')
    sleep = src.part(poll, 'bool strict_prepare_sleep() {')
    gate = src.part(poll, 'bool strict_gate_ready(const Task& task, const Op& op')
    flag = 'strict_progress().fetch_or(1, order::sc)' in sleep
    looked = 'strict_entry_waits(' in sleep.split('strict_progress()')[-1]
    applied = src.part(marks, 'void wake_successor(')
    need('.tell(producer, *ring)' in src.part(marks, 'void Server::ord_configure('), 'a strict sleeper is not rung')
    out['strict order: write applied'] = ('word', (flag, looked and
        order_of(gate, 'strict_progress().load(') == SC, 'word.exchange(mine, sc)' in applied,
        'if (ring) wake_sleepers(' in applied))
    retired = src.part(marks, 'void wake_retired(')
    out['strict order: write retired'] = ('wait', (flag and 'sc', looked and
        order_of(src.part('net/rob.h', 'uint64_t strict_flush_id() const {', '}'), 'flush_.load(') == SC,
        'atomic_thread_fence(sc)' in retired and 'fence', '& 1) wake_sleepers(' in retired))
    waits = src.part(marks, 'bool MWaiters::arm(')
    bits = src.part('core/order_watermark.h', 'class Waiters {', '\n};')
    out['strict order: M moved'] = ('wait', ('% 64), sc)' in bits.split('void clear', 1)[0] and 'sc',
        'm.load(sc) < target' in waits.split('bits_.set(owner)', 1)[1],
        'value.compare_exchange_weak(old, next, sc' in src.part(marks, 'bool Prefix::advance() {') and 'sc',
        'strict_iop_.m_advanced(' in src.part('core/server.h',
                                              'void atomic_commit_publish(uint64_t first', '\n    }')))
    return out


POST_CUTS = (
    ('the unconditional write', lambda d, w, s: (Door(d.how, d.order, True), w, s)),
    ('the wake', lambda d, w, s: (d, None, s)),
    ('the fence after parked', lambda d, w, s: (d, w, (s[0], False) + s[2:])),
    ('the look before sleeping', lambda d, w, s: (d, w, s[:2] + (False,) + s[3:])),
)
WAIT_CUTS = ('the order after registering', 'the second look', 'the order after making it true', 'the ring')
WORD_CUTS = (1, 2, 3)  # the flag needs no order of its own: it shares the word
WATCH_CUTS = ('remembering before telling', 'the ring')
SHAPES = dict(wait=registration, word=one_word, watch=watched)
known = {}


def breaks(kind, edges):
    """Which model loses the hand-over. Equal shapes are walked once."""
    if kind == 'wait' and edges[2] == 'store':
        # A seq_cst store is a store in C++ and an xchg on x86. The TSO
        # interpreter's plain store always goes into the store buffer.
        key = (kind,) + tuple(edges)
        def found():
            exchange = edges[:2] + ('sc', edges[3])
            return [model.__name__ for model, args in ((cxx, edges), (tso, exchange))
                    if any(unheard(dict(o), dict(m)) for o, m in model(*registration(*args)))]
    elif kind != 'post':
        key = (kind,) + tuple(edges)
        found = lambda: reachable(*SHAPES[kind](*edges), unheard)
    else:
        door, wake, sleeper = edges
        key = (kind, door.how, door.order, door.read_first, wake, sleeper)
        found = lambda: sorted({m for already in (False, True)
                                for m in losing(door, wake, sleeper, already)})
    if key not in known:
        known[key] = found()
    return known[key]


def part_one(src, talk=True):
    """Names of the pairs that lose a wake."""
    failed = []
    for name, (kind, edges) in pairs(src).items():
        found = breaks(kind, edges)
        if found:
            failed.append(name)
        if talk:
            print(f'  {name}: ' + (f'loses the wake ({" and ".join(found)})' if found else 'holds'))
        if found or not talk:
            continue
        for at, cut in enumerate(POST_CUTS if kind == 'post' else WATCH_CUTS if kind == 'watch' else WAIT_CUTS):
            if kind == 'word' and at not in WORD_CUTS:
                continue
            if kind == 'post':
                label, less = cut[0], cut[1](*edges)
            else:
                label, less = cut, tuple(v if i != at else False for i, v in enumerate(edges))
            need(breaks(kind, less), name, 'holds without', label)
    return failed


# ---- part 2: the whole rule, all orders, no timer ------------------------------------------------
RULE = ('item before door', 'take before look', 'put back after a cut', 'end of batch posts',
        'say asleep before looking', 'look before sleeping', 'wake a sleeper', 'send before sleeping',
        'send with the stage',
        'register for room', 'look again for room', 'announce room', 'keep a refused item')
STATE_LIMIT = 1_000_000


class Producer(NamedTuple):
    pc: str
    left: int            # items not handed over yet
    owed: int = 0        # posted quietly, the door not rung yet
    parked: int = 0      # what others see
    mail: int = 0        # a message in its ring
    prepared: int = 0    # a message for the consumer, not sent yet
    room: int = 0        # its own door: room was made
    waits: int = 0       # registered for room (2: it should have, and did not)


class Consumer(NamedTuple):
    pc: str
    taken: tuple         # doors taken in this visit
    parked: int = 0
    mail: int = 0
    lane: int = 0        # served last


class World:
    """`producers` workers each hand `items` over to one consumer through a channel of `slots` each.
    A producer posts quietly and rings the door at the end of its batch. The consumer serves one item
    per lane and visit. Everybody sleeps when nothing is to be seen, and only a message ends a sleep.
    ask: a refused producer asks for room through the same door, as an ordinary post. Then the
    consumer needs no fence and the producer no second look. Otherwise: register, fence, look again.
    A state: (producers, consumer, items in each channel, the consumer's door bits)."""
    def __init__(self, producers, items, slots, off=None, ask=False, batch=2):
        self.ask = ask
        self.n, self.items, self.slots, self.off, self.batch = producers, items, slots, off, batch

    def on(self, rule):
        return self.off != rule

    def start(self):
        none = (0,) * self.n
        return (Producer('work', self.items),) * self.n, Consumer('take', none), none, none

    def done(self, s):
        return all(p.left == 0 for p in s[0]) and not any(s[2])

    def forgotten(self, s):
        """The consumer sleeps, and the message for it lies with a producer that went on to other work."""
        return (s[1].pc == 'sleep' and s[1].parked and not s[1].mail and
                any(p.pc == 'other' and p.prepared for p in s[0]))

    def steps(self, s):
        prods, cons, lanes, doors = s
        for i in range(self.n):
            for p, lane, door, sent in self.produce(prods[i], cons.parked, lanes[i], doors[i]):
                yield (prods[:i] + (p,) + prods[i+1:], cons._replace(mail=1) if sent else cons,
                       lanes[:i] + (lane,) + lanes[i+1:], doors[:i] + (door,) + doors[i+1:])
        yield from self.consume(*s)

    def produce(self, p, asleep, lane, door):
        """Yields (producer, items in its channel, its door bit, a message leaves now)."""
        def to(pc, lane=lane, door=door, sent=False, **new):
            return p._replace(pc=pc, **new), lane, door, sent
        early = self.on('say asleep before looking')
        if p.pc == 'work':
            if p.room or p.waits:                           # a pass takes its own door first
                yield to('work', room=0, waits=0)
            elif not p.left:
                yield to('ring')
            elif lane >= self.slots:
                if self.on('keep a refused item'):
                    yield to('full')
                else:
                    yield to('work', left=p.left - 1)
            elif self.on('item before door'):
                yield to('work' if p.owed + 1 < self.batch else 'ring', lane=lane + 1,
                         left=p.left - 1, owed=p.owed + 1)
            else:
                yield to('late', door=1, prepared=int(not door and asleep))
        elif p.pc == 'late':
            yield to('submit', lane=lane + 1, left=p.left - 1)
        elif p.pc == 'full':
            yield to('ask' if self.ask else 'again', waits=1 if self.on('register for room') else 2)
        elif p.pc == 'ask':                                 # this also announces what was posted quietly
            yield to('submit' if door else 'edge', owed=0, door=1)
        elif p.pc == 'again':
            room = lane < self.slots and self.on('look again for room')
            yield to('work' if room and p.waits == 1 else 'ring')
        elif p.pc == 'ring':
            if p.owed and self.on('end of batch posts'):
                yield to('submit' if door else 'edge', owed=0, door=1)
            else:
                yield to('submit', owed=0)
        elif p.pc == 'edge':                                # only the one that raised the door looks
            yield to('submit', prepared=int(asleep and self.on('wake a sleeper')))
        elif p.pc == 'submit':                              # the end of the stage
            if self.on('send before sleeping'):
                yield to('arm', prepared=0, sent=bool(p.prepared))
            else:
                yield to('arm')
            if self.on('send with the stage'):              # or there is other work, for any time
                yield to('other', prepared=0, sent=bool(p.prepared))
            else:
                yield to('other')
        elif p.pc == 'other':
            yield to('submit')
        elif p.pc == 'arm':
            if p.left and not p.waits:                      # not refused: it has work of its own
                yield to('work')
            else:
                yield to('look', parked=int(early))
        elif p.pc == 'look':
            if p.room and self.on('look before sleeping'):
                yield to('work', parked=0)
            else:
                yield to('sleep')
        elif p.pc == 'sleep':
            if not p.parked:
                yield to('sleep', parked=1)
            elif p.mail:
                yield to('work', parked=0, mail=0)

    def consume(self, prods, c, lanes, doors):
        none = (0,) * self.n

        def to(pc, prods=prods, lanes=lanes, doors=doors, **new):
            return prods, c._replace(pc=pc, **new), lanes, doors
        if c.pc == 'take':
            yield to('drain', taken=doors, doors=none if self.on('take before look') else doors)
        elif c.pc == 'drain':
            if not any(c.taken):
                yield to('arm', doors=doors if self.on('take before look') else none)
                return
            i = c.taken.index(1)
            rest = c.taken[:i] + (0,) + c.taken[i+1:]
            if not lanes[i]:
                yield to('room' if self.ask else 'drain', taken=rest, lane=i)
                return
            left = lanes[i] - 1
            back = 1 if left and self.on('put back after a cut') else doors[i]
            yield to('room', taken=rest, lane=i, lanes=lanes[:i] + (left,) + lanes[i+1:],
                     doors=doors[:i] + (back,) + doors[i+1:])
        elif c.pc == 'room':                                # served; does its producer wait?
            p = prods[c.lane]
            if p.waits == 1 and self.on('announce room'):
                p = p._replace(waits=0, room=1, mail=int(p.parked or p.mail))
            yield to('drain', prods=prods[:c.lane] + (p,) + prods[c.lane+1:])
        elif c.pc == 'arm':
            yield to('look', parked=int(self.on('say asleep before looking')))
        elif c.pc == 'look':
            seen = any(doors) and self.on('look before sleeping')
            yield to('take', parked=0) if seen else to('sleep')
        elif c.pc == 'sleep':
            if not c.parked:
                yield to('sleep', parked=1)
            elif c.mail:
                yield to('take', parked=0, mail=0)


def walk(world):
    """(verdict, states). OK: the end can be reached from every state and nothing is stuck."""
    start = world.start()
    before, frontier, stuck = {start: []}, [start], []
    while frontier:
        s = frontier.pop()
        moved = False
        for t in world.steps(s):
            if t == s:
                continue
            moved = True
            if t not in before:
                before[t] = []
                frontier.append(t)
                if world.forgotten(t):
                    return 'asleep while its message waits with a worker that went on', len(before)
                if len(before) > STATE_LIMIT:
                    return 'INCOMPLETE', len(before)
            before[t].append(s)
        if not moved and not world.done(s):
            stuck.append(s)
    if stuck:
        return 'asleep with work', len(before)
    good = [s for s in before if world.done(s)]
    seen = set(good)
    while good:
        for t in before[good.pop()]:
            if t not in seen:
                seen.add(t)
                good.append(t)
    return ('OK' if len(seen) == len(before) else 'never ends'), len(before)


def part_two():
    for ask in (False, True):
        print('  a refused producer', 'asks through the door' if ask else 'registers and looks again')
        for size in ((1, 4, 1), (1, 5, 2), (2, 3, 1), (2, 3, 2), (3, 1, 1)):
            verdict, states = walk(World(*size, ask=ask))
            print('    producers %d, items each %d, slots %d: %s, %d states' % (*size, verdict, states))
            need(verdict == 'OK', size, verdict)
    for rule in RULE:
        for ask in (False, True):
            if ask and rule == 'look again for room':
                continue                                    # not part of this form
            if rule == 'keep a refused item':               # nobody sleeps on it: the item is gone
                verdict = 'an item is gone' if drops(World(1, 3, 1, rule, ask)) else 'OK'
            else:
                verdict = next((v for v in (walk(World(*size, rule, ask))[0]
                                            for size in ((1, 4, 1), (1, 5, 2), (2, 3, 1))) if v != 'OK'),
                               'OK')
            print(f'  without "{rule}"{", asking" if ask else ""}: {verdict}')
            need(verdict not in ('OK', 'INCOMPLETE'), 'the rule holds without', rule)


def drops(world):
    """Can a producer lose an item: its count falls while the lane does not grow?"""
    seen, frontier = {world.start()}, [world.start()]
    while frontier:
        s = frontier.pop()
        for t in world.steps(s):
            if s[0][0].left > t[0][0].left and t[2] == s[2]:
                return True
            if t not in seen:
                seen.add(t)
                frontier.append(t)
    return False


# ---- part 3: every wake in the source ------------------------------------------------------------
# How a worker is reached. Everything ends in send_wake() or, from a thread without a ring of its own, in
# Ring::interrupt(). call: {file: number of calls}. Channels have ThreadCtx::post and its like, which nobody
# can use without the door. The rest lies behind a word, and this list says which.
REACH = {
    'wake_if_parked(': {'core/thread.h': 10},                     # private: a door went up in the line above
    'send_wake(': {'core/thread.h': 2, 'core/signal.h': 1,        # wake_if_parked, knock; wake_edge
                   'persist/aof.cc': 2},                          # the log's writer is known by its ring alone
    'msg_to(': {'core/signal.h': 1,                               # send_wake
                'snapshot/snapshot.cc': 1},                       # the start of a save: a pointer, and receivers are counted
    '->interrupt()': {'core/server.h': 1},                        # interrupt_parked: CONFIG, timers, a closed grace period
    'interrupt_parked(': {'core/ex_loop.h': 1, 'core/io_loop.h': 1, 'core/server.h': 8,
                          'core/lbplanner.cc': 1,                 # the wall clock was set
                          'persist/aof.cc': 3},                   # a sync that is owed; a save or rewrite asked for
    # News behind a word that the look before sleeping reads.
    '.tell(': {'cmd/blocking.inc': 2,                             # notes and count of a shard: blocking_owner_dirty_pending
               'cmd/multi.inc': 1,                                # head of the retry lane
               'core/order_watermark.cc': 1,                      # flag of a strict sleeper: ord_prepare_park
               'core/server.h': 4,                                # barrier or EXEC room: atomic_credit_wait_arm; missed_notice;
                                                                  # changes for the save schedule: save_look_wanted
               'core/wblat.h': 1},                                # epoch of slow work: busy_changed
    # News that a busy worker has to act on too: the message goes out in any case.
    '.knock(': {'cmd/clientcompat.cc': 1, 'core/ex_loop.h': 1, 'core/io_loop.h': 1, 'core/lbplanner.cc': 1,
                'core/server.h': 1, 'snapshot/snapshot.cc': 3},
}


# Every time that ends a sleep (IoLoop::idle_deadline_ns; docs/design/sleep-and-wakeup.md, "Times"). word: how often it stands there.
TIMES = {
    'move.retry_ns': 2,                 # a connection that moves: the next try at what refused it
    'client_move_deadline(': 1,         # and the end of its patience
    'climon_pause_deadline_ms_': 1,     # CLIENT PAUSE
    'timers_due_ms_': 2, 'timer.deadline_ms': 3,   # WAIT, WAITAOF, an accept that was refused, an event held back
    'by(now + 1);': 4,                  # a pass of another worker that is awake: closing, FIN, CLIENT TRACKING;
                                        # and a manifest that another thread files
    'window_patience().deadline()': 1,  # a full window whose groups may hang: one more batch opens
    'standstill_ns()': 1,               # a line for turns behind commands that may hang: as much again comes in
    'held_by_log()': 1,                 # an owner that the pace of the log holds: its worker may have stopped coming
    'lb_deadline_ns()': 1, 'handoff_deadline_ns()': 1,   # a connection or a shard changes its worker
    'idle_deadlines(': 1,               # write-back groups, the balancer, seals (IdleDeadlines::Source)
    'writer_deadline_ms(now)': 1,       # the log: everysec, and the next try after a failed rewrite
    'next_expiry_ms()': 1,              # keys and hash fields
    'kept_expiry_ms()': 1,              # the same while a unit of strict order keeps the shard: then every ms
    'blocking_owner_deadline(': 1,      # BLPOP and its like
    'save_look_.at_s': 2, 'save_cron_beat_ms_': 2,   # the save schedule; once a second while a save runs
    'cron_deadline_ns()': 1,            # clients whose time runs out, and the beat while there is work for it
    'kParkNetMs': 2,                    # the diagnostic build only
}

# Where an owner runs commands, and what sends the messages of the replies: its own ring enters the kernel
# there and nowhere else.
STAGES = {
    "the owner's pass": ('core/ex_loop.h', 'fused_pass_impl() {', '\n    }', 'ring_.serve_completions();'),
    "the owner's sweep": ('core/ex_loop.h', 'fused_sweep_impl() {', '\n    }', 'ring_.serve_completions();'),
    'a turn of paused commands': ('core/ex_long_yield.inc', 'uint32_t long_yield_service_pending(', '\n}\n', 'announce();'),
    'a turn of held reads': ('core/reorder.cc', 'uint32_t ExLoop::held_owner_service(', '\n}\n', 'announce();'),
}
RUNS = re.compile(r'\b(?:sweep<|drain_tasks|service_\w+\(|execute\w*\(|held_admit_unit\(|\w*long_yield_rotation\()')


def part_three(src):
    need('ring_.submit_and_reap();' in src.part('core/ex_loop.h', 'void announce() {', '\n    }'), 'announce() sends nothing')
    need('submit_and_reap();' in src.part('net/uring.h', 'bool serve_completions() {', '\n    }'), 'serve_completions() sends nothing')
    for name, (path, start, end, sends) in STAGES.items():
        body = src.part(path, start, end)
        runs = [m.start() for m in RUNS.finditer(body)]
        need(runs, name, 'runs nothing: another function does it now')
        need(body.rfind(sends) > runs[-1], name, 'goes on without sending its messages')
    # A worker that waits inside a command gives its paused commands their turns, too: a save waits for them.
    need(0 < src.part('core/ex_long_yield.inc', 'uint32_t fused_progress_pass() {', '\n}\n').find('fused_baseline_pass()') <
         src.part('core/ex_long_yield.inc', 'uint32_t fused_progress_pass() {', '\n}\n').find('long_yield_owner_service()') and
         '->fused_progress_pass()' in src.part('core/genthread.cc', 'bind_fused_executor_hooks(', '});'),
         'a worker that waits inside a command leaves its paused commands alone')
    # A worker that waits inside a command runs the owner's pass, not its loop, which would send its ring.
    turn = src.part('core/thread.h', 'uint32_t progress_fused_executor() {', '\n    }')
    need(-1 < turn.find('executor_progress_(') < turn.find('if (mine->unsent()') < turn.find('mine->submit_and_reap();'),
         'a turn as an owner inside a command goes on without sending its messages')
    print('  messages leave with their stage:', ', '.join(STAGES))
    looked = src.part('core/io_loop.h', 'bool idle_work_pending(', '\n    }') + src.read('core/io_loop.h').split(
        'self_->arm_blocked();', 1)[1].split('if (sleep) {', 1)[0]
    for word in ('multi_retry_lane(', 'blocking_owner_dirty_pending(', 'busy_changed()', 'capacity_credit_ready()',
                 'ord_prepare_park(', 'memory_turn_owed()', 'turn_ready()'):
        need(word in looked, 'the look before sleeping does not read', word)
    # The first client with tracking waits until the older writes of all connections are over. The end of a command rings its
    # IO. A command that goes to wait in registries does not end, and its last owner tells the IO that still owes the word.
    leave = src.part('cmd/blocking.inc', 'void blocking_leave(', '\n}\n')
    steps = [leave.find(x) for x in ('active_tasks.fetch_sub(1, std::memory_order_seq_cst)', 'server.tracking_owes(io)', 'server.handoff_wake(io)')]
    need(-1 < steps[0] < steps[1] < steps[2], 'a command that waits in registries only does not tell the IO that waits for that')
    # A failed enqueue leaves its notice on the worker's writeback group.
    posted = src.part('core/server.h', 'void defer_completion_notice(', '\n    }')
    checked = src.part('core/wblat.h', 'bool busy_changed() const {', '\n    }')
    need('wblat_threads_[io]' in posted and 'groups.routes.missed_notice.store(true' in posted and
         'routes.missed_notice.load(' in checked, 'the writeback group must carry a missed completion to the sleep check')
    files = {str(p.relative_to(SRC)): p for p in SRC.rglob('*') if p.suffix in ('.h', '.cc', '.inc')}
    need(sum(src.read(name).count('signal_blocking_ready();') for name in files) == 1,
         'signal_blocking_ready() outside of blocking_post_ready()')
    for call, listed in REACH.items():
        pattern = re.compile(r'(?<!void )(?<!bool )(?<!\w)' + re.escape(call) if call[0] not in '.-' else re.escape(call))
        found = {name: n for name in files if name != 'net/uring.h' and (n := len(pattern.findall(src.read(name))))}
        changed = {n: (found.get(n), listed.get(n)) for n in {*found, *listed} if found.get(n) != listed.get(n)}
        need(not changed, call, 'changed (found, listed):', changed)
        print(f'  {call.strip(".->()")}: {sum(found.values())} calls in {len(found)} files')
    limit = src.part('core/io_loop.h', 'uint64_t idle_deadline_ns(uint64_t stamp, uint64_t* timer = nullptr) const {', '\n    }')
    changed = {word: (limit.count(word), n) for word, n in TIMES.items() if limit.count(word) != n}
    need(not changed, 'the times that end a sleep changed (found, listed):', changed)
    need(limit.count("std::min(deadline,") + limit.count("by(") == 23, 'a time that is not listed:',
         limit.count('std::min(deadline,') + limit.count('by('))
    net = src.read('base/park_net.h')
    need('constexpr unsigned kParkNetMs = 0;' in net.split('#else')[-1] and 'if constexpr (kParkNetMs != 0) deadline' in limit,
         'a sleep has a limit again')
    none = ('timed ? &ts : nullptr' in src.read('net/uring.h') and 'timeout_ns != kNoTimeout' in src.read('net/uring.h') and
            'ns == UINT64_MAX ? nullptr' in src.read('net/epoll.h'))
    need(none, 'a wait without a time gets one')
    print(f'  times that end a sleep: {len(TIMES)} kinds, and no limit')
    private = src.read('core/thread.h').split('ThreadCtx {', 1)[1].split('void wake_if_parked(', 1)[0]
    need(private.rfind('private:') > private.rfind('public:'), 'wake_if_parked is not private')


def one_bar(rings, waits=(5, 10), floors=(3, 7, 12)):
    """Some wait until a worker's reads up to a point have ended, each for a point of its own, and the highest point stands for
    all of them (Server::version_room_until_). `floors`: the worker's read floor goes up in these steps. `rings`: which steps
    ring. Every order of steps. Returns the first state in which somebody sleeps although his wait is over, and nobody will ring."""
    start = (0, 0, 0, tuple(('goes', False) for _ in waits))  # floor (index), step of the worker, highest point, (state, in line)
    seen, todo = {start}, [start]
    while todo:
        floor, step, bar, sleepers = todo.pop()
        after = []
        if step == 0 and floor + 1 < len(floors):
            after.append((floor + 1, 1, bar, sleepers))  # the new floor is stored
        elif step == 1:  # and then the worker looks at the point, takes the line and rings all in it
            loud = rings(floors[floor - 1], bar, floors[floor])
            after.append((floor, 0, bar, tuple(('goes', False) if loud and there else (state, there) for state, there in sleepers)))
        for i, (state, there) in enumerate(sleepers):
            put = lambda new: sleepers[:i] + (new,) + sleepers[i + 1:]
            if state == 'goes': after.append((floor, step, bar, put(('in line', True))))
            elif state == 'in line': after.append((floor, step, max(bar, waits[i]), put(('named', there))))
            elif state == 'named': after.append((floor, step, bar, put(('over' if floors[floor] > waits[i] else 'sleeps', there))))
            elif state == 'sleeps' and step == 0 and floors[floor] > waits[i]: return f'{waits[i]} sleeps at floor {floors[floor]}'
        for state in after:
            if state not in seen: seen.add(state), todo.append(state)
    return ''


def bar_rule(src):
    asked = re.search(r'if \(__builtin_expect\((.*?), false\)\) ring_version_rooms',
                      src.part('core/server.h', 'void publish_atomic_read_floor(', '\n    }'), re.S)
    need(asked, 'who lifts a read floor does not ask whether to ring')
    rule = compile(asked[1].replace('&&', ' and '), 'server.h', 'eval')
    return lambda before, until, floor: eval(rule, {}, dict(before=before, until=until, floor=floor))


def mutate():
    """A weakened or silenced file must change the verdict of part 1."""
    rlx = lambda b: re.sub(r'\bsc\)', 'relaxed)', b.replace('memory_order_seq_cst', 'memory_order_relaxed'))
    mute = lambda b: re.sub(r'wake_if_parked\(|wake_sleepers\(|\.tell\(|send_wake\(|post_ready\(|multi_post_\w+\(|'
                            r'blocking_post_ready\(|\.msg_to\(', 'nothing(', b)
    blind = lambda b: re.sub(r'\b(any_fused_inbound|any_door_up|any)\([^()]*\)', 'nothing()', b)
    base = Source()
    assert set(part_one(base, False)) == set(BROKEN)
    bad = []
    for path in list(base.files):
        noticed = []
        for name, change in (('orders', rlx), ('wakes', mute), ('looks', blind)):
            if change(base.files[path]) == base.files[path]:
                continue
            try:
                same = set(part_one(Source((path, change)), False)) == set(BROKEN)
            except Unproved:
                same = False
            noticed.append((name, not same))
        print(f'  {path}: ' + ', '.join(f'{n} {"noticed" if ok else "NOT noticed"}' for n, ok in noticed))
        if not any(ok for _, ok in noticed):
            bad.append(path)
    need(not bad, 'changes nobody noticed in', bad)


def main():
    selftest()
    if '--mutate' in sys.argv:
        return mutate()
    src = Source()
    print('one hand-over against one decision to sleep:')
    failed = part_one(src)
    new, repaired = set(failed) - set(BROKEN), set(BROKEN) - set(failed)
    need(not new, 'these pairs lose a wake:', sorted(new))
    need(not repaired, 'repaired; take them out of BROKEN:', sorted(repaired))
    # Two producers on one door: a store hides the store before it, an RMW does not.
    asleep = (REL, True, True, SC)
    shared = {how: losing(Door(how, SC), 'always', asleep, False, second=True)
              for how in ('rmw', 'store')}
    print('two producers on one door: RMW', shared['rmw'] or 'holds', '- store', shared['store'] or 'holds')
    need(not shared['rmw'], 'two producers, RMW')
    needs_gate = reachable(*binding(False), lambda o, m: not o['producer'] and not o['peer'])
    lost_wait = one_bar(bar_rule(src))
    last_only = one_bar(lambda before, until, floor: before <= until < floor)
    print('two who wait for different read points:', lost_wait or 'holds', '- if only the step over the highest rings:', last_only)
    need(not lost_wait and last_only, 'one bar for all who wait for a read point')
    print('peer without a ring yet: lost in', needs_gate, '- behind the boot gate: holds')
    need(needs_gate and not reachable(*binding(True), lambda o, m: not o['producer'] and not o['peer']),
         'boot gate')
    print('the whole rule, without any timer:')
    part_two()
    print('inventory:')
    part_three(src)
    print(f'PASS; {len(BROKEN)} pairs do not keep the rule yet:')
    for name, why in BROKEN.items():
        print(f'  {name}: {why}')


try:
    main()
except Unproved as error:
    print('FAIL', error)
    sys.exit(1)
