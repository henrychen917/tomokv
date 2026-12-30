#include <map>
#include <span>
// blocking.inc -- owner-only FIFO waiters for blocking list and sorted-set commands.
//
// This file is textually included by xshard.cc after scatter_engine.inc, xshard_commands.inc and
// atomics_glue.inc.  That placement is intentional: resumed BLMOVE/BRPOPLPUSH operations reuse the
// existing scatter state, and atomic publication can name its exact touched-key groups without
// exporting their layout or creating a second transaction engine.

namespace tomo {

enum class BlockingKind : uint8_t {
    Blpop,
    Brpop,
    Blmove,
    Brpoplpush,
    Blmpop,
    Bzmpop,
    Bzpopmin,
    Bzpopmax,
    Xread,
    Xreadgroup,
};

enum class BlockingPhase : uint8_t {
    Probe,
    NeedRegister,
    Registering,
    Parked,
    NeedSelected,
    Claimed,
    MoveRequested,
    RemapRequested,
    Transferred,
    Completed,
    Cancelled,
    MovePending,
    Serving,       // an owner serves the parked waiter in place
    MoveReturned,  // the move lost its element before it ran; its IO parks it again
    Finished,      // settled: the op has its outcome, only registry entries are left
};

enum class BlockingProbe : uint8_t { Empty, Ready, WrongType, MissingGroup, Oom };

struct BlockingEntry;
struct BlockingLine;
struct BlockingQueue;
struct BlockingState;

struct BlockingKey {
    uint8_t ns = 0;
    std::string key;
    uint64_t hash = 0;
    int32_t shard = -1;
    BlockingProbe probe = BlockingProbe::Empty;  // written only by this key's owner
    StreamID cursor{};
    StreamID wake_upper{};
    bool cursor_latest = false;
    bool cursor_resolved = true;
    bool wake_bounded = false;
    // Redis serves a waiter woken by XADD before a following pipelined XDEL. The executor-side
    // readiness observation freezes both the upper ID and its encoded reply for the async rerun.
    std::vector<uint8_t> wake_payload;
    // Only the key's owner follows this pointer. Other workers can ask whether it has a place.
    BlockingEntry* place = nullptr;
    bool leaves = false;  // it has a place there, and has to give it up (blocking_scatter_repark)
    // A note to the key's owner that the wait has changed (blocking_note): it stands on the owner's
    // list once, until the owner takes it off, and keeps the wait alive meanwhile.
    BlockingState* wait = nullptr;
    BlockingKey* next_note = nullptr;
    bool noted = false;  // through std::atomic_ref
};

struct BlockingGroup {
    int32_t shard = -1;
    std::vector<uint32_t> keys;
};

struct BlockingState {
    ~BlockingState();
    // The Op/scatter owner plus one per registry alias. Above these 32 bits: the IO that wants to register the wait
    // again as soon as nobody else holds it, plus one (blocking_register_again).
    std::atomic<uint64_t> refs{1};
    uint32_t holders() const { return static_cast<uint32_t>(refs.load(std::memory_order_acquire)); }
    std::atomic<uint32_t> active_tasks{0};
    std::atomic<uint32_t> pending{0};
    std::atomic<uint32_t> candidate{UINT32_MAX};
    std::atomic<BlockingPhase> phase{BlockingPhase::Probe};
    std::atomic<bool> counted{false};
    // The timer has asked for this run (BlockingRegistry::expire_one), so the time has ended if it finds nothing. Who is woken
    // runs as always, also after his deadline: it is his turn. Whoever asks for the run writes it (blocking_request_move).
    bool last_look = false;
    // That run has found something that is for another client, who waits there before this one. Then it takes
    // nothing, and the end of the time is judged again.
    std::atomic<bool> not_its_turn{false};
#if TOMO_STRICT_BUILD
    uint64_t connection_id = 0;
#endif
    std::atomic<bool> cancel_requested{false};
    // CLIENT UNBLOCK (Lane F). 0 = nothing requested, 1 = TIMEOUT shape, 2 = the UNBLOCKED error.
    // The cancel path deliberately produces no bytes (it exists for connection teardown), so the
    // requested shape is written at retire, on the connection's own io thread, where no executor
    // can be writing the same op.
    std::atomic<uint8_t> unblock_reply{0};
    Server* server = nullptr;
    Client* client = nullptr;
    uint64_t op_id = 0;
    uint8_t logical_db = 0;
    int64_t deadline_ms = 0;  // zero is forever
    BlockingKind kind = BlockingKind::Blpop;
    bool pop_left = true;
    uint64_t count = 1;
    uint32_t selected = UINT32_MAX;
    uint32_t xread_first_id = 0;
    std::string stream_group;
    std::string stream_consumer;
    bool stream_consumer_prepared = false;
    // Set by the thread that ran the live ACL check immediately before executing this command
    // (the owner for direct kinds, the IO for a resumed move/XREAD), before it publishes the
    // completion. Retire then keeps the reply: an executed pop or move is never answered NOPERM.
    // Also set for a wait that ended without executing anything (deadline, UNBLOCK, close).
    bool acl_checked = false;
    // A move's registry entry is in its queue, and stays there until the move is settled, so nobody
    // behind it is served first. Its queue's owner writes this, never while the move runs. (Of a unit:
    // it waits at all its keys. The last owner of the wave that put it there writes it.)
    bool holds_place = false;
    // THE KEYS AT ONE INSTANT. A command over several keys has to look at all of them as they are at one
    // moment, or it answers what never was: BLPOP takes from the second key although the first had an element
    // by then, XREAD shows one half of an EXEC. When one owner sees all the keys, its visit is that moment.
    // Otherwise the command is a unit, and has two ways (docs/design/blocking-commands.md):
    //   A pop that waits at all its keys is told of whatever comes to one of them. An owner that has got hold of
    //   it and finds that nobody owes it a look (blocking_first_of_all) knows that the keys before its own
    //   are empty, and serves it on the spot.
    //   Otherwise its connection's IO runs it as an ordinary scatter command: a pop with claims on what it
    //   finds empty (txn_pop.inc), a read with one cut. While that runs it keeps its places, as a move does.
    // For a pop that says where its keys lie, so it is asked again when a database swap has moved them
    // (blocking_keys_moved).
    std::atomic<bool> unit{false};
    // Somebody was asked for this unit at one of its keys while it ran. It has to be asked again afterwards.
    std::atomic<bool> owed{false};
    std::vector<BlockingKey> keys;
    std::vector<BlockingGroup> groups;
    std::atomic<NotifyBatch*> notify{nullptr};
};

using BlockingTimers = std::multimap<int64_t, BlockingEntry*>;

// One stable membership node per distinct registration. Its queue owns
// the state reference until after both the timer and the line are unlinked.
struct BlockingEntry {
    BlockingState* state = nullptr;
    BlockingLine* line = nullptr;
    BlockingEntry* prev = nullptr;
    BlockingEntry* next = nullptr;
    BlockingTimers::iterator timer;
    uint32_t key_index = 0;
    bool armed = false;
};

// The clients that wait at one key for the same supply, in the order they came: the elements of a
// list, the members of a sorted set, the new entries of a stream for one of its groups. When the
// first of them gets nothing, nobody behind it does. So a wake costs the clients it serves and one
// look more, however many wait. XREAD takes nothing away and each client has a position of its own:
// that line is always asked to its end.
struct BlockingLine {
    BlockingQueue* queue = nullptr;
    const std::string* name = nullptr;  // in its queue
    BlockingLine* prev = nullptr;
    BlockingLine* next = nullptr;
    BlockingEntry* head = nullptr;
    BlockingEntry* tail = nullptr;
    bool group = false;
    bool each = false;
};

struct BlockingQueueKey {
    std::string key;
    uint8_t ns = 0;
    uint64_t hash = 0;
};

struct BlockingQueueProbe {
    uint64_t hash;
    Slice key;
};
struct BlockingQueueHash {
    using is_transparent = void;
    size_t operator()(const BlockingQueueKey& key) const { return key.hash; }
    size_t operator()(const BlockingQueueProbe& key) const { return key.hash; }
};
struct BlockingQueueEqual {
    using is_transparent = void;
    bool operator()(const BlockingQueueKey& a, const BlockingQueueKey& b) const {
        return a.hash == b.hash && a.ns == b.ns && a.key == b.key;
    }
    bool operator()(const BlockingQueueProbe& a, const BlockingQueueKey& b) const {
        return a.hash == b.hash && a.key.ns == b.ns && a.key.n == b.key.size() &&
               (!a.key.n || std::memcmp(a.key.p, b.key.data(), a.key.n) == 0);
    }
};

// One key with waiting clients: its lines, and its places in the tour of all keys and among the
// keys that were woken.
struct BlockingQueue {
    std::unordered_map<BlockingState*, BlockingEntry> members;
    std::unordered_map<std::string, BlockingLine> lines;
    const BlockingQueueKey* name = nullptr;
    BlockingQueue* prev = nullptr;
    BlockingQueue* next = nullptr;
    BlockingQueue* woken_prev = nullptr;
    BlockingQueue* woken_next = nullptr;
    BlockingLine* head = nullptr;
    BlockingLine* tail = nullptr;
    size_t groups = 0;  // clients in lines for a group
    bool woken = false;
    bool passed_over =
        false;  // it has something, and not everybody here was asked in the last turn
};

// DEBUG-only two-stage schedule: 1 holds before the owner registration recheck;
// 2 lets that recheck run, then retains its last Task until explicitly released.
// No worker is stopped, no timer expires, and no per-client storage is allocated.
extern std::atomic<uint32_t> debug_xread_hold;
extern std::atomic<uint32_t> debug_xread_stage;

namespace {

[[gnu::noinline]]
bool blocking_debug_xread_hold(const BlockingState& state, BlockingPhase phase) {
    if (state.kind != BlockingKind::Xread) return false;
    const uint32_t held = debug_xread_hold.load(std::memory_order_relaxed);
    if (held == 1 && phase == BlockingPhase::Registering) {
        debug_xread_stage.store(1, std::memory_order_release);
        return true;
    }
    if (held == 2 && phase == BlockingPhase::MovePending) {
        uint32_t seen = debug_xread_stage.load(std::memory_order_relaxed);
        if (seen < 2)
            debug_xread_stage.compare_exchange_strong(seen, 2, std::memory_order_release,
                                                      std::memory_order_relaxed);
        return true;
    }
    return false;
}

void blocking_state_retain(BlockingState* state) {
    state->refs.fetch_add(1, std::memory_order_relaxed);
}

void blocking_state_release(BlockingState* state) {
    if (!state) return;
    Server* const server = state->server;
    const uint64_t held = state->refs.fetch_sub(1, std::memory_order_acq_rel);
    const uint32_t holders = static_cast<uint32_t>(held), again = static_cast<uint32_t>(held >> 32);
    if (holders == 1)
        delete state;
    else if (holders == 2 && again)  // the bell, for which it looks at its connections once more
        if (const ThreadCtx* self = blocking_bound_executor())
            (void)server->thread(again - 1).raise<Door::Owner>(server->thread(self->id()));
}

// The connection's IO has to register this wait again, and does so when it alone holds it (blocking_resume_move).
// The last of the others tells it. The caller is one of them until all places of the wait are sure to go.
void blocking_register_again(BlockingState& state) {
    state.refs.fetch_add(uint64_t{state.client->ifid_thread() + 1} << 32,
                         std::memory_order_acq_rel);
}

#ifdef TOMO_BLOCKING_COMPLETION_UNIT
// Test-only (blockrace): fires between the phase store and the participant decision in
// blocking_publish_completion, so a unit can drive the second offerer deterministically.
// Guarded out of every production build.
void (*blocking_completion_unit_hook)(BlockingState&, ThreadCtx&, Ring&) = nullptr;
#endif
#ifdef TOMO_BLOCKING_UAF_UNIT
// Test-only (blockrace): fires after op.state.exchange(Done) and before the post-Done read of
// state.server/state.client, so a unit can free the BlockingState from a second thread and expose
// the read-after-Done. Guarded out of every production build.
void (*blocking_uaf_after_done_hook)(BlockingState&) = nullptr;
// Fires after a refused move was handed back to its IO, so a unit can run that IO right there.
void (*blocking_uaf_after_repark_hook)() = nullptr;
#endif

bool blocking_phase_live(BlockingPhase phase) {
    return phase == BlockingPhase::Registering || phase == BlockingPhase::Parked;
}

void blocking_atomic_min(std::atomic<uint32_t>& value, uint32_t candidate) {
    uint32_t current = value.load(std::memory_order_relaxed);
    while (candidate < current &&
           !value.compare_exchange_weak(current, candidate, std::memory_order_acq_rel,
                                        std::memory_order_relaxed)) {
    }
}

// Nobody reads these notes any more (shutdown).
void blocking_drop_notes(BlockingKey* note) {
    while (note) {
        BlockingState* state = note->wait;
        note = note->next_note;
        blocking_state_release(state);
    }
}

BlockingGroup* blocking_group_for(BlockingState& state, int32_t shard) {
    for (BlockingGroup& group : state.groups)
        if (group.shard == shard) return &group;
    return nullptr;
}

Slice blocking_key_slice(const BlockingKey& key) {
    return Slice(key.key.data(), static_cast<uint32_t>(key.key.size()), key.ns);
}

bool blocking_is_list(BlockingKind kind) {
    return kind != BlockingKind::Bzmpop && kind != BlockingKind::Bzpopmin &&
           kind != BlockingKind::Bzpopmax && kind != BlockingKind::Xread &&
           kind != BlockingKind::Xreadgroup;
}

bool blocking_is_move(BlockingKind kind) {
    return kind == BlockingKind::Blmove || kind == BlockingKind::Brpoplpush;
}

bool blocking_is_stream(BlockingKind kind) {
    return kind == BlockingKind::Xread || kind == BlockingKind::Xreadgroup;
}

// Does one visit of one owner see all its keys? (The strict engine collects several streams at one M of its own:
// strict_blocking_read_dispatch.)
bool blocking_needs_unit(const BlockingState& state) {
    if (blocking_is_move(state.kind) || state.kind == BlockingKind::Xreadgroup) return false;
#if TOMO_STRICT_BUILD
    if (state.kind == BlockingKind::Xread) return false;
#endif
    // A reader is looked at twice, when it is woken and when it is answered.
    if (state.kind == BlockingKind::Xread) return state.keys.size() > 1;
    for (const BlockingKey& key : state.keys)
        if (key.shard != state.keys.front().shard) return true;
    return false;
}

// Under the boundary of a database swap: the keys of a parked wait lie elsewhere now, together or apart. As it
// waits at all of them, a pop has its places in either case.
void blocking_keys_moved(BlockingState& state) {
    if (blocking_is_move(state.kind) || blocking_is_stream(state.kind)) return;
    const bool unit = blocking_needs_unit(state);
    state.unit.store(unit, std::memory_order_relaxed);
    state.holds_place = unit;
}

// One place for the three timeout errors, so the two callers (here and the transaction executor
// in multi.inc) cannot drift apart. Redis parses the timeout with string2ld -- a long double, so
// "0x10", "+5" and "1e-400" are all legal -- then rejects a POSITIVE overflow before it looks at
// the sign, and looks at the sign of the MILLISECONDS. See parse_timeout_ms in src/base/numeric.h.
bool blocking_reply_timeout_error(Op& op, TimeoutStatus status) {
    switch (status) {
        case TimeoutStatus::NotAFloat:
            reply_err(op.sink(), "ERR timeout is not a float or out of range");
            return true;
        case TimeoutStatus::OutOfRange:
            reply_err(op.sink(), "ERR timeout is out of range");
            return true;
        case TimeoutStatus::Negative:
            reply_err(op.sink(), "ERR timeout is negative");
            return true;
        case TimeoutStatus::Ok:
            return false;
    }
    return false;
}

bool blocking_parse_positive_count(Op& op, Slice input, uint64_t& count) {
    int64_t parsed = 0;
    if (!parse_i64(input, parsed) || parsed < 1) {
        reply_err(op.sink(), "ERR count should be greater than 0");
        return false;
    }
    count = static_cast<uint64_t>(parsed);
    return true;
}

bool blocking_classify(Op& op, BlockingKind& kind) {
    const char* name = op.spec->name;
    if (!std::strcmp(name, "BLPOP"))
        kind = BlockingKind::Blpop;
    else if (!std::strcmp(name, "BRPOP"))
        kind = BlockingKind::Brpop;
    else if (!std::strcmp(name, "BLMOVE"))
        kind = BlockingKind::Blmove;
    else if (!std::strcmp(name, "BRPOPLPUSH"))
        kind = BlockingKind::Brpoplpush;
    else if (!std::strcmp(name, "BLMPOP"))
        kind = BlockingKind::Blmpop;
    else if (!std::strcmp(name, "BZMPOP"))
        kind = BlockingKind::Bzmpop;
    else if (!std::strcmp(name, "BZPOPMIN"))
        kind = BlockingKind::Bzpopmin;
    else if (!std::strcmp(name, "BZPOPMAX"))
        kind = BlockingKind::Bzpopmax;
    else if (!std::strcmp(name, "XREAD"))
        kind = BlockingKind::Xread;
    else if (!std::strcmp(name, "XREADGROUP"))
        kind = BlockingKind::Xreadgroup;
    else
        return false;
    return true;
}

bool blocking_validate(Op& op, BlockingState& state, uint32_t& first_key, uint32_t& key_count,
                       uint32_t& timeout_arg) {
    first_key = 1;
    key_count = 0;
    timeout_arg = 0;
    state.count = 1;
    state.pop_left = true;

    switch (state.kind) {
        case BlockingKind::Blpop:
        case BlockingKind::Brpop:
        case BlockingKind::Bzpopmin:
        case BlockingKind::Bzpopmax:
            timeout_arg = op.argc() - 1;
            key_count = op.argc() - 2;
            state.pop_left =
                state.kind == BlockingKind::Blpop || state.kind == BlockingKind::Bzpopmin;
            break;
        case BlockingKind::Blmove:
            first_key = 1;
            key_count = 1;  // only the source blocks; destination is part of resumed LMOVE
            timeout_arg = 5;
            if (!(op.arg(3).eq_icase("left") || op.arg(3).eq_icase("right")) ||
                !(op.arg(4).eq_icase("left") || op.arg(4).eq_icase("right"))) {
                reply_syntax(op.sink());
                return false;
            }
            state.pop_left = op.arg(3).eq_icase("left");
            break;
        case BlockingKind::Brpoplpush:
            first_key = 1;
            key_count = 1;
            timeout_arg = 3;
            state.pop_left = false;
            break;
        case BlockingKind::Blmpop:
        case BlockingKind::Bzmpop: {
            int64_t parsed_keys = 0;
            if (!parse_i64(op.arg(2), parsed_keys) || parsed_keys < 1) {
                reply_err(op.sink(), "ERR numkeys should be greater than 0");
                return false;
            }
            if (static_cast<uint64_t>(parsed_keys) > UINT32_MAX) {
                reply_syntax(op.sink());
                return false;
            }
            key_count = static_cast<uint32_t>(parsed_keys);
            first_key = 3;
            timeout_arg = 1;
            const uint64_t edge_arg64 = static_cast<uint64_t>(first_key) + key_count;
            if (edge_arg64 >= op.argc()) {
                reply_syntax(op.sink());
                return false;
            }
            const uint32_t edge_arg = static_cast<uint32_t>(edge_arg64);
            if (state.kind == BlockingKind::Blmpop) {
                if (op.arg(edge_arg).eq_icase("left"))
                    state.pop_left = true;
                else if (op.arg(edge_arg).eq_icase("right"))
                    state.pop_left = false;
                else {
                    reply_syntax(op.sink());
                    return false;
                }
            } else {
                if (op.arg(edge_arg).eq_icase("min"))
                    state.pop_left = true;
                else if (op.arg(edge_arg).eq_icase("max"))
                    state.pop_left = false;
                else {
                    reply_syntax(op.sink());
                    return false;
                }
            }
            uint32_t tail = edge_arg + 1;
            if (tail != op.argc()) {
                if (tail + 2 != op.argc() || !op.arg(tail).eq_icase("count") ||
                    !blocking_parse_positive_count(op, op.arg(tail + 1), state.count)) {
                    if (!op.replied()) reply_syntax(op.sink());
                    return false;
                }
            }
            break;
        }
        case BlockingKind::Xread: {
            StreamXreadArgs parsed;
            if (!stream_parse_xread(op, parsed)) return false;
            if (!parsed.block) {
                reply_err(op.sink(), "ERR internal blocking routing error");
                return false;
            }
            first_key = parsed.first_key;
            key_count = parsed.key_count;
            state.xread_first_id = parsed.first_id;
            state.count = parsed.count;
            timeout_arg = UINT32_MAX;
            state.deadline_ms = parsed.deadline_ms;
            break;
        }
        case BlockingKind::Xreadgroup: {
            StreamXreadGroupArgs parsed;
            if (!stream_parse_xreadgroup(op, parsed) || !parsed.block || !parsed.new_entries) {
                if (!op.replied()) reply_err(op.sink(), "ERR internal blocking routing error");
                return false;
            }
            first_key = parsed.key_arg;
            key_count = 1;
            state.count = parsed.count;
            timeout_arg = UINT32_MAX;
            try {
                state.stream_group.assign(op.arg(parsed.group_arg).p, op.arg(parsed.group_arg).n);
                state.stream_consumer.assign(op.arg(parsed.consumer_arg).p,
                                             op.arg(parsed.consumer_arg).n);
            } catch (const std::bad_alloc&) {
                reply_err(op.sink(), "ERR out of memory");
                return false;
            }
            state.deadline_ms = parsed.deadline_ms;
            break;
        }
    }

    if (!key_count || static_cast<uint64_t>(first_key) + key_count > op.argc()) {
        reply_syntax(op.sink());
        return false;
    }
    if (state.kind == BlockingKind::Xread || state.kind == BlockingKind::Xreadgroup) return true;
    int64_t timeout_ms = 0;
    if (blocking_reply_timeout_error(op, parse_timeout_ms(op.arg(timeout_arg), timeout_ms)))
        return false;
    // Zero means no deadline. Reachable two ways: an explicit 0, and a NEGATIVE timeout smaller
    // than a millisecond, which rounds up to -0 rather than to a negative count.
    if (timeout_ms != 0) {
        timespec now{};
        ::clock_gettime(CLOCK_REALTIME, &now);
        const int64_t now_ms = static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
        if (timeout_ms > INT64_MAX - now_ms) {
            reply_err(op.sink(), "ERR timeout is out of range");
            return false;
        }
        state.deadline_ms = now_ms + timeout_ms;
    }
    return true;
}
void blocking_notify_sender(Server& server, ThreadCtx& self, Ring& ring, Client* client) {
    ThreadCtx& sender = server.thread(client->ifid_thread());
    const uint32_t slot = client->wb_slot();
    if (slot != Client::kNoWbSlot) return sender.post_ready(self, ring, slot);
    if (client->retire_queued().exchange(true, std::memory_order_acq_rel)) return;
    if (sender.post<Door::Client>(self, ring, client) == Posted::Kept) {
        self.sig().notify_drop++;
        server.defer_completion_notice(self.id(), client);  // keep the claim; reposted per pass
    }
}

thread_local ThreadCtx* blocking_tls_self = nullptr;
thread_local Ring* blocking_tls_ring = nullptr;
// Keep the retry signal in the existing TLS gap between the bool below and
// these pointers. Default object/link audits verify every old TLS offset and
// the TLS segment size. Producers touch it only for retries or cold fences.
struct MultiRetrySignal {
    std::atomic<bool> pending{false};
};
static_assert(sizeof(MultiRetrySignal) == 1);
constinit thread_local MultiRetrySignal multi_retry_signal;
thread_local bool blocking_tls_defer_plain = false;
// Keys made ready while publication was deferred (EXEC, scripts), in the
// order they were made ready on this owner. Redis serves blocked clients in that order; the
// deferred path only marked the shard dirty, and the sweep then served queues in hash-table
// order. Filled only for shards with blocking waiters; served at the next sweep of this owner.
struct BlockingDeferredReady {
    Shard* shard;
    uint64_t hash;
    std::string key;
    uint8_t ns;
};
thread_local std::vector<BlockingDeferredReady> blocking_tls_deferred_ready;

void blocking_count_parked(BlockingState& state) {
    if (!state.counted.exchange(true, std::memory_order_acq_rel)) {
        state.server->blocking_client_parked();
    }
}

// The wait at this key has ended, or goes on after it was held: its owner looks at its place, and at
// nobody else's. Any thread. The owner answers a note after it has cleared `noted`, so a change that
// finds the note still standing is seen when it is read.
void blocking_note(Server& server, BlockingState& state, BlockingKey& key, ThreadCtx& from,
                   Ring* ring) {
    // A reference can belong to a participant, even when this key never queued.
    // A shard without a registry cannot consume a note. Only notify an actual place.
    if (!std::atomic_ref(key.place).load(std::memory_order_acquire)) return;
    if (std::atomic_ref(key.noted).exchange(true, std::memory_order_acq_rel)) return;
    blocking_state_retain(&state);
    key.wait = &state;
    // A database swap may be moving this name right now. The owner that finds it gone passes the note on.
    const int32_t id = std::atomic_ref(key.shard).load(std::memory_order_relaxed);
    Shard& shard = server.shard(id);
    // An owner looks at shards that have something waiting, and only while the server has. A note can outlive
    // the last wait, and it holds a wait that has to be registered again (blocking_state_release).
    server.blocking_waiter_added();
    shard.blocking_waiter_added();
    std::atomic<BlockingKey*>& notes = server.blocking_signal(id).notes;
    key.next_note = notes.load(std::memory_order_relaxed);
    while (!notes.compare_exchange_weak(key.next_note, &key, std::memory_order_seq_cst,
                                        std::memory_order_relaxed)) {
    }
    fence_beside_rmw();  // then look whether the owner sleeps
    if (ring) server.thread(server.worker_of_shard(id)).tell(from, *ring);
}

// Keys of this shard can be ready for clients that wait for them: count it up, then tell the owner.
void blocking_post_ready(Server& server, ThreadCtx& from, Ring* ring, Shard& shard) {
    shard.signal_blocking_ready();
    if (ring) server.thread(server.worker_of_shard(shard.id())).tell(from, *ring);
}

// The connection's IO registers this waiter again, behind everyone else. A database swap moves its
// waiters in order (blocking_swap_step). This is for DEBUG RELOAD, which can load another map.
bool blocking_request_remap(BlockingState& state, ThreadCtx& self, Ring& ring) {
    if (!state.server->databases().remapped() || state.keys.empty() ||
        state.server->database_boundary_active())
        return false;
    DatabaseMap::Read map(state.server->databases());
    if (map[state.logical_db] == state.keys.front().ns) return false;
    BlockingPhase expected = BlockingPhase::Parked;
    if (!state.phase.compare_exchange_strong(expected, BlockingPhase::RemapRequested,
                                             std::memory_order_acq_rel))
        return false;
    blocking_register_again(state);  // the caller has come to one of its places
    for (BlockingKey& key : state.keys) blocking_note(*state.server, state, key, self, &ring);
    blocking_notify_sender(*state.server, self, ring, state.client);
    return true;
}

// CLIENT PAUSE holds the command: no part of it runs before the end of the pause.
bool blocking_paused(const Server& server, const Op& op) {
    const uint64_t end = server.climon_pause_end_ms();
    return end && now_ns() / 1000000ull < end &&
           (server.climon_pause_mode() == Server::kPauseAll || command_pause_write(op));
}

void blocking_reply_timeout(Op& op, BlockingKind) {
    // Redis 7.4 uses the blocking-command null shape for every member of this family, including
    // BLMOVE and the legacy BRPOPLPUSH.  Under RESP2 that is a null array (`*-1`), not the null
    // bulk string their non-blocking move counterparts return; RESP3 collapses both to `_`.
    reply_null_array(op.sink(), op.resp3());
}

// Nothing ran. Retirement writes the reply, as after CLIENT UNBLOCK. Until then the command has no
// reply, and that is how the log knows to let it pass.
void blocking_time_out(BlockingState& state) {
    state.unblock_reply.store(1, std::memory_order_release);
    state.acl_checked = true;  // nothing was executed
}

// A reply can show what the owners of its keys did, so it waits until the log covers that.
// Without a reply nothing ran (timeout, unblock), nothing is shown, and nobody is waited for.
bool blocking_waits_for_log(Server& server, ThreadCtx& self, Op& op, Client* client) {
    if (!server.aof().configured() || !op.replied()) return false;
    AofManager::Owners owners;
    blocking_participants(server, op, owners.words);
    return server.aof().defer_completion(self.id(), op, client, &owners);
}

// WHO SETTLES A WAIT. Data, the deadline, CLIENT UNBLOCK, CLIENT KILL and a closed connection all claim
// the same phase by compare-and-swap, and only one can win. An owner holds the claim as Serving until
// its reply is written. The last participant to leave (active_tasks) settles the outcome by the
// step to Finished. So nobody can publish a cancellation while an owner still pops, and nobody
// publishes twice.

// A cancellation wins only over a phase that has promised nothing: never over a pop that runs, a
// written reply or a move that is on its way.
bool blocking_cancel_phase(BlockingState& state, BlockingPhase& phase) {
    while (phase != BlockingPhase::Serving && phase != BlockingPhase::Transferred &&
           phase != BlockingPhase::Completed && phase != BlockingPhase::Cancelled &&
           phase != BlockingPhase::Finished)
        if (state.phase.compare_exchange_weak(phase, BlockingPhase::Cancelled,
                                              std::memory_order_seq_cst)) {
            phase = BlockingPhase::Cancelled;
            return true;
        }
    return false;
}

// The caller is a participant and leaves. The seq_cst operations here and in blocking_end_wait are a
// Dekker pair: a registrar that parks the waiter while its connection asks to cancel sees the
// request, or the connection sees Parked.
void blocking_leave(BlockingState& state, ThreadCtx& self, Ring& ring) {
    // Once this participant is out, another owner can serve and settle the wait, and the state is
    // freed. Hold it, from while it is still certain to exist.
    struct Reference {
        BlockingState* state;
        explicit Reference(BlockingState* held) : state(held) { blocking_state_retain(held); }
        ~Reference() { blocking_state_release(state); }
    } reference(&state);
    if (state.active_tasks.fetch_sub(1, std::memory_order_seq_cst) != 1) return;
    BlockingPhase phase = state.phase.load(std::memory_order_seq_cst);
    if (state.cancel_requested.load(std::memory_order_seq_cst))
        (void)blocking_cancel_phase(state, phase);
    // Capture server and client before publishing: once the outcome is visible the connection's IO
    // thread can retire the op and free this BlockingState.
    Server& server = *state.server;
    Client* client = state.client;
    // Registration reprobes close the XADD-before-waiter window. IO resumes the move only when the
    // last owner Task has departed, so the last one always tells it.
    if (phase == BlockingPhase::MovePending &&
        state.phase.compare_exchange_strong(phase, BlockingPhase::MoveRequested,
                                            std::memory_order_seq_cst))
        phase = BlockingPhase::MoveRequested;
    if (phase == BlockingPhase::MoveRequested) {
        blocking_notify_sender(server, self, ring, client);
        return;
    }
    if (phase == BlockingPhase::Parked) {
        // It waits in registries only now, and nothing tells its IO so: there is nothing to do. Two
        // can have waited for this moment: a seal, and the first client with tracking, for whom each
        // IO says when none of its older commands can write any more.
        const uint32_t io = client->ifid_thread();
        if (__builtin_expect(server.handoff_word().open() || server.tracking_owes(io), false))
            server.handoff_wake(io);
        return;
    }
    const bool cancelled = phase == BlockingPhase::Cancelled;
    if (!cancelled && phase != BlockingPhase::Completed) return;
    // A visitor that came after the end finds Finished and leaves an op alone that may already
    // belong to another command.
    if (!state.phase.compare_exchange_strong(phase, BlockingPhase::Finished,
                                             std::memory_order_seq_cst))
        return;
    if (cancelled) state.acl_checked = true;  // nothing was executed
    Op& op = client->rob().at(state.op_id);
    slowlog_complete(op);
    if (!cancelled && blocking_waits_for_log(server, self, op, client)) return;
    if (op.state.exchange(OpState::Done, std::memory_order_acq_rel) != OpState::Done) {
#ifdef TOMO_BLOCKING_UAF_UNIT
        if (blocking_uaf_after_done_hook) blocking_uaf_after_done_hook(state);
#endif
        blocking_notify_sender(server, self, ring, client);
    }
}

void blocking_task_done(BlockingState& state, ThreadCtx& self, Ring& ring) {
    latency_tracking_pause(state.client->rob().at(state.op_id));
    blocking_leave(state, self, ring);
}

// A unit waits again. Who came to it meanwhile has left word (BlockingRegistry::ask), and is told to ask again.
// Who comes from here on finds it parked. The caller holds the state.
void blocking_owed_turn(BlockingState& state, ThreadCtx& self, Ring& ring) {
    if (state.unit && state.owed.exchange(false, std::memory_order_seq_cst))
        for (BlockingKey& key : state.keys) blocking_note(*state.server, state, key, self, &ring);
}

// An owner gives a claim back unused. A close that came meanwhile could not take the wait from it:
// honour that on the way out.
void blocking_unclaim(BlockingState& state, ThreadCtx& self, Ring& ring) {
    state.active_tasks.fetch_add(1, std::memory_order_seq_cst);
    state.phase.store(BlockingPhase::Parked, std::memory_order_seq_cst);
    blocking_owed_turn(state, self, ring);
    blocking_leave(state, self, ring);
}

// The connection's own IO ends a wait. True: this call won, so no element and no other reply comes,
// and the op is settled when the last participant leaves (normally right here).
bool blocking_end_wait(BlockingState& state, ThreadCtx& self, Ring& ring) {
    BlockingPhase phase = state.phase.load(std::memory_order_seq_cst);
    bool won = false;
    while (!won && (phase == BlockingPhase::Parked || phase == BlockingPhase::RemapRequested ||
                    phase == BlockingPhase::MoveRequested || phase == BlockingPhase::MoveReturned))
        won = state.phase.compare_exchange_weak(phase, BlockingPhase::Cancelled,
                                                std::memory_order_seq_cst);
    if (won) {
        state.active_tasks.fetch_add(1, std::memory_order_seq_cst);
        blocking_leave(state, self, ring);
    }
    return won;
}

#if TOMO_STRICT_BUILD
void blocking_strict_m_defer(Shard& shard, Server& server, uint64_t cut);
#endif
BlockingProbe blocking_probe_key(Shard& shard, BlockingState& state, BlockingKey& key) {
#if TOMO_STRICT_BUILD
    struct ProbeCut : FlatStore::ReadContextScope {
        ProbeCut(Shard& shard, BlockingState& state, BlockingKey& key)
            : ReadContextScope(shard.store()) {
            FlatStore& store = shard.store();
            // Write serves must observe the same newest committed image as
            // their pop. Their own larger X and rule R order the reply. Only
            // XREAD is a read at M; a push must retain blocked-writer priority.
#ifdef TOMO_STRICT3FIX_OLD_BLOCKING_PROBE
            const bool read = true;  // negative-control
#else
            const bool read = state.kind == BlockingKind::Xread;
#endif
            const auto snapshot = read ? state.server->atomic_snapshot() : UINT64_MAX;
            store.atomic_set_read_context(snapshot, state.connection_id);
            if (read && store.atomic_has_record(key.hash, blocking_key_slice(key)))
                blocking_strict_m_defer(shard, *state.server, snapshot);
        }
    } cut(shard, state, key);
#endif
    KvObj* object = shard.notify_carrier()
                        ? shard.store_find<true>(key.hash, blocking_key_slice(key))
                        : shard.store().find(key.hash, blocking_key_slice(key));
    // Redis's stream probe path uses lookupKeyRead (and LOOKUP_NOEFFECTS when waking a waiter),
    // both of which feed the public hit/miss counters. List/zset blocking probes are write lookups.
    // (A unit counts them in its look, once for the check of the types and once for the content.)
    if ((state.kind == BlockingKind::Xread && !state.unit) ||
        state.kind == BlockingKind::Xreadgroup)
        shard.note_keyspace_read(object);
    if (!object) {
        if (state.kind == BlockingKind::Xread && key.cursor_latest && !key.cursor_resolved) {
            key.cursor = {};
            key.cursor_resolved = true;
        }
        return state.kind == BlockingKind::Xreadgroup ? BlockingProbe::MissingGroup
                                                      : BlockingProbe::Empty;
    }
    const Type wanted =
        (state.kind == BlockingKind::Xread || state.kind == BlockingKind::Xreadgroup) ? Type::Stream
        : blocking_is_list(state.kind)                                                ? Type::List
                                                                                      : Type::Zset;
    if (static_cast<Type>(object->type) != wanted) return BlockingProbe::WrongType;
    if (state.kind == BlockingKind::Xread) {
        if (key.cursor_latest && !key.cursor_resolved) {
            if (!stream_resolve_xread_id(object, key.cursor)) return BlockingProbe::WrongType;
            key.cursor_resolved = true;
        }
        if (!stream_object_has_live_after(object, key.cursor)) return BlockingProbe::Empty;
        if (state.unit)
            return BlockingProbe::Ready;  // its look comes later, at one cut for all streams
        // Freeze this key at the owner-side readiness observation. Re-entry is asynchronous: a
        // pipelined second XADD may execute before the scatter rerun, but Redis wakes the waiter
        // for the first publication rather than widening that already-claimed reply.
        if (!stream_object_last_id(object, key.wake_upper)) return BlockingProbe::WrongType;
        key.wake_bounded = true;
        key.wake_payload.clear();
        shard.note_keyspace_read(object);
        const StreamReadResult captured = stream_xread_collect(
            object, key.cursor, false, state.count, key.wake_payload, &key.wake_upper);
        if (captured != StreamReadResult::Ready) key.wake_payload.clear();
        return BlockingProbe::Ready;
    }
    if (state.kind == BlockingKind::Xreadgroup) {
        const Slice group(state.stream_group.data(),
                          static_cast<uint32_t>(state.stream_group.size()));
        StreamGroupProbe probe;
        if (!state.stream_consumer_prepared) {
            probe = stream_group_prepare_waiter(
                shard, blocking_key_slice(key), key.hash, group,
                Slice(state.stream_consumer.data(),
                      static_cast<uint32_t>(state.stream_consumer.size())));
            if (probe != StreamGroupProbe::Oom && probe != StreamGroupProbe::MissingGroup &&
                probe != StreamGroupProbe::WrongType && probe != StreamGroupProbe::Corrupt)
                state.stream_consumer_prepared = true;
        } else {
            probe = stream_group_probe(shard, blocking_key_slice(key), key.hash, group);
        }
        if (probe == StreamGroupProbe::Ready) return BlockingProbe::Ready;
        if (probe == StreamGroupProbe::Empty) return BlockingProbe::Empty;
        if (probe == StreamGroupProbe::WrongType) return BlockingProbe::WrongType;
        if (probe == StreamGroupProbe::Oom) return BlockingProbe::Oom;
        return BlockingProbe::MissingGroup;
    }
    return CollectionRef(object).entries() ? BlockingProbe::Ready : BlockingProbe::Empty;
}

// Would a read that comes now find something at this key for a client that waits here? Asked at the end of its time.
// It counts no lookup. What somebody has just taken is still there for all others until his version is shown, and what
// has just been put there is not there for them yet: for the answer nil the key has to be empty either way.
bool blocking_finds(Shard& shard, const BlockingState& state, const BlockingKey& key) {
    FlatStore& store = shard.store();
    const FlatStore::ReadContextScope callers(store);
    const Slice name = blocking_key_slice(key);
    for (const uint64_t cut : {uint64_t{UINT64_MAX}, state.server->atomic_snapshot()}) {
        store.atomic_set_read_context(cut, 0);
        if (state.kind == BlockingKind::Xreadgroup) {  // also without the group: the answer is an error then
            const Slice group(state.stream_group.data(),
                              static_cast<uint32_t>(state.stream_group.size()));
            if (stream_group_probe(shard, name, key.hash, group) != StreamGroupProbe::Empty)
                return true;
            continue;
        }
        KvObj* const object = store.find(key.hash, name);
        if (!object) continue;
        const Type type = static_cast<Type>(object->type);
        if (state.kind == BlockingKind::Xread) {
            if (type == Type::Stream && stream_object_has_live_after(object, key.cursor))
                return true;
        } else if (type == (blocking_is_list(state.kind) ? Type::List : Type::Zset) &&
                   CollectionRef(object).entries()) {
            return true;
        }
    }
    return false;
}

// Not-ready queue policy. FIFO kinds (lists, zsets) BLOCK: the front waiter owns the next push,
// and a later waiter must not jump it. Stream waiters (XREAD BLOCK, later) are SKIPPED: each
// waits on its own cursor into the same collection, so "not ready" is a property of the waiter,
// not the key, and a stalled cursor must not strand an already-satisfiable waiter behind it.
bool blocking_pick(const BlockingState& state, uint32_t& selected, bool& wrong_type,
                   bool& missing_group, bool& oom) {
    selected = UINT32_MAX;
    wrong_type = false;
    missing_group = false;
    oom = false;
    for (uint32_t i = 0; i < state.keys.size(); i++) {
        if (state.unit && state.keys[i].probe != BlockingProbe::Empty) {
            selected = i;  // what is there decides, also if it is of another type
            return true;
        }
        if (state.keys[i].probe == BlockingProbe::WrongType) {
            wrong_type = true;
            return true;
        }
        if (state.keys[i].probe == BlockingProbe::MissingGroup) {
            missing_group = true;
            return true;
        }
        if (state.keys[i].probe == BlockingProbe::Oom) {
            oom = true;
            return true;
        }
        if (state.keys[i].probe == BlockingProbe::Ready) {
            selected = i;
            return true;
        }
    }
    return false;
}

// One owner sample per distinct shard, valid through the final quiet-post flush.
// A new phase may not start once this IO has acknowledged a drain or latched a sealed shard.
// In-flight probe/registration waves are holders and must keep running.
static_assert(kMaxThreads <= UINT8_MAX + 1);
using BlockingOwners = std::array<uint8_t, Server::shard_route_slots()>;

// Every owner puts the client down at its keys. Each round begins without what was heard in the one before: a key that
// called then can be empty by now, and then no owner calls again (docs/design/blocking-commands.md).
bool blocking_post_groups(BlockingState& state, ThreadCtx& self, Ring& ring) {
    BlockingOwners routes;
    uint32_t needed[kMaxThreads] = {};
    uint32_t participants[kMaxThreads];
    uint32_t nparticipants = 0;
    for (const BlockingGroup& group : state.groups) {
        const auto owner = state.server->worker_of_shard(group.shard);
        routes[group.shard] = owner;
        if (needed[owner]++ == 0) participants[nparticipants++] = owner;
    }
    for (uint32_t i = 0; i < nparticipants; i++) {
        const uint32_t owner = participants[i];
        if (state.server->thread(owner).task_free_slots(self.id()) < needed[owner] &&
            !self.await_task_room(state.server->thread(owner), needed[owner])) {
            step_wait_known = true;  // the door Room
            return false;
        }
    }

    state.pending.store(static_cast<uint32_t>(state.groups.size()), std::memory_order_relaxed);
    state.active_tasks.fetch_add(static_cast<uint32_t>(state.groups.size()),
                                 std::memory_order_relaxed);
    for (BlockingKey& key : state.keys) key.probe = BlockingProbe::Empty;
    state.candidate.store(UINT32_MAX, std::memory_order_relaxed);
    state.phase.store(BlockingPhase::Registering, std::memory_order_release);
    for (const BlockingGroup& group : state.groups) {
        const uint32_t owner_id = routes[group.shard];
        ThreadCtx& owner = state.server->thread(owner_id);
        const Task task{state.client, state.op_id, group.shard,
                        reinterpret_cast<ScatterState*>(&state)};
        if (!owner.post_task_quiet(self.id(), task, self.sig())) std::abort();
    }
    for (uint32_t i = 0; i < nparticipants; i++) {
        ThreadCtx& owner = state.server->thread(participants[i]);
        owner.flush_task_notify(self.id(), ring, self.sig());
    }
    return true;
}

bool blocking_post_selected(BlockingState& state, ThreadCtx& self, Ring& ring) {
    const int32_t shard = state.keys[state.selected].shard;
    ThreadCtx& owner = state.server->thread(state.server->worker_of_shard(shard));
    if (!owner.task_free_slots(self.id()) && !self.await_task_room(owner, 1)) {
        step_wait_known = true;  // the door Room
        return false;
    }
    state.active_tasks.fetch_add(1, std::memory_order_relaxed);
    state.phase.store(BlockingPhase::Claimed, std::memory_order_release);
    const Task task{state.client, state.op_id, shard, reinterpret_cast<ScatterState*>(&state)};
    if (!owner.post_task_quiet(self.id(), task, self.sig())) std::abort();
    owner.flush_task_notify(self.id(), ring, self.sig());
    return true;
}
void blocking_request_move(BlockingState& state, ThreadCtx& self, Ring& ring,
                           bool last_look = false) {
    state.last_look = last_look;
    // A registry wake may overlap the tail of another owner's registration
    // Task. Count this publisher too, so exactly the final participant owns
    // the MovePending -> MoveRequested notification, including active=0 wakes.
    state.active_tasks.fetch_add(1, std::memory_order_seq_cst);
    state.phase.store(BlockingPhase::MovePending, std::memory_order_seq_cst);
    blocking_task_done(state, self, ring);
}

void blocking_publish_completion(BlockingState& state, ThreadCtx& self, Ring& ring) {
    // Count this publisher as a participant before storing Completed, exactly as
    // blocking_request_move does for MovePending, so the single final fetch_sub in
    // blocking_task_done selects exactly one offerer. The store->load pair this replaces (store
    // Completed, then load active_tasks) races blocking_task_done's fetch_sub/phase-load pair: two
    // offers force-complete a recycled ROB slot with the pop's reply, and no offer leaves the pop
    // unpublished and the client hung. A plain count keeps active_tasks returning to zero, so
    // boundary_liveness.inc:189 and blocking_namespace_quiesced stay correct unchanged.
    state.active_tasks.fetch_add(1, std::memory_order_seq_cst);
    state.phase.store(BlockingPhase::Completed, std::memory_order_seq_cst);
#ifdef TOMO_BLOCKING_COMPLETION_UNIT
    if (blocking_completion_unit_hook) blocking_completion_unit_hook(state, self, ring);
#endif
    blocking_task_done(state, self, ring);
}

// The time of a wait has ended, and nothing was there for it. False: somebody else has hold of it.
bool blocking_expire_parked(BlockingState& state, ThreadCtx& self, Ring& ring) {
    auto phase = BlockingPhase::Parked;
    if (!state.phase.compare_exchange_strong(phase, BlockingPhase::Serving,
                                             std::memory_order_seq_cst))
        return false;
    blocking_time_out(state);
    blocking_publish_completion(state, self, ring);
    return true;
}

void blocking_finish_error(BlockingState& state, ThreadCtx& self, Ring& ring) {
    Op& op = state.client->rob().at(state.op_id);
    reply_wrongtype(op.sink());
    blocking_publish_completion(state, self, ring);
}

void blocking_finish_missing_group(BlockingState& state, ThreadCtx& self, Ring& ring) {
    Op& op = state.client->rob().at(state.op_id);
    stream_xreadgroup_reply_nogroup(op);
    blocking_publish_completion(state, self, ring);
}

void blocking_finish_oom(BlockingState& state, ThreadCtx& self, Ring& ring) {
    Op& op = state.client->rob().at(state.op_id);
    reply_err(op.sink(), "ERR out of memory");
    blocking_publish_completion(state, self, ring);
}

void blocking_fail_registration_oom(BlockingState& state, Op& op, ThreadCtx& self, Ring& ring) {
    BlockingPhase expected = BlockingPhase::Registering;
    if (!state.phase.compare_exchange_strong(expected, BlockingPhase::Completed,
                                             std::memory_order_acq_rel, std::memory_order_acquire))
        return;
    reply_err(op.sink(), "ERR out of memory");
    blocking_publish_completion(state, self, ring);
}

// A database swap renamed the keys of this wait. Whoever runs the command, and so holds its claim,
// stamps it with the same database.
void blocking_follow_swap(BlockingState& state, Op& op) {
    if constexpr (!kSingleDatabase)
        if (op.physical_db != state.keys.front().ns)
            multidb_stamp(*state.server, op, state.logical_db);
}

// A waiting client takes its element in the pass of whoever has made the key ready, or in one of the owner's
// own: later than the push in any case, so a save can have begun since. As every writer it lets the save
// take its picture first. False: that is not done, come back. (A save that has failed takes no more.)
bool blocking_key_free(Shard& shard, const BlockingKey& key) {
    return shard.store().snapshot_prepare_write(key.hash, blocking_key_slice(key)) !=
           FlatStore::SnapshotWriteResult::Pending;
}

// The key at `selected`, which is here, has something for this pop. The first of its keys that is there at this moment
// is the one to take from: the keys of this shard are looked at. The caller has hold of the wait, and if the
// client waits at the other keys as well (`placed`), each of their owners would have asked it for whatever came,
// or owes that look, and says so beforehand. False: it cannot be said from here.
bool blocking_first_of_all(BlockingState& state, Shard& shard, bool placed) {
    if (!state.selected) return true;
    const FlatStore::ReadContextScope callers(shard.store());
    shard.store().atomic_set_read_context(UINT64_MAX, state.client->id());
    for (uint32_t i = 0; i < state.selected; ++i) {
        const BlockingKey& key = state.keys[i];
        const int32_t home =
            std::atomic_ref(const_cast<int32_t&>(key.shard)).load(std::memory_order_relaxed);
        if (home == shard.id()) {
            if (shard.watch_foreign_writer(blocking_key_slice(key), nullptr)) return false;
            if (shard.store().find(key.hash, blocking_key_slice(key)))
                state.selected = i;  // ends the walk
            continue;
        }
#if TOMO_STRICT_BUILD
        // Here the order of the tickets is one that others see. A push that has drawn its ticket and has not
        // asked yet would have to say so before it draws.
        return false;
#endif
        if (!placed || state.server->blocking_signal(home).owes.load(std::memory_order_seq_cst))
            return false;
    }
    return true;
}

bool blocking_run_direct(BlockingState& state, Shard& shard, ThreadCtx& self, Ring& ring) {
    std::optional<LatencyTrackingPart> latency_direct;
    if (__builtin_expect(state.server->latency_tracking(), false))
        latency_direct.emplace(self.id(), &state.client->rob().at(state.op_id));
    BlockingKey& key = state.keys[state.selected];
    const Slice key_slice = blocking_key_slice(key);
    Op& op = state.client->rob().at(state.op_id);
    const FlatStore::ReadContextScope callers(shard.store());
    blocking_follow_swap(state, op);
#if TOMO_STRICT_BUILD
    // A resumed pop can run in its producer's handler or in owner cron. Its
    // commit ranks belong to this blocked command, never to that producer.
    order::ExecutionScope ord_blocking_scope(self.id(), &op);
#endif
    state.server->aof().open_receipts(self.id());  // as every write, before its effect
    // The events of a woken pop are its own: they come behind those of the producer, whose place in the
    // line of the key is taken, and are published with the completion of the pop. That holds inside the
    // producer's command, and for a deferred wake (after EXEC, a cross-owner script, the owner's
    // blocking cycle), which runs without a context. At its first execution the pop has one already
    // (blocking_execute_impl).
    const Op* const producer = shard.notify_carrier();
    const bool own_notify =
        producer ? producer != &op : (op.spec->flags & CmdFlags::NotifySelected) != 0;
    NotifyExecutionScope notify_scope(shard, &op, own_notify, 0, true);
    // A resumed waiter is a different command from the producer's active
    // timing frame. Own its execution slice until completion, excluding sleep.
    const SlowlogArm arm{state.server->slowlog_log_slower_than(),
                         state.server->latency_monitor_threshold()};
    SlowlogTiming timing(
        state.counted.load(std::memory_order_acquire) && arm.armed() ? &op : nullptr,
        state.client->id(), self.id(), arm.armed() ? now_ns() : 0, shard.now_ms(), arm);
    // Redis re-runs processCommand's ACL check before a woken command executes. Check the live
    // permission here, before anything is popped or delivered: a denial leaves the data in place.
    state.acl_checked = true;
    if (acl_recheck_blocking(*state.client, op, self)) {
        blocking_publish_completion(state, self, ring);
        return true;
    }
    if (state.kind == BlockingKind::Xreadgroup) {
        for (const auto& stream : state.keys)
            if (stream.shard == shard.id() &&
                !shard.watch_write_ready(blocking_key_slice(stream))) {
                state.acl_checked = false;
                shard.note_txn_boundary(Shard::TxnServeNote);
                return false;
            }
        for (const auto& stream : state.keys)
            if (stream.shard == shard.id() && !blocking_key_free(shard, stream)) {
                state.acl_checked = false;
                return false;
            }
        for (const auto& stream : state.keys) {
            if (stream.shard != shard.id()) continue;
            const Slice bytes = blocking_key_slice(stream);
            if (!shard.store().atomic_needs_version(stream.hash, bytes)) continue;
            const WorkError prepared = begin_plain_version(*state.server, shard, bytes, stream.hash,
                                                           UINT64_MAX, state.client->id());
            if (prepared != WorkError::None) {
                shard.store().atomic_finish_plain();
                reply_work_error(op, prepared);
                blocking_publish_completion(state, self, ring);
                return true;
            }
        }
        shard.store().atomic_set_read_context(UINT64_MAX, state.client->id());
        const bool executed = stream_xreadgroup_execute(shard, op);
        shard.store().atomic_finish_plain();
        if (!executed) {
            state.acl_checked = false;  // nothing ran; the waiter parks again
            return false;
        }
        AofOwnerContext context{self.id(), &ring, &self.sig(), state.client->id()};
        shard.store().aof().begin_unit();  // this shard's records replay whole
        for (const auto& stream : state.keys)
            if (stream.shard == shard.id())
                (void)shard.store().aof().record_post_image(shard.store(), stream.hash,
                                                            blocking_key_slice(stream), context);
        (void)shard.store().aof().end_unit(&context);
        blocking_publish_completion(state, self, ring);
        return true;
    }
    if (!shard.watch_write_ready(key_slice)) {
        shard.note_txn_boundary(Shard::TxnServeNote);
        state.acl_checked = false;
        return false;
    }
    if (!blocking_key_free(shard, key)) {
        state.acl_checked = false;
        return false;
    }
    bool plain_active = false;
    if (shard.store().atomic_needs_version(key.hash, key_slice)) {
        const uint64_t snapshot = UINT64_MAX;
        const uint64_t cleanup_cutoff = state.server->atomic_snapshot();
        shard.store().atomic_promote_key(key.hash, key_slice, state.server->atomic_read_floor(),
                                         cleanup_cutoff);
        if (shard.store().atomic_needs_version(key.hash, key_slice)) {
            const WorkError prepared = begin_plain_version(*state.server, shard, key_slice,
                                                           key.hash, snapshot, state.client->id());
            if (prepared != WorkError::None) {
                reply_work_error(op, prepared);
                blocking_publish_completion(state, self, ring);
                return true;
            }
            plain_active = true;
        }
    }
    std::vector<std::string> members;
    std::vector<double> scores;
    XshardPopResult result;
    if (blocking_is_list(state.kind)) {
        result = xshard_pop_list(shard, key_slice, key.hash, state.pop_left, state.count, members);
    } else {
        result = xshard_pop_zset(shard, key_slice, key.hash, !state.pop_left, state.count, members,
                                 scores);
    }
    if (plain_active) shard.store().atomic_finish_plain();
    if (result == XshardPopResult::Missing) {
        state.acl_checked = false;  // nothing ran; the waiter parks again
        return false;
    }
    if (result == XshardPopResult::Popped) {
        // The async serve bypasses the producing command's epilogue. Like
        // Redis's successful list/zset pop, it modifies the served key too.
        shard.watch_write_committed(key_slice);
        // Parked completions bypass ExLoop's ordinary command epilogue. Journal
        // the selected physical key before Done, including after a map remap.
        AofOwnerContext context{self.id(), &ring, &self.sig(), state.client->id()};
        (void)shard.store().aof().record_post_image(shard.store(), key.hash, key_slice, context);
    }
    if (result == XshardPopResult::WrongType) {
        reply_wrongtype(op.sink());
    } else if (result == XshardPopResult::Oom) {
        reply_err(op.sink(), "ERR out of memory");
    } else if (state.kind == BlockingKind::Blpop || state.kind == BlockingKind::Brpop) {
        reply_array_header(op.sink(), 2);
        reply_bulk(op.sink(), key_slice);
        reply_bulk(op.sink(), Slice(members[0].data(), static_cast<uint32_t>(members[0].size())));
    } else if (state.kind == BlockingKind::Bzpopmin || state.kind == BlockingKind::Bzpopmax) {
        reply_array_header(op.sink(), 3);
        reply_bulk(op.sink(), key_slice);
        reply_bulk(op.sink(), Slice(members[0].data(), static_cast<uint32_t>(members[0].size())));
        reply_double(op.sink(), scores[0], op.resp3());
    } else {
        reply_array_header(op.sink(), 2);
        reply_bulk(op.sink(), key_slice);
        reply_array_header(op.sink(), members.size());
        for (size_t i = 0; i < members.size(); i++) {
            if (state.kind == BlockingKind::Bzmpop) reply_array_header(op.sink(), 2);
            reply_bulk(op.sink(),
                       Slice(members[i].data(), static_cast<uint32_t>(members[i].size())));
            if (state.kind == BlockingKind::Bzmpop) reply_double(op.sink(), scores[i], op.resp3());
        }
    }
    blocking_publish_completion(state, self, ring);
    return true;
}

// This owner has hold of the pop, and the selected key is its own. A unit that reads or writes the key goes on first,
// as in front of every other write.
bool blocking_may_take(BlockingState& state, Shard& shard) {
    if (blocking_is_stream(state.kind))
        return true;  // XREADGROUP asks for itself (blocking_run_direct)
    return blocking_first_of_all(state, shard, true) &&
           shard.watch_write_ready(blocking_key_slice(state.keys[state.selected]));
}

bool blocking_dispatch_selected(BlockingState& state, Shard& shard, ThreadCtx& self, Ring& ring) {
    if (blocking_is_move(state.kind) || state.kind == BlockingKind::Xread) {
        blocking_request_move(state, self, ring);
        return true;
    }
    if (state.keys[state.selected].shard == shard.id()) {
        if (!blocking_may_take(state, shard)) {
            if (state.unit)
                blocking_request_move(state, self, ring);
            else
                step_wait_known =
                    true;  // the decision of the unit that holds the key: this task comes again
            return state.unit;
        }
        if (blocking_run_direct(state, shard, self, ring)) return true;
        state.phase.store(BlockingPhase::NeedRegister, std::memory_order_release);
        return blocking_post_groups(state, self, ring);
    }
    state.phase.store(BlockingPhase::NeedSelected, std::memory_order_release);
    return blocking_post_selected(state, self, ring);
}

class BlockingRegistry {
public:
#if TOMO_STRICT_BUILD
    // Registry follows its shard through the existing ownership handoff.
    uint64_t strict_m_target = 0;
    bool strict_m_ready(Shard& shard) {
        if (!strict_m_target) return false;
        // MWaiters consumes the earliest target for the entire physical
        // thread. Every registry must renew its own outstanding target,
        // including after another consumer consumed a wake midway through a pass.
        if (shard.server()->strict_m_wait(shard.server()->worker_of_shard(shard.id()),
                                          strict_m_target))
            return false;
        strict_m_target = 0;
        return true;
    }
#endif
    bool has_groups() const { return groups_ != 0; }
    int64_t next_deadline() const {
        auto next = timers_.empty() ? INT64_MAX : timers_.begin()->first;
#if TOMO_STRICT_BUILD
        if (strict_m_target) next = std::min(next, now_realtime_ms() + 1);
#endif
        return next;
    }

    using Queues =
        std::unordered_map<BlockingQueueKey, BlockingQueue, BlockingQueueHash, BlockingQueueEqual>;
    struct MovedQueue {
        int32_t shard = -1;
        Queues::node_type queue;
        BlockingTimers timers;
    };
    std::vector<MovedQueue> moved;

    ~BlockingRegistry() {
        for (auto& [key, queue] : queues_) release_all(queue);
        for (MovedQueue& entry : moved)
            if (entry.queue) release_all(entry.queue.mapped());
        blocking_drop_notes(notes_);
    }

    bool add(Shard& shard, BlockingState& state, uint32_t key_index) {
        BlockingKey& key = state.keys[key_index];
        auto position = queues_.find(BlockingQueueProbe{key.hash, blocking_key_slice(key)});
        try {
            if (position == queues_.end())
                position = queues_.try_emplace(BlockingQueueKey{key.key, key.ns, key.hash}).first;
            BlockingQueue& queue = position->second;
            // A duplicate in the same command keeps its first index and position.
            auto [it, inserted] = queue.members.try_emplace(&state);
            if (!inserted) {
                // The same stream again: whatever is later than the smallest of its positions is for this client.
                BlockingEntry& first = it->second;
                const StreamID& kept = state.keys[first.key_index].cursor;
                if (state.kind == BlockingKind::Xread &&
                    std::tie(key.cursor.ms, key.cursor.seq) < std::tie(kept.ms, kept.seq)) {
                    std::atomic_ref(state.keys[first.key_index].place).store(nullptr, std::memory_order_release);
                    first.key_index = key_index;
                    std::atomic_ref(key.place).store(&first, std::memory_order_release);
                }
                return true;
            }
            BlockingEntry& entry = it->second;
            auto at = queue.lines.end();
            try {
                at = queue.lines.try_emplace(line_name(state)).first;
                if (state.deadline_ms) {
                    entry.timer = timers_.emplace(state.deadline_ms, &entry);
                    entry.armed = true;
                }
            } catch (...) {
                if (at != queue.lines.end() && !at->second.head) queue.lines.erase(at);
                queue.members.erase(it);
                throw;
            }
            BlockingLine& line = at->second;
            entry.state = &state;
            entry.line = &line;
            entry.key_index = key_index;
            std::atomic_ref(key.place).store(&entry, std::memory_order_release);
            if (!line.head) {
                line.queue = &queue;
                line.name = &at->first;
                line.group = state.kind == BlockingKind::Xreadgroup;
                line.each = state.kind == BlockingKind::Xread;
                line.prev = queue.tail;
                if (queue.tail)
                    queue.tail->next = &line;
                else
                    queue.head = &line;
                queue.tail = &line;
            }
            entry.prev = line.tail;
            if (line.tail)
                line.tail->next = &entry;
            else
                line.head = &entry;
            line.tail = &entry;
            if (queue.members.size() == 1) link_queue(shard, *position);
            if (state.unit && shard.watch_unit_writes())
                shard.owe_blocked_clients();  // decided when it is here already
            if (line.group && !queue.groups++) ++groups_;
            publish_counts(shard);
        } catch (const std::bad_alloc&) {
            if (position != queues_.end() && position->second.members.empty())
                queues_.erase(position);
            return false;
        }
        blocking_state_retain(&state);
        if (blocking_is_move(state.kind)) state.holds_place = true;
        shard.blocking_waiter_added();
        state.server->blocking_waiter_added();
        return true;
    }

    // DatabaseMove and DatabasePlace run under the boundary. Move whole
    // queues, including the allocated timer nodes. No timer can still name
    // the old owner, even if the destination cannot insert the queue.
    void take_moved(Shard& shard, const DatabaseMap::Read& map, ThreadCtx& self, Ring& ring) {
        for (auto position = queues_.begin(); position != queues_.end();) {
            const auto current = position++;
            BlockingQueue& queue = current->second;
            const uint8_t old_ns = current->first.ns;
            const uint8_t ns = map[queue.head->head->state->logical_db];
            if (ns == old_ns) continue;
            unlink_queue(queue);
            try {
                moved.emplace_back();
            } catch (const std::bad_alloc&) {
                send_back(shard, queue, timers_, self, ring);
                queues_.erase(current);
                continue;
            }
            MovedQueue& entry = moved.back();
            entry.queue = queues_.extract(current);
            BlockingQueueKey& name = entry.queue.key();
            name.ns = ns;
            name.hash = FlatStore::hash_key(
                Slice(name.key.data(), static_cast<uint32_t>(name.key.size()), ns));
            entry.shard = shard.server()->router().shard_of(name.hash);
            for_each_entry(entry.queue.mapped(), [&](BlockingEntry& waiter) {
                if (waiter.armed) waiter.timer = entry.timers.insert(timers_.extract(waiter.timer));
                BlockingState& state = *waiter.state;
                for (BlockingKey& key : state.keys)
                    if (key.ns == old_ns && key.key == name.key) {
                        key.ns = ns;
                        key.hash = name.hash;
                        std::atomic_ref(key.shard).store(entry.shard, std::memory_order_relaxed);
                    }
                if (state.kind == BlockingKind::Xreadgroup) state.stream_consumer_prepared = false;
                shard.blocking_waiter_removed();
            });
        }
        publish_counts(shard);
    }

    static void place(BlockingRegistry* registry, Shard& shard, MovedQueue& entry, ThreadCtx& self,
                      Ring& ring) {
        auto& queue = entry.queue;
        for (size_t i = queue.mapped().members.size(); i; --i) shard.blocking_waiter_added();
        // Every key of these waits has its new shard (DatabaseMove). The owner of the first one says what
        // that makes of the wait. Nobody serves it before the next step.
        for_each_entry(queue.mapped(), [](BlockingEntry& waiter) {
            if (!waiter.key_index) blocking_keys_moved(*waiter.state);
        });
        try {
            if (registry) {
                auto placed = registry->queues_.insert(std::move(queue));
                if (placed.inserted) {
                    registry->link_queue(shard, *placed.position);
                    registry->timers_.merge(entry.timers);
                    registry->publish_counts(shard);
                    return;
                }
                queue = std::move(placed.node);
            }
        } catch (const std::bad_alloc&) {
        }
        send_back(shard, queue.mapped(), entry.timers, self, ring);
    }

    // OOM fallback inherited from Waiters. Keep the old alias alive through
    // the phase decision, then let the IO register it again.
    static void send_back(Shard& shard, BlockingQueue& queue, BlockingTimers& timers,
                          ThreadCtx& self, Ring& ring) {
        for_each_entry(queue, [&](BlockingEntry& entry) {
            BlockingState& state = *entry.state;
            BlockingPhase expected = BlockingPhase::Parked;
            if (state.phase.compare_exchange_strong(expected, BlockingPhase::RemapRequested,
                                                    std::memory_order_seq_cst)) {
                blocking_register_again(state);
                blocking_notify_sender(*state.server, self, ring, state.client);
            }
            release_entry(shard, entry, timers);
        });
    }

    // Included from blocking.inc. A registry belongs to the shard, including
    // both service positions. No entry address is published to another owner.
    uint32_t timeouts_due(int64_t now, uint32_t cap) const {
        uint32_t n = 0;
        for (auto it = timers_.begin(); n < cap && it != timers_.end() && it->first <= now; ++it)
            ++n;
        return n;
    }

    // THE END OF ITS TIME (docs/design/blocking-commands.md). The answer nil says that nothing was there for the client
    // at a moment after its deadline. In Redis nothing can be there then, because whoever waits is served before the next
    // command. Here his turn can still be to come: behind a client in front of him whose move is on its way, or
    // behind the end of a database swap. So the deadline is judged like a read that comes now:
    //   All his keys are in this shard: its owner looks.
    //   Several owners have them: the command runs once more, over all keys at one instant. What it finds is the answer.
    // If that cannot be said now, the deadline is asked again at the next tick of its clock. The timer stays until the
    // wait has ended, whoever ends it. While a boundary holds the waiters it cannot be said: a swap is answered
    // before they have moved, and until then their keys have the names of the other database. (A boundary that begins
    // during the look waits for this owner.)
    bool expire_one(Shard& shard, int64_t now, ThreadCtx& self, Ring& ring) {
        if (servicing_ || timers_.empty() || timers_.begin()->first > now) return false;
        ServiceScope scope(servicing_);
        BlockingEntry& entry = *timers_.begin()->second;
        BlockingState& state = *entry.state;
        if (state.phase.load(std::memory_order_seq_cst) == BlockingPhase::Parked &&
            !state.server->database_waiters_held()) {
            bool here = true, empty = true;
            const auto look = [&] {
                for (BlockingKey& key : state.keys)
                    if (std::atomic_ref(key.shard).load(std::memory_order_relaxed) != shard.id())
                        here = false;
                    else if (empty)
                        empty = !blocking_finds(shard, state, key);
            };
            look();
            // A transaction can be decided between two of these looks. What it has moved from a later key to an earlier one was
            // seen at neither. The second round finds it: nothing moves twice, because this owner has a part in every move.
            if (empty && here && state.keys.size() > 1) look();
            if (empty && here)
                (void)blocking_expire_parked(state, self, ring);
            else if (empty)
                look_once_more(state, entry.key_index, self, ring);
        }
        if (standing(state, entry.key_index) == Standing::Ended) {
            unlink(shard, entry);
            return true;
        }
        auto timer = timers_.extract(entry.timer);
        timer.key() = now + 1;
        entry.timer = timers_.insert(std::move(timer));
        return true;
    }

    bool pending(Shard& shard) const {
        return cursor_ || woken_ || notes_waiting(shard) || tour_due(shard);
    }

    // One step of the owner's upkeep: one note, or one client that is asked.
    bool visit_one(Shard& shard, ThreadCtx& self, Ring& ring) {
        if (servicing_ || !pending(shard)) return false;
        ServiceScope scope(servicing_);
        // By turns, so that neither keeps the other waiting.
        const bool note = notes_waiting(shard);
        const auto& signal = shard.server()->blocking_signal(shard.id());
        const bool told = note || signal.raised.load(std::memory_order_relaxed) != signal.seen;
        if ((!note || note_was_last_) && !cursor_) begin_turn(shard);
        if (note && !(note_was_last_ && cursor_)) {
            note_was_last_ = true;
            read_note(shard, self, ring);
            return true;
        }
        note_was_last_ = false;
        if (!cursor_) return false;
        claimed_ = false;
        ask_one(shard, self, ring);
        settle(shard);
        // Another worker tells of a key by a note or by the count, and rings. What only this owner has marked follows from
        // something that it did just now, and that can be upkeep: the claims of a unit leave with their memory, on the
        // beat, and then everybody at their keys is looked at once more. If the look finds nothing, it was upkeep, too. If a
        // client can be served, he should have been told of before, and the look counts as work (park_work_unannounced).
        if (!told && !claimed_) ++shard.server()->idle_stats(self.id()).upkeep;
        return true;
    }

    // A command publishing a known key owes the FIFO its result before the
    // next command can consume it (or delete the XADD that woke an XREAD).
    // This is distinct from a dirty notification for an entire shard.
    uint32_t publish(Shard& shard, uint64_t hash, Slice key, int64_t, ThreadCtx& self, Ring& ring) {
        const auto position = queues_.find(BlockingQueueProbe{hash, key});
        if (position == queues_.end()) return 0;
        if (servicing_) {
            shard.owe_blocked_clients();
            wake(position->second);
            return 0;
        }
        ServiceScope scope(servicing_);
        uint32_t work = 0;
        begin_queue_turn(position->second);
        // The last client to leave a line takes the line with it, and the last line its key.
        for (BlockingLine *line = position->second.head, *after; line; line = after) {
            after = line->next;
            for (BlockingEntry *entry = line->head, *next; entry; entry = next) {
                next = entry->next;
                const Answer answer = ask(shard, *entry, false, self, ring);
                if (answer == Answer::Leaves) {
                    unlink(shard, *entry);
                    ++work;
                    continue;
                }
                if (answer == Answer::Owed) passed_over(shard, *line->queue);
                if (!line->each) break;
            }
        }
        settle(shard);
        return work;
    }

    // Something may have come for the clients at this key.
    void wake(Shard& shard, uint64_t hash, Slice key) {
        const auto position = queues_.find(BlockingQueueProbe{hash, key});
        if (position == queues_.end()) return;
        shard.owe_blocked_clients();
        wake(position->second);
    }

    // The other half of owe_blocked_clients(). Nothing is owed if no key has a turn to come, none has anything for a
    // client that was passed over in its last one, and no unit is about to write here.
    void settle(Shard& shard) const {
        auto& owes = shard.server()->blocking_signal(shard.id()).owes;
        if (owes.load(std::memory_order_relaxed) && !passed_over_ && !pending(shard) &&
            !shard.watch_unit_writes())
            owes.store(false, std::memory_order_release);
    }

    // DatabaseServe is a barrier: it owes every renamed FIFO a turn before
    // reopening dispatch. Nothing from the old namespace may stay selected.
    uint32_t sweep(Shard& shard, int64_t now, bool check_values, ThreadCtx& self, Ring& ring) {
        uint32_t work = 0;
        while (expire_one(shard, now, self, ring)) ++work;
        if (check_values && head_ && !servicing_) {
            ServiceScope scope(servicing_);
            begin_tour(shard, true);
            for (; cursor_; ++work) ask_one(shard, self, ring);
        }
        return work;
    }

    void stream_removed(Shard& shard, Slice key, bool wrongtype, ThreadCtx& self, Ring& ring) {
        const auto position = queues_.find(BlockingQueueProbe{FlatStore::hash_key(key), key});
        if (position == queues_.end()) return;
        if (servicing_) {
            wake(position->second);
            return;
        }
        for (BlockingLine *line = position->second.head, *after; line; line = after) {
            after = line->next;
            if (!line->group) continue;
            for (BlockingEntry *entry = line->head, *next; entry; entry = next) {
                next = entry->next;
                BlockingState& state = *entry->state;
                auto phase = state.phase.load(std::memory_order_acquire);
                if (!blocking_phase_live(phase) ||
                    !state.phase.compare_exchange_strong(phase, BlockingPhase::Serving,
                                                         std::memory_order_seq_cst))
                    continue;
                // Fail the old group before another command can install a name twin.
                Op& op = state.client->rob().at(state.op_id);
                state.acl_checked = true;
                if (!acl_recheck_blocking(*state.client, op, self)) {
                    if (wrongtype)
                        reply_wrongtype(op.sink());
                    else
                        stream_xreadgroup_reply_nogroup(op);
                }
                unlink(shard, *entry);
                blocking_publish_completion(state, self, ring);
            }
        }
    }

private:
    struct ServiceScope {
        bool& active;
        bool previous;
        explicit ServiceScope(bool& value) : active(value), previous(value) { active = true; }
        ~ServiceScope() { active = previous; }
    };
    bool servicing_ = false;

    // A parked wait is ended by its own IO (blocking_end_wait). A close or a kill that arrives while
    // the waiter still registers only requests it, and its last registrar honours that. The sweep
    // and the push path (service) honour it too, before anything can claim the waiter.
    static BlockingPhase honour_cancel(BlockingState& state, BlockingPhase phase, ThreadCtx& self,
                                       Ring& ring) {
        if (!state.cancel_requested.load(std::memory_order_seq_cst) || !blocking_phase_live(phase))
            return phase;
        if (blocking_cancel_phase(state, phase)) {
            state.active_tasks.fetch_add(1, std::memory_order_seq_cst);
            blocking_leave(state, self, ring);
        }
        return state.phase.load(std::memory_order_seq_cst);
    }

    // A move or a unit that was woken but is not settled. Its element still lies there, so its entry
    // stays in front and the waiters behind it wait. When it is settled, or parked again, this owner
    // hears of it. (NeedSelected and NeedRegister: a full lane holds up the task that comes next.)
    static bool holds_queue(const BlockingState& state, BlockingPhase phase) {
        switch (phase) {
            case BlockingPhase::Serving:
            case BlockingPhase::NeedSelected:
            case BlockingPhase::Claimed:
            case BlockingPhase::NeedRegister:
            case BlockingPhase::MovePending:
            case BlockingPhase::MoveRequested:
            case BlockingPhase::Transferred:
            case BlockingPhase::MoveReturned: return state.unit || blocking_is_move(state.kind);
            default: return false;
        }
    }

    // A front waiter that was still registering when data arrived is claimed by its finishing
    // owner through this queue's candidate, and takes its element in a task posted here. Until
    // it has, it keeps its place and this owner keeps re-servicing: serving the waiters behind
    // it first would hand them its element (Redis serves the longest-waiting client first).
    static bool claimed_here(const BlockingState& state, BlockingPhase phase, uint32_t key_index) {
        return (phase == BlockingPhase::Claimed || phase == BlockingPhase::NeedSelected) &&
               state.candidate.load(std::memory_order_acquire) == key_index;
    }

    // The connection's IO runs the command for the last time (blocking_resume_move). As every claim, this one gives way to a
    // boundary. While the clients are paused nothing runs, and nobody gives anybody anything: the time ends all the same.
    static void look_once_more(BlockingState& state, uint32_t key_index, ThreadCtx& self,
                               Ring& ring) {
        BlockingPhase expected = BlockingPhase::Parked;
        if (state.server->database_waiters_held() ||
            !state.phase.compare_exchange_strong(expected, BlockingPhase::Serving,
                                                 std::memory_order_seq_cst))
            return;
        fence_beside_rmw();
        if (state.server->database_waiters_held()) {
            blocking_unclaim(state, self, ring);
        } else if (blocking_paused(*state.server, state.client->rob().at(state.op_id))) {
            blocking_time_out(state);
            blocking_publish_completion(state, self, ring);
        } else {
            state.selected = key_index;
            blocking_request_move(state, self, ring, true);
        }
    }

    static void release_all(BlockingQueue& queue) {
        for (auto& [state, entry] : queue.members) blocking_state_release(state);
    }
    // `fn` may release the entry it is given.
    template <class Fn>
    static void for_each_entry(BlockingQueue& queue, Fn&& fn) {
        for (BlockingLine* line = queue.head; line; line = line->next)
            for (BlockingEntry *entry = line->head, *next; entry; entry = next) {
                next = entry->next;
                fn(*entry);
            }
    }
    // What the client waits for: `l`ist, `z`set, `r`ead, or the group.
    static std::string line_name(const BlockingState& state) {
        if (state.kind == BlockingKind::Xread) return "r";
        if (state.kind == BlockingKind::Xreadgroup) return "g" + state.stream_group;
        return blocking_is_list(state.kind) ? "l" : "z";
    }

    // Stable addresses in the unordered maps survive rehash. Only these
    // links determine order. The cursor never holds a map iterator.
    void link_queue(Shard& shard, Queues::value_type& node) {
        auto& queue = node.second;
        if (!head_) map_epoch_ = DatabaseMap::Read(shard.server()->databases()).epoch();
        queue.name = &node.first;
        queue.prev = nullptr;
        queue.next = head_;
        if (head_) head_->prev = &queue;
        head_ = &queue;
        groups_ += queue.groups != 0;
    }
    void unlink_queue(BlockingQueue& queue) {
        if (cursor_ && cursor_->line->queue == &queue) begin_queue(tour_ ? queue.next : nullptr);
        begin_queue_turn(queue);
        if (queue.prev)
            queue.prev->next = queue.next;
        else
            head_ = queue.next;
        if (queue.next) queue.next->prev = queue.prev;
        groups_ -= queue.groups != 0;
    }
    void wake(BlockingQueue& queue) {
        if (std::exchange(queue.woken, true)) return;
        queue.woken_prev = woken_last_;
        queue.woken_next = nullptr;
        if (woken_last_)
            woken_last_->woken_next = &queue;
        else
            woken_ = &queue;
        woken_last_ = &queue;
    }
    // Everybody at this key is looked at now, in its order: what was owed until now is settled, or owed anew.
    void begin_queue_turn(BlockingQueue& queue) {
        if (queue.woken) take_woken(queue);
        if (std::exchange(queue.passed_over, false)) --passed_over_;
    }
    // The key has something, but the client that is first there could not take it, and so nobody behind it was asked.
    void passed_over(Shard& shard, BlockingQueue& queue) {
        shard.owe_blocked_clients();
        if (!std::exchange(queue.passed_over, true)) ++passed_over_;
    }
    void take_woken(BlockingQueue& queue) {
        if (queue.woken_prev)
            queue.woken_prev->woken_next = queue.woken_next;
        else
            woken_ = queue.woken_next;
        if (queue.woken_next)
            queue.woken_next->woken_prev = queue.woken_prev;
        else
            woken_last_ = queue.woken_prev;
        queue.woken = false;
    }
    void publish_counts(Shard& shard) const {
        auto& counts = shard.server()->blocking_signal(shard.id());
        counts.keys.store(queues_.size(), std::memory_order_relaxed);
        counts.on_nokey.store(groups_, std::memory_order_relaxed);
    }
    static void release_entry(Shard& shard, BlockingEntry& entry, BlockingTimers& timers) {
        BlockingState* state = entry.state;
        if (entry.armed) timers.erase(entry.timer);
        if (blocking_is_move(state->kind)) state->holds_place = false;
        std::atomic_ref(state->keys[entry.key_index].place)
            .store(nullptr, std::memory_order_release);
        entry.line->queue->members.erase(state);
        shard.blocking_waiter_removed();
        state->server->blocking_waiter_removed();
        blocking_state_release(state);
    }
    // The last client to leave a line takes the line with it, and the last line its key.
    void unlink(Shard& shard, BlockingEntry& entry) {
        BlockingLine& line = *entry.line;
        BlockingQueue& queue = *line.queue;
        if (cursor_ == &entry)
            advance();
        else if (last_ == &entry)
            last_ = entry.prev;
        if (entry.prev)
            entry.prev->next = entry.next;
        else
            line.head = entry.next;
        if (entry.next)
            entry.next->prev = entry.prev;
        else
            line.tail = entry.prev;
        if (line.group && !--queue.groups) {
            --groups_;
            publish_counts(shard);
        }
        release_entry(shard, entry, timers_);
        if (line.head) return;
        if (line.prev)
            line.prev->next = line.next;
        else
            queue.head = line.next;
        if (line.next)
            line.next->prev = line.prev;
        else
            queue.tail = line.prev;
        queue.lines.erase(queue.lines.find(*line.name));
        if (queue.head) return;
        unlink_queue(queue);
        queues_.erase(queues_.find(*queue.name));
        publish_counts(shard);
    }

    // Notes: the waits that changed, by name (blocking_note). Not while a database swap renames keys.
    bool notes_waiting(Shard& shard) const {
        auto& server = *shard.server();
        if (!notes_ && !server.blocking_signal(shard.id()).notes.load(std::memory_order_seq_cst))
            return false;
        return kSingleDatabase || !server.database_boundary_active();
    }
    void read_note(Shard& shard, ThreadCtx& self, Ring& ring) {
        auto& server = *shard.server();
        if (!notes_)
            notes_ = server.blocking_signal(shard.id())
                         .notes.exchange(nullptr, std::memory_order_seq_cst);
        BlockingKey& key = *notes_;
        BlockingState& state = *key.wait;
        notes_ = key.next_note;
        // From here on the key can be noted again. What changed before is seen below.
        std::atomic_ref(key.noted).exchange(false, std::memory_order_acq_rel);
        if (std::atomic_ref(key.shard).load(std::memory_order_relaxed) != shard.id()) {
            blocking_note(server, state, key, self, &ring);  // the name has moved
        } else if (BlockingEntry* entry =
                       std::atomic_ref(key.place).load(std::memory_order_relaxed)) {
            // Whoever stood behind an ended wait may have waited for it alone, and a wait that goes on
            // may have been passed over. Behind anyone else nothing has changed.
            BlockingQueue& queue = *entry->line->queue;
            const bool first = entry->line->head == entry, alone = queue.members.size() == 1;
            const bool ended = standing(state, entry->key_index) == Standing::Ended;
            if (ended) unlink(shard, *entry);
            if (ended ? first && !alone : true) wake(queue);
        }
        shard.blocking_waiter_removed();
        server.blocking_waiter_removed();
        blocking_state_release(&state);
    }

    // Turns. A key that was woken gets one by name. A signal that names no key (a transaction, a
    // flush, a shard that changed hands) owes every key one: the tour.
    bool tour_due(Shard& shard) const {
        if (shard.blocking_dirty_pending()) return true;
        if constexpr (kSingleDatabase) return false;
        // DEBUG RELOAD may replace the map without a SWAPDB queue transfer.
        const auto& server = *shard.server();
        return !server.database_boundary_active() &&
               DatabaseMap::Read(server.databases()).epoch() != map_epoch_;
    }
    void begin_turn(Shard& shard) {
        if (tour_due(shard)) {
            (void)shard.take_blocking_dirty();
            begin_tour(shard, false);
        } else if (woken_) {
            tour_ = whole_ = false;
            begin_queue(woken_);
        }
    }
    // `whole`: also when the map of databases is another one than at the last tour, every client
    // is looked at, because each may have to be registered under another name.
    void begin_tour(Shard& shard, bool whole) {
        const uint32_t epoch = DatabaseMap::Read(shard.server()->databases()).epoch();
        whole_ = whole || epoch != map_epoch_;
        map_epoch_ = epoch;
        while (woken_) take_woken(*woken_);  // the tour comes to every key
        tour_ = true;
        begin_queue(head_);
    }
    void begin_queue(BlockingQueue* queue) {
        if (queue) begin_queue_turn(*queue);
        begin_line(queue ? queue->head : nullptr);
    }
    // A turn at a line ends with the client that was last when it began, even if a hot key keeps
    // gaining clients. Those have the next wake.
    void begin_line(BlockingLine* line) {
        cursor_ = line ? line->head : nullptr;
        last_ = line ? line->tail : nullptr;
        closed_ = false;
    }
    void next_line(BlockingLine& line) {
        if (line.next)
            begin_line(line.next);
        else
            begin_queue(tour_ ? line.queue->next : nullptr);
    }
    void advance() {
        if (cursor_ == last_)
            next_line(*cursor_->line);
        else
            cursor_ = cursor_->next;
    }
    void ask_one(Shard& shard, ThreadCtx& self, Ring& ring) {
        BlockingEntry& entry = *cursor_;
        const Answer answer = ask(shard, entry, closed_, self, ring);
        if (answer == Answer::Owed) passed_over(shard, *entry.line->queue);
        if (answer == Answer::Leaves) {
            unlink(shard, entry);
        } else if (entry.line->each || whole_) {
            closed_ |= !entry.line->each;
            advance();
        } else {
            next_line(*entry.line);
        }
    }

    // Where a wait stands, seen from one of its places.
    enum class Standing {
        Waits,  // parked or registering
        Held,   // somebody is about to serve it, and its place holds back those behind it
        Ended,  // nothing comes here any more
    };
    static Standing standing(const BlockingState& state, uint32_t key_index) {
        const BlockingPhase phase = state.phase.load(std::memory_order_acquire);
        if (blocking_phase_live(phase)) return Standing::Waits;
        // A foreign owner can still return Serving unused. Keep the
        // other aliases, including their timers, until the claim settles.
        return holds_queue(state, phase) || phase == BlockingPhase::Serving ||
                       claimed_here(state, phase, key_index)
                   ? Standing::Held
                   : Standing::Ended;
    }

    // Owed: it stays although there may be something for it, or for those behind it. Somebody has promised
    // another turn: whoever holds it, or the mark made here.
    enum class Answer { Stays, Owed, Leaves };
    // Serves the client if there is something for it. `closed`: somebody in front of it stays, so it
    // is only asked whether it is still there.
    Answer ask(Shard& shard, BlockingEntry& entry, bool closed, ThreadCtx& self, Ring& ring) {
#if TOMO_STRICT_BUILD
        order::ExecutionScope waiters(self.id(), nullptr);
#endif
        BlockingState& state = *entry.state;
        BlockingQueue& queue = *entry.line->queue;
        BlockingPhase phase = state.phase.load(std::memory_order_acquire);
        if (phase == BlockingPhase::Parked && blocking_request_remap(state, self, ring))
            phase = BlockingPhase::RemapRequested;
        phase = honour_cancel(state, phase, self, ring);
        if (!blocking_phase_live(phase)) {
            if (holds_queue(state, phase)) {
                // Its IO gives it back with Parked and then looks whether it is owed a turn.
                state.owed.store(true, std::memory_order_seq_cst);
                if (state.phase.load(std::memory_order_seq_cst) == BlockingPhase::Parked)
                    wake(queue);
                return Answer::Owed;
            }
            if (standing(state, entry.key_index) == Standing::Ended) return Answer::Leaves;
            wake(queue);
            return Answer::Owed;
        }
        if (closed) return Answer::Stays;
        if (phase == BlockingPhase::Parked && state.server->database_waiters_held()) {
            shard.set_blocking_dirty();
            return Answer::Owed;
        }
        BlockingKey& key = state.keys[entry.key_index];
        const BlockingProbe probe = blocking_probe_key(shard, state, key);
        const bool group_error =
            state.kind == BlockingKind::Xreadgroup &&
            (probe == BlockingProbe::MissingGroup || probe == BlockingProbe::WrongType);
        // (A key of another type wakes nobody, but it is there: a pop that is woken elsewhere has to look at it first.)
        if (probe != BlockingProbe::Ready && !group_error)
            return state.unit && probe == BlockingProbe::WrongType ? Answer::Owed : Answer::Stays;
        if (phase == BlockingPhase::Registering) {
            blocking_atomic_min(state.candidate, entry.key_index);
            // The last registrar takes the candidate, or a fresh turn sees
            // its new phase. No follower can take this element in between.
            wake(queue);
            return Answer::Owed;
        }
        // The owner already has the registration. Claim only a parked phase and
        // recheck the boundary before any effect or transfer to the connection.
        if (!blocking_is_move(state.kind) && state.kind != BlockingKind::Xread &&
            !shard.watch_write_ready(blocking_key_slice(key))) {
            shard.note_txn_boundary(Shard::TxnServeNote);
            wake(queue);
            return Answer::Owed;
        }
        BlockingPhase expected = BlockingPhase::Parked;
        if (!state.phase.compare_exchange_strong(expected, BlockingPhase::Serving,
                                                 std::memory_order_seq_cst)) {
            wake(queue);
            return Answer::Owed;
        }
        claimed_ = true;
        fence_beside_rmw();
        if (state.server->database_waiters_held()) {
            blocking_unclaim(state, self, ring);
            shard.set_blocking_dirty();
            return Answer::Owed;
        }
        state.selected = entry.key_index;
        const bool pops = !blocking_is_move(state.kind) && !blocking_is_stream(state.kind);
        const bool here = pops && blocking_may_take(state, shard);
        if (blocking_is_move(state.kind) || (state.unit && !here)) {
            // A move, or a unit, keeps its place until it takes its element or gives up.
            blocking_request_move(state, self, ring);
            return Answer::Owed;
        }
        if (pops && !here) {
            blocking_unclaim(state, self, ring);  // one of its keys here is about to change
            wake(queue);
            return Answer::Owed;
        }
        if (state.kind == BlockingKind::Xread) {
            if (__builtin_expect(state.server->climon_armed() & Server::kClimonTracking, false))
                tracking_observe_wake(shard, state.client->rob().at(state.op_id));
            blocking_request_move(state, self, ring);
            return Answer::Leaves;
        }
        if (!blocking_run_direct(state, shard, self, ring)) {
            blocking_unclaim(state, self, ring);
            wake(queue);
            return Answer::Owed;
        }
        return Answer::Leaves;
    }

    Queues queues_;
    BlockingTimers timers_;
    BlockingQueue* head_ = nullptr;   // all keys with waiting clients
    BlockingQueue* woken_ = nullptr;  // those that have a turn, the longest woken first
    bool claimed_ = false;            // the last client that was asked had something to take
    BlockingQueue* woken_last_ = nullptr;
    BlockingKey* notes_ = nullptr;     // taken from the shard's list, not read yet
    BlockingEntry* cursor_ = nullptr;  // the client to ask next
    BlockingEntry* last_ = nullptr;    // and the last one of its line in this turn
    bool tour_ = false;                // after this key comes the next one
    bool whole_ = false;               // everybody is looked at, also behind a client that stays
    bool closed_ = false;              // somebody in front of the cursor stays
    uint32_t passed_over_ =
        0;  // keys that have something for clients who were not asked (BlockingQueue::passed_over)
    bool note_was_last_ = false;
    uint32_t map_epoch_ = 0;
    uint64_t groups_ = 0;
};

// Registry destruction runs only after all executor and IO threads have joined. Gauge values are no
// longer observable then; release the context refs without pretending an owner is still publishing.
void blocking_registry_destroy(BlockingRegistry* registry) { delete registry; }

BlockingRegistry* blocking_registry_get(Shard& shard, bool create) {
    void*& slot = shard.blocking_registry_slot();
    if (!slot && create) slot = new (std::nothrow) BlockingRegistry;
    return static_cast<BlockingRegistry*>(slot);
}

bool blocking_finish_probe(BlockingState& state, Shard& shard, ThreadCtx& self, Ring& ring) {
    if (BlockingPhase phase = BlockingPhase::Probe;
        state.cancel_requested.load(std::memory_order_acquire) &&
        blocking_cancel_phase(state, phase))
        return true;
    uint32_t selected = UINT32_MAX;
    bool wrong_type = false, missing_group = false, oom = false;
    bool picked = blocking_pick(state, selected, wrong_type, missing_group, oom);
    if (picked &&
        state
            .unit) {  // only the owner of the first key has looked, and the client waits nowhere yet
        state.selected = selected;
        picked = blocking_first_of_all(state, shard, false);
        selected = state.selected;
    }
    if (picked) {
        BlockingPhase expected = BlockingPhase::Probe;
        const BlockingPhase desired = (wrong_type || missing_group || oom)
                                          ? BlockingPhase::Completed
                                          : BlockingPhase::Claimed;
        if (!state.phase.compare_exchange_strong(expected, desired, std::memory_order_acq_rel,
                                                 std::memory_order_acquire))
            return true;
        if (wrong_type) {
            blocking_finish_error(state, self, ring);
            return true;
        }
        if (missing_group) {
            blocking_finish_missing_group(state, self, ring);
            return true;
        }
        if (oom) {
            blocking_finish_oom(state, self, ring);
            return true;
        }
        state.selected = selected;
        return blocking_dispatch_selected(state, shard, self, ring);
    }
    BlockingPhase expected = BlockingPhase::Probe;
    if (!state.phase.compare_exchange_strong(expected, BlockingPhase::NeedRegister,
                                             std::memory_order_acq_rel, std::memory_order_acquire))
        return true;
    return blocking_post_groups(state, self, ring);
}

bool blocking_finish_registration(BlockingState& state, Shard& shard, ThreadCtx& self, Ring& ring) {
    if (BlockingPhase phase = BlockingPhase::Registering;
        state.cancel_requested.load(std::memory_order_acquire) &&
        blocking_cancel_phase(state, phase))
        return true;
    uint32_t selected = UINT32_MAX;
    bool wrong_type = false, missing_group = false, oom = false;
    const bool picked = blocking_pick(state, selected, wrong_type, missing_group, oom);
    const uint32_t signaled = state.candidate.load(std::memory_order_acquire);
    if (state.unit)
        selected = std::min(selected, signaled);
    else if (!picked && signaled != UINT32_MAX)
        selected = signaled;
    if (wrong_type) {
        BlockingPhase expected = BlockingPhase::Registering;
        if (state.phase.compare_exchange_strong(expected, BlockingPhase::Completed,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire))
            blocking_finish_error(state, self, ring);
        return true;
    }
    if (missing_group) {
        BlockingPhase expected = BlockingPhase::Registering;
        if (state.phase.compare_exchange_strong(expected, BlockingPhase::Completed,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire))
            blocking_finish_missing_group(state, self, ring);
        return true;
    }
    if (oom) {
        BlockingPhase expected = BlockingPhase::Registering;
        if (state.phase.compare_exchange_strong(expected, BlockingPhase::Completed,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire))
            blocking_finish_oom(state, self, ring);
        return true;
    }
    if (selected != UINT32_MAX) {
        BlockingPhase expected = BlockingPhase::Registering;
        if (!state.phase.compare_exchange_strong(expected, BlockingPhase::Claimed,
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_acquire))
            return true;
        state.selected = selected;
        return blocking_dispatch_selected(state, shard, self, ring);
    }
    BlockingPhase expected = BlockingPhase::Registering;
    if (state.unit)
        state.holds_place = true;  // every owner has found its keys empty and put the client there
    if (!state.phase.compare_exchange_strong(expected, BlockingPhase::Parked,
                                             std::memory_order_seq_cst))  // see blocking_leave
        return true;
    blocking_count_parked(state);
    blocking_owed_turn(state, self, ring);
    return true;
}

}  // namespace

BlockingState::~BlockingState() { notify_discard_batch(notify.exchange(nullptr)); }

void blocking_key_counts(const Server& server, uint64_t& keys, uint64_t& on_nokey) {
    keys = on_nokey = 0;
    for (uint32_t sid = 0; sid < server.nshards(); ++sid) {
        const auto& counts = server.blocking_signal(sid);
        keys += counts.keys.load(std::memory_order_relaxed);
        on_nokey += counts.on_nokey.load(std::memory_order_relaxed);
    }
}

#if TOMO_STRICT_BUILD
namespace {
void blocking_strict_m_defer(Shard& shard, Server& server, uint64_t cut) {
    if (server.atomic_commit_drawn() <= cut) return;
    if (auto* registry = blocking_registry_get(shard, false)) {
        const auto target = cut + 1;
        if (!registry->strict_m_target || target < registry->strict_m_target)
            registry->strict_m_target = target;
        // A visible version can arrive solely through M, without a second key
        // mutation. Retain a registry reprobe and use the ordinary M doorbell.
        if (!server.strict_m_wait(server.worker_of_shard(shard.id()), target))
            shard.set_blocking_dirty();
    }
}
}
#endif

void blocking_notes_left(BlockingKey* notes) { blocking_drop_notes(notes); }

Shard::~Shard() { blocking_registry_destroy(static_cast<BlockingRegistry*>(blocking_registry_)); }

void blocking_bind_executor(Server* server, ThreadCtx* self, Ring* ring) {
    (void)server;
    blocking_tls_self = self;
    blocking_tls_ring = ring;
}

const ThreadCtx* blocking_bound_executor() { return blocking_tls_self; }

BlockingPrepare blocking_prepare(Server& server, Client& client, Op& op, uint64_t op_id,
                                 BlockingDispatch& dispatch) {
    auto* state = new (std::nothrow) BlockingState;
    if (!state) {
        reply_err(op.sink(), "ERR out of memory");
        return BlockingPrepare::Error;
    }
    state->server = &server;
    state->client = &client;
#if TOMO_STRICT_BUILD
    // A dirty probe can lose the phase to a simultaneous close.
    state->connection_id = client.id();
#endif
    state->op_id = op_id;
    state->logical_db = op.db;
    if (!blocking_classify(op, state->kind)) {
        delete state;
        reply_err(op.sink(), "ERR internal blocking routing error");
        return BlockingPrepare::Error;
    }
    uint32_t first_key = 0, key_count = 0, timeout_arg = 0;
    if (!blocking_validate(op, *state, first_key, key_count, timeout_arg)) {
        (void)timeout_arg;
        delete state;
        return BlockingPrepare::Error;
    }
    try {
        state->keys.reserve(key_count);
        for (uint32_t i = 0; i < key_count; i++) {
            const Slice key = op.arg(first_key + i);
            const uint64_t hash = FlatStore::hash_key(key);
            const int32_t shard = server.router().shard_of(hash);
            BlockingKey blocking_key;
            blocking_key.ns = key.ns;
            blocking_key.key.assign(key.p, key.n);
            blocking_key.hash = hash;
            blocking_key.shard = shard;
            if (state->kind == BlockingKind::Xread) {
                if (!stream_parse_xread_id(op.arg(state->xread_first_id + i), blocking_key.cursor,
                                           blocking_key.cursor_latest)) {
                    delete state;
                    reply_err(op.sink(),
                              "ERR Invalid stream ID specified as stream command argument");
                    return BlockingPrepare::Error;
                }
                blocking_key.cursor_resolved = !blocking_key.cursor_latest;
            }
            state->keys.push_back(std::move(blocking_key));
            BlockingGroup* group = blocking_group_for(*state, shard);
            if (!group) {
                state->groups.push_back(BlockingGroup{shard, {}});
                group = &state->groups.back();
            }
            group->keys.push_back(i);
        }
    } catch (const std::bad_alloc&) {
        delete state;
        reply_err(op.sink(), "ERR out of memory");
        return BlockingPrepare::Error;
    }
    // The registration can outlive any number of notify generations. A
    // deferred direct pop has no IO reselection step. Give it the observing
    // variant and let the owner consult its current mask at the actual pop.
    // A command that already observes keeps its spec: it can be a tracking receipt.
    if (!(op.spec->flags & CmdFlags::NotifySelected)) {
        op.spec = command_notify_variant(op.spec);
        if (client.is_tls()) op.spec = command_tls_variant(op.spec);
    }
    state->unit.store(blocking_needs_unit(*state), std::memory_order_relaxed);
    dispatch.state = state;
    dispatch.nshards = static_cast<uint32_t>(state->groups.size());
    if (state->unit) {
        // A pop begins where the last one of this connection got its element. The first key: its owner looks alone
        // (it is that of the first group). A later one: with claims, so that nobody has to put the client down
        // and take it away again. It had to wait: all owners put it down at once, and look.
        const auto from =
            blocking_is_stream(state->kind) ? Client::PopFrom::Later : client.pop_from();
        if (from == Client::PopFrom::First) dispatch.nshards = 1;
        if (from == Client::PopFrom::Later) dispatch.nshards = 0;
    }
#if TOMO_STRICT_BUILD
    // `$` over several streams is one instant: one read settles it before the client is put down anywhere
    // (strict_blocking_read_dispatch). Put down again, it knows from where it reads.
    if (state->kind == BlockingKind::Xread && state->keys.size() > 1 && !op.blocking_state())
        for (const BlockingKey& key : state->keys)
            if (!key.cursor_resolved) dispatch.nshards = 0;
#endif
    return BlockingPrepare::Ready;
}

int32_t blocking_dispatch_shard(const BlockingDispatch& dispatch, uint32_t index) {
    return dispatch.state && index < dispatch.state->groups.size()
               ? dispatch.state->groups[index].shard
               : -1;
}

void blocking_destroy_unpublished(BlockingState* state) { blocking_state_release(state); }

// Both IO walks reach this seam after taking the live ACL decision. Only the
// registered slot may cross its own barrier. No claim is taken on refusal.
bool blocking_move_eligible(Op& op) {
    auto* block = op.blocking_state();
    if (!block || block->phase.load(std::memory_order_acquire) != BlockingPhase::MoveRequested ||
        block->cancel_requested.load(std::memory_order_acquire))
        return false;
    auto& client = *block->client;
    auto& server = *block->server;
    if (!client.blocking_phase_matches(block->op_id, op) || server.txn_retry_held() ||
        server.shutting_down().load(std::memory_order_acquire))
        return false;
    // A boundary waits for every command from before it. A command that was woken before it is one
    // of those: its IO still owes the report, so it goes on. Only a later one waits for the end.
    if (server.database_boundary_active() &&
        !server.boundary_stage_owed(client.ifid_thread(), BoundaryStage::DatabaseIoDrain))
        return false;
    return !blocking_paused(server, op);
}

void blocking_start(BlockingState* state, uint32_t tasks) {
    state->pending.store(tasks, std::memory_order_relaxed);
    state->active_tasks.store(tasks, std::memory_order_relaxed);
    // Without a task of its own it goes the way of a move whose element is there (blocking_resume_move).
    state->phase.store(!tasks                       ? BlockingPhase::MoveRequested
                       : !state->unit || tasks == 1 ? BlockingPhase::Probe
                                                    : BlockingPhase::Registering,
                       std::memory_order_release);
}

// The scatter that looks for an XREAD has found nothing. It puts the client down at this stream. A second visit
// finds it there and changes nothing.
bool blocking_register_here(Shard& shard, BlockingState& state, uint32_t key_index) {
    BlockingRegistry* registry = blocking_registry_get(shard, true);
    if (!registry || !registry->add(shard, state, key_index)) return false;
    // The cut of the look is older than this visit. Whatever comes from here on finds the client registered;
    // what has come since the cut is found here (the Dekker pair of blocking_wake_published).
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (blocking_probe_key(shard, state, state.keys[key_index]) != BlockingProbe::Empty)
        state.owed.store(true, std::memory_order_seq_cst);
    return true;
}
bool blocking_registered(const BlockingState& state) { return state.holds_place; }
void blocking_note_registered(BlockingState& state) { state.holds_place = true; }

// Where an XREAD over several streams reads this one from. `$` is the end that the stream has at the first look,
// which is one instant for all of them. `object` is the stream as that look sees it.
bool blocking_unit_cursor(BlockingState* state, uint32_t key_index, const KvObj* object,
                          StreamID& cursor) {
    BlockingKey& key = state->keys[key_index];
    if (key.cursor_latest && !key.cursor_resolved) {
        if (!object)
            key.cursor = {};
        else if (static_cast<Type>(object->type) != Type::Stream)
            return true;  // the caller says so
        else if (!stream_resolve_xread_id(object, key.cursor))
            return false;
        key.cursor_resolved = true;
    }
    cursor = key.cursor;
    return true;
}
#if TOMO_STRICT_BUILD
// The same for strict order, whose read can fail its check: every attempt settles `$` (or `+`) again, and the
// client waits from where the last one has found it.
bool blocking_settle_cursor(BlockingState& state, uint32_t key_index, const KvObj* object,
                            StreamID& cursor) {
    if (!object)
        cursor = {};
    else if (static_cast<Type>(object->type) == Type::Stream &&
             !stream_resolve_xread_id(object, cursor))
        return false;
    state.keys[key_index].cursor = cursor;
    state.keys[key_index].cursor_resolved = true;
    return true;
}
#endif
bool blocking_is_unit(const BlockingState* state) { return state && state->unit; }
bool blocking_last_look(const BlockingState* state) { return state && state->last_look; }
// The owner of the key asks for a unit that has found something there.
bool blocking_for_another(BlockingState* state, uint32_t key_index) {
    if (!blocking_last_look(state)) return false;
    const BlockingEntry* const entry =
        std::atomic_ref(state->keys[key_index].place).load(std::memory_order_acquire);
    if (!entry || !entry->prev) return false;
    state->not_its_turn.store(true, std::memory_order_relaxed);
    return true;
}
bool blocking_not_its_turn(const BlockingState* state) {
    return state && state->not_its_turn.load(std::memory_order_relaxed);
}
const Client* blocking_asker(const BlockingState* state) { return state ? state->client : nullptr; }

bool blocking_execute(Server&, ThreadCtx& self, Ring& ring, const Task& task, Shard& shard,
                      Op& op) {
    const bool notify = (op.spec->flags & CmdFlags::NotifySelected) != 0;
    NotifyExecutionScope notify_scope(shard, op, notify);
    BlockingState& state = *op.blocking_state();
    std::optional<LatencyTrackingPart> latency_part;
    if (__builtin_expect(state.server->latency_tracking(), false))
        latency_part.emplace(self.id(), &op);
    BlockingPhase phase = state.phase.load(std::memory_order_acquire);
    if (state.cancel_requested.load(std::memory_order_acquire))
        (void)blocking_cancel_phase(state, phase);
    // Keep each namespace's existing GCC branch weighting outside this cold
    // path; the body audit pairs these hints with the TU's inlining budget.
    const bool hold = blocking_debug_xread_hold(state, phase);
    if (kSingleDatabase ? hold : __builtin_expect(hold, false)) return false;
    if (phase == BlockingPhase::Cancelled) {
        blocking_task_done(state, self, ring);
        return true;
    }
    if (phase == BlockingPhase::NeedRegister) {
        if (!blocking_post_groups(state, self, ring)) return false;
        blocking_task_done(state, self, ring);
        return true;
    }
    if (phase == BlockingPhase::NeedSelected) {
        if (!blocking_post_selected(state, self, ring)) return false;
        blocking_task_done(state, self, ring);
        return true;
    }
    if (phase == BlockingPhase::Claimed) {
        bool complete = true;
        if (blocking_is_move(state.kind) || state.kind == BlockingKind::Xread) {
            blocking_request_move(state, self, ring);
        } else if (!blocking_may_take(state, shard)) {
            if (!state.unit) {
                step_wait_known = true;  // the decision of the unit that holds the key
                return false;
            }
            blocking_request_move(state, self, ring);
        } else if (!blocking_run_direct(state, shard, self, ring)) {
            state.phase.store(BlockingPhase::NeedRegister, std::memory_order_release);
            complete = blocking_post_groups(state, self, ring);
        }
        if (!complete) return false;
        blocking_task_done(state, self, ring);
        return true;
    }

    BlockingGroup* group = blocking_group_for(state, task.shard);
    if (!group) std::abort();
    if (phase == BlockingPhase::Probe) {
        for (uint32_t index : group->keys)
            state.keys[index].probe = blocking_probe_key(shard, state, state.keys[index]);
        if (state.pending.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
            !blocking_finish_probe(state, shard, self, ring))
            return false;
        blocking_task_done(state, self, ring);
        return true;
    }
    if (phase == BlockingPhase::Registering) {
        BlockingRegistry* registry = blocking_registry_get(shard, true);
        if (!registry) {
            blocking_fail_registration_oom(state, op, self, ring);
            blocking_task_done(state, self, ring);
            return true;
        }
        bool added_any = false;
        for (uint32_t index : group->keys) {
            if (state.phase.load(std::memory_order_acquire) != BlockingPhase::Registering) break;
            BlockingKey& key = state.keys[index];
            key.probe = blocking_probe_key(shard, state, key);
            if (key.probe == BlockingProbe::Empty) {
                if (const uint32_t us =
                        __builtin_expect(state.server->take_debug_blocking_register_defer(), 0))
                    Server::debug_stall_us(us);  // widen the probe/add window (control)
                if (!registry->add(shard, state, index)) {
                    blocking_fail_registration_oom(state, op, self, ring);
                    blocking_task_done(state, self, ring);
                    return true;
                }
                added_any = true;
            }
        }
        // Add-then-fence-then-reprobe. registry->add() made this waiter visible to the
        // waiter count with a seq_cst RMW; the fence orders that store before the reprobe's load
        // of the key. A cross-thread committer that publishes data and then reads the count is the
        // other Dekker half (blocking_publish_fence before every cross-owner count read): either
        // it observes this waiter and marks the shard dirty, or this reprobe observes its data.
        // Without this, a BLPOP..0 whose registration raced the commit parks on present data.
        if (added_any &&
            state.phase.load(std::memory_order_acquire) == BlockingPhase::Registering) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            for (uint32_t index : group->keys) {
                BlockingKey& key = state.keys[index];
                if (key.probe == BlockingProbe::Empty)
                    key.probe = blocking_probe_key(shard, state, key);
            }
        }
        if (state.phase.load(std::memory_order_acquire) == BlockingPhase::Registering &&
            state.pending.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
            !blocking_finish_registration(state, shard, self, ring))
            return false;
        const bool hold_tail =
            blocking_debug_xread_hold(state, state.phase.load(std::memory_order_acquire));
        if (kSingleDatabase ? hold_tail : __builtin_expect(hold_tail, false)) return false;
        blocking_task_done(state, self, ring);
        return true;
    }
    blocking_task_done(state, self, ring);
    return true;
}

BlockingSnapshotPrepare blocking_snapshot_prepare(const Task& task, Shard& shard, Op& op) {
    BlockingState& state = *op.blocking_state();
    BlockingGroup* group = blocking_group_for(state, task.shard);
    if (!group) return BlockingSnapshotPrepare::Error;
    for (uint32_t index : group->keys) {
        const BlockingKey& key = state.keys[index];
        const FlatStore::SnapshotWriteResult result =
            shard.store().snapshot_prepare_write(key.hash, blocking_key_slice(key));
        if (result == FlatStore::SnapshotWriteResult::Pending)
            return BlockingSnapshotPrepare::Pending;
        if (result == FlatStore::SnapshotWriteResult::Error) return BlockingSnapshotPrepare::Error;
    }
    return BlockingSnapshotPrepare::Ready;
}

void blocking_publish_key(Shard& shard, uint64_t hash, const char* key, uint32_t key_len,
                          uint8_t ns) {
    if (!shard.has_blocking_waiters() || !blocking_tls_self || !blocking_tls_ring) return;
    if (&shard == shard.server()->handoff_frozen(blocking_tls_self->id())) {
        shard.set_blocking_dirty();
        return;
    }
    if (blocking_tls_defer_plain) {
        // A script/EXEC or an unpublished plain version must retain readiness
        // without letting another command consume its intermediate state.
        shard.set_blocking_dirty();
        try {
            blocking_tls_deferred_ready.push_back(
                BlockingDeferredReady{&shard, hash, std::string(key, key_len), ns});
        } catch (const std::bad_alloc&) {
            // The dirty flag still guarantees service, in hash-table order.
        }
        return;
    }
    BlockingRegistry* registry = blocking_registry_get(shard, false);
    if (!registry) return;
    const int64_t now = shard.now_ms();
    registry->publish(shard, hash, Slice(key, key_len, ns), now, *blocking_tls_self,
                      *blocking_tls_ring);
}

void blocking_key_created(const void* store, Slice key) {
    if (!blocking_tls_self) return;
    // Signal readiness; serving here would observe a partially applied command.
    // Private staging stores are absent; their commit signals the real shards.
    for (Shard* shard : blocking_tls_self->shards())
        if (&shard->store() == store && shard->has_blocking_waiters()) {
            if (auto* registry = blocking_registry_get(*shard, false))
                registry->wake(*shard, FlatStore::hash_key(key), key);
            return;
        }
}

// The claim of a unit has left the line of this key (no name: of the whole shard), and the clients that wait there get
// a turn. Until now the claim has promised them one (BlockingRegistry::settle), or it has kept the first of them waiting.
void blocking_claim_over(Shard& shard, const TxnKeyName& key) {
    BlockingRegistry* registry = key.empty() ? nullptr : blocking_registry_get(shard, false);
    if (registry)
        registry->wake(shard, key.hash(), key.slice());
    else
        shard.set_blocking_dirty();
}

void blocking_stream_removed(const void* store, Slice key, const KvObj* replacement) {
    if (!blocking_tls_self || !blocking_tls_ring) return;
    for (Shard* shard : blocking_tls_self->shards()) {
        if (&shard->store() != store || !shard->has_blocking_waiters()) continue;
        // Scripts/EXEC publish only their final state. Replacing a stream
        // directly with another stream also re-probes the new group's name,
        // as Redis does for RENAME; a reheader retains the same group.
        if (blocking_tls_defer_plain ||
            (replacement && static_cast<Type>(replacement->type) == Type::Stream)) {
            shard->set_blocking_dirty();
        } else if (auto* registry = blocking_registry_get(*shard, false)) {
            registry->stream_removed(*shard, key, replacement != nullptr, *blocking_tls_self,
                                     *blocking_tls_ring);
        }
        return;
    }
}

void blocking_publish_list_op(Shard& shard, Op& op) {
    blocking_publish_key(shard, op.hash, op.key().p, op.key().n, op.key().ns);
}

void blocking_publish_zset_op(Shard& shard, Op& op) {
    blocking_publish_key(shard, op.hash, op.key().p, op.key().n, op.key().ns);
}

void blocking_publish_deleted(Shard& shard, Op& op) {
    if (!shard.has_blocking_waiters()) return;
    for (uint32_t i = 1; i < op.argc(); i++) {
        const Slice key = op.arg(i);
        blocking_publish_key(shard, i == 1 ? op.hash : FlatStore::hash_key(key), key.p, key.n,
                             key.ns);
    }
}

bool blocking_defer_plain_publication(bool defer) {
    const bool previous = blocking_tls_defer_plain;
    blocking_tls_defer_plain = defer;
    return previous;
}

// Serve the deferred ready keys in signal order. A shard that moved to
// another owner meanwhile is skipped; its dirty flag makes the new owner sweep it.
uint32_t blocking_serve_deferred_ready(ThreadCtx& self, Ring& ring) {
    if (blocking_tls_deferred_ready.empty() || blocking_tls_defer_plain) return 0;
    std::vector<BlockingDeferredReady> ready;
    ready.swap(blocking_tls_deferred_ready);
    uint32_t work = 0;
    for (const BlockingDeferredReady& item : ready) {
        Shard& shard = *item.shard;
        if (!shard.has_blocking_waiters() ||
            shard.server()->worker_of_shard(shard.id()) != self.id())
            continue;
        // About to be given away: the mark stays, and whoever owns the shard next sweeps it.
        if (&shard == shard.server()->handoff_frozen(self.id())) continue;
        if (BlockingRegistry* registry = blocking_registry_get(shard, false))
            work += registry->publish(
                shard, item.hash,
                Slice(item.key.data(), static_cast<uint32_t>(item.key.size()), item.ns),
                shard.now_ms(), self, ring);
    }
    return work;
}

void blocking_script_publication_finished(bool previous) {
    blocking_tls_defer_plain = previous;
    if (previous || !blocking_tls_self) return;
    if (blocking_tls_ring)
        (void)blocking_serve_deferred_ready(*blocking_tls_self, *blocking_tls_ring);
}

// A decided deletion can still be awaiting its dirty turn. A local or
// scattered replacement (especially the destination of RENAME) must let
// the old group's waiters see the deletion before recreating the name.
// Use the same physical keys and shard filtering as MVCC admission.
void blocking_before_replacement(const Task& task, Shard& shard, Op& op) {
    auto* registry = blocking_registry_get(shard, false);
    if (!registry || !registry->has_groups() || blocking_tls_defer_plain) return;
    for_each_task_key(task, op, shard.id(), [&](uint64_t hash, Slice key) {
        blocking_publish_key(shard, hash, key.p, key.n, key.ns);
    });
}

void blocking_plain_mutation_published(Shard& shard, Op& op) {
    if (!shard.has_blocking_waiters()) return;
    // A preceding atomic decision is visible before its coordinator posts the
    // owner's dirty notification. The executor calls here before preparing the
    // next plain view: probe that decided state even in this notification gap,
    // so CREATE cannot replace a deleted group before its old waiter fails.
    // This hook is confined to the existing MVCC/foreign-write slow path.
    if (blocking_tls_defer_plain || !blocking_tls_self || !blocking_tls_ring ||
        &shard == shard.server()->handoff_frozen(blocking_tls_self->id()))
        return;
    (void)blocking_serve_deferred_ready(*blocking_tls_self, *blocking_tls_ring);
    auto publish = [&](uint64_t hash, Slice key) {
        blocking_publish_key(shard, hash, key.p, key.n, key.ns);
    };
    if (op.local_xshard())
        for_each_touched_key(op, publish);
    else if (op.argc() > 1)
        publish(op.hash, op_routed_key(op));
}

void blocking_cleanup_published(Shard& shard) {
    if (!shard.has_blocking_waiters() || blocking_tls_defer_plain || !blocking_tls_self ||
        !blocking_tls_ring)
        return;
    // Ordered, named publications precede the next mutation. Untargeted
    // foreign signals remain level-ready for the owner's dirty cursor.
    (void)blocking_serve_deferred_ready(*blocking_tls_self, *blocking_tls_ring);
}

// Included from blocking.inc. A registry belongs to the shard, including
// both service positions. No entry address is published to another owner.
BlockingFront blocking_owner_front(ThreadCtx& self, int64_t now, uint32_t cap) {
    BlockingFront due;
    for (auto* shard : self.shards()) {
        if (!shard->has_blocking_waiters()) continue;
        auto* registry = blocking_registry_get(*shard, false);
        if (!registry) continue;
        // Pure timeout has no store effect. The giver still owns the
        // registry until surrender removes the shard from its own vector.
        due.timeouts += registry->timeouts_due(now, cap - due.timeouts);
        if (shard == shard->server()->handoff_frozen(self.id())) continue;
#if TOMO_STRICT_BUILD
        if (registry->strict_m_ready(*shard)) shard->set_blocking_dirty();
#endif
        if (registry->pending(*shard))
            due.dirty += std::min<uint64_t>(cap - due.dirty, shard->blocking_waiters());
        else
            registry->settle(*shard);
    }
    return due;
}

bool blocking_owner_step(ThreadCtx& self, Ring& ring, int64_t now, bool timeout, uint32_t& next) {
    auto& shards = self.shards();
    for (size_t i = 0; i < shards.size(); ++i) {
        if (next >= shards.size()) next = 0;
        auto& shard = *shards[next++];
        if (!shard.has_blocking_waiters()) continue;
        auto* registry = blocking_registry_get(shard, false);
        if (!registry) continue;
        if (timeout ? registry->expire_one(shard, now, self, ring)
                    : &shard != shard.server()->handoff_frozen(self.id()) &&
                          registry->visit_one(shard, self, ring))
            return true;
    }
    return false;
}

// The pre-park recheck includes a partly visited FIFO, even after the owner
// consumed the original dirty signal. A fresh producer never clears it.
bool blocking_owner_dirty_pending(ThreadCtx& self) {
    for (auto* shard : self.shards()) {
        if (!shard->has_blocking_waiters() || shard == shard->server()->handoff_frozen(self.id()))
            continue;
        auto* registry = blocking_registry_get(*shard, false);
        if (registry && registry->pending(*shard)) return true;
    }
    return false;
}

int64_t blocking_owner_deadline(ThreadCtx& self, int64_t deadline) {
    for (auto* shard : self.shards())
        if (shard->has_blocking_waiters())
            if (auto* registry = blocking_registry_get(*shard, false))
                deadline = std::min(deadline, registry->next_deadline());
    return deadline;
}
void blocking_atomic_published(Server& server, ThreadCtx& self, Ring& ring, ScatterState& state) {
    if (!(state.atomic_apply || state.atomic_write) ||  // a pop makes nothing that others wait for
        state.epoch.load(std::memory_order_acquire) == 0 ||
        state.aborted.load(std::memory_order_acquire))
        return;
    // blocking_wake_published has ordered the commit's data before the counts read here.
    for (uint32_t i = 0; i < state.nsub; i++) {
        Shard& shard = server.shard(state.groups[i].shard);
        if (shard.has_blocking_waiters()) blocking_post_ready(server, self, &ring, shard);
    }
}

void blocking_scatter_mutation_published(const Task& task, Shard& shard, Op& op) {
    if (!task.scatter || !shard.has_blocking_waiters()) return;
    ScatterState& state = *task.scatter;
    (void)op;
    if (!state.atomic_group) blocking_cleanup_published(shard);
}

[[gnu::noinline, gnu::cold]] bool blocking_scatter_repark(Server& server, ThreadCtx& self,
                                                          Ring& ring, ScatterState& state) {
    BlockingState* block = state.blocking_origin;
    if (!block) return false;
    if (state.final_reply != (block->unit ? FinalReply::NullArray : FinalReply::Nil)) return false;
    // Every scatter task has finished, and an atomic attempt has decided its
    // read dependencies. Keep the ROB slot and Blocking barrier: no nil reply
    // may retire a timeout-zero move that lost its source before resumption.
    server.atomic_apply_close(self.id(), state.apply_open);
    expiry_instant_close(state);
    read_cut_done(server, state, state.owner_io);
    if (!block->unit)
        for (const BlockingKey& key : block->keys)
            blocking_post_ready(server, self, &ring, server.shard(key.shard));
    // What waits at all its keys goes on there. Everything else is registered again.
    // The phase store hands the block to the connection's IO, which can free it at once.
    Client* client = block->client;
    const bool again = !block->holds_place;
    if (again) {
        // A pop that found something while it was being put down stands at some of its keys. Those places go
        // first. No owner takes one away as long as the command runs.
        blocking_state_retain(block);
        for (BlockingKey& key : block->keys)
            key.leaves = std::atomic_ref(key.place).load(std::memory_order_acquire) != nullptr;
    }
    block->phase.store(again ? BlockingPhase::RemapRequested : BlockingPhase::MoveReturned,
                       std::memory_order_release);
    if (again) {
        // Each owner is told by name: somebody who stays can stand in front of it there, and a tour asks only
        // the first.
        blocking_register_again(*block);
        for (BlockingKey& key : block->keys)
            if (key.leaves) blocking_note(server, *block, key, self, &ring);
    }
#ifdef TOMO_BLOCKING_UAF_UNIT
    if (blocking_uaf_after_repark_hook) blocking_uaf_after_repark_hook();
#endif
    blocking_notify_sender(server, self, ring, client);
    if (again) blocking_state_release(block);
    return true;
}

// The connection's IO. The places of a settled wait are dead weight, and a move's holds others back:
// their owners take them out.
void blocking_release_queues(Server& server, Client& client, BlockingState& state) {
    ThreadCtx& io = server.thread(client.ifid_thread());
    for (BlockingKey& key : state.keys) blocking_note(server, state, key, io, io.ring());
}

void blocking_swap_step(Server& server, ThreadCtx& self, Ring& ring, BoundaryStage stage) {
    if (stage == BoundaryStage::DatabaseMove) {
        const DatabaseMap::Read map(server.databases());
        for (Shard* shard : self.shards())  // every shard gets a registry: any can receive a queue
            if (BlockingRegistry* registry = blocking_registry_get(*shard, true))
                registry->take_moved(*shard, map, self, ring);
        return;
    }
    if (stage == BoundaryStage::DatabasePlace) {
        for (uint32_t source = 0; source < server.nshards(); ++source) {
            BlockingRegistry* from =
                blocking_registry_get(server.shard(static_cast<int32_t>(source)), false);
            if (!from) continue;
            for (BlockingRegistry::MovedQueue& entry : from->moved) {
                if (server.worker_of_shard(entry.shard) != self.id()) continue;
                Shard& shard = server.shard(entry.shard);
                BlockingRegistry::place(blocking_registry_get(shard, false), shard, entry, self,
                                        ring);
            }
        }
        // The swap or the load is a producer for every key at once, and says so before anybody is served
        // (DatabaseServe): the owner of a later key must not take the keys of the others for empty. The mark
        // holds until this owner has asked everyone. A note alone would be settled by its next pass.
        for (Shard* shard : self.shards())
            if (shard->has_blocking_waiters()) shard->set_blocking_dirty();
        return;
    }
    for (Shard* shard : self.shards()) {
        BlockingRegistry* registry = blocking_registry_get(*shard, false);
        if (!registry) continue;
        std::vector<BlockingRegistry::MovedQueue>().swap(registry->moved);
        (void)shard->take_blocking_dirty();
        (void)registry->sweep(*shard, shard->now_ms(), true, self, ring);
    }
}

#if TOMO_STRICT_BUILD
bool strict_blocking_read_dispatch(Server&, ThreadCtx&, Ring&, Client&, Op&, uint64_t,
                                   BlockingState&, ScatterArenaPool&);
#endif
bool blocking_resume_owed(const Client& client) {
    for (uint64_t id = client.rob().flush_id(), end = client.rob().dispatch_id(); id != end; id++) {
        const Op& op = client.rob().at(id);
        const ScatterState* scatter = op.scatter_state();
        const BlockingState* block = scatter ? scatter->blocking_origin : op.blocking_state();
        if (!block) continue;
        const BlockingPhase phase = block->phase.load(std::memory_order_acquire);
        if (phase == BlockingPhase::MoveRequested || phase == BlockingPhase::MoveReturned ||
            phase == BlockingPhase::RemapRequested)
            return true;
    }
    return false;
}

bool blocking_resume_move(Server& server, ThreadCtx& self, Ring& ring, Client& client,
                          ScatterArenaPool& pool) {
    if (!client.blocked()) return false;
    for (uint64_t id = client.rob().flush_id(), end = client.rob().dispatch_id(); id != end; id++) {
        Op& op = client.rob().at(id);
        ScatterState* scatter = op.scatter_state();
        BlockingState* block = scatter ? scatter->blocking_origin : op.blocking_state();
        if (!block) continue;
        const BlockingPhase phase = block->phase.load(std::memory_order_acquire);
        const bool reparked =
            phase == BlockingPhase::RemapRequested || phase == BlockingPhase::MoveReturned;
        if (scatter) {
            if (!reparked) continue;
            scatter->blocking_origin = nullptr;
            if (scatter->atomic_group) {
                free_state_contents(*scatter);
                if (scatter->snapshot_registered)
                    pool.unregister_snapshot(server, scatter, self.id());
                client.atomic_group_finished();
            }
            op.detach_scatter_state();
            op.attach_blocking_state(block);
            xshard_destroy(scatter, pool, self.id());
            op.clear_reply();
        }
        // This IO owns the phase until it parks or dispatches the command again. What ends here is
        // settled here: no owner has a part in it, and its reply is in the op.
        const auto finish = [&] {
            block->phase.store(BlockingPhase::Finished, std::memory_order_release);
            op.state.store(OpState::Done, std::memory_order_release);
            return true;
        };
        if ((reparked || phase == BlockingPhase::MoveRequested) &&
            (client.closing() || block->cancel_requested.load(std::memory_order_acquire))) {
            if (blocking_end_wait(*block, self, ring)) return true;
            continue;
        }
        if (phase == BlockingPhase::MoveReturned) {
            // The wait goes on at the place in the queue that it never left.
            if (block->unit) blocking_count_parked(*block);
            // Read before anybody can take hold of the client again and ask for the next run.
            const bool over = block->last_look && !blocking_not_its_turn(block);
            block->phase.store(BlockingPhase::Parked, std::memory_order_seq_cst);
            if (over) (void)blocking_expire_parked(*block, self, ring);
            if (block->unit)
                blocking_owed_turn(*block, self, ring);
            else
                blocking_release_queues(server, client, *block);
            return true;
        }
        if (phase == BlockingPhase::RemapRequested &&
            block->active_tasks.load(std::memory_order_acquire) == 0 && block->holders() == 1) {
            if (server.database_boundary_active()) return false;
            if (block->last_look && !blocking_not_its_turn(block)) {
                blocking_time_out(*block);
                return finish();
            }
            if (server.resume_paused(self.id()) || !pass_attempt_move()) return false;
            auto admission = Server::DispatchPass(server, self.id());
            const auto epoch = DispatchEpoch::capture(server, client, self.id());
            // Every old owner has dropped its alias. Rebuild routes on the owning IO,
            // retaining the original deadline and resolved XREAD cursors (including '$').
            if constexpr (!kSingleDatabase) multidb_stamp(server, op, block->logical_db);
            if (block->unit)
                client.set_pop_from(Client::PopFrom::Nowhere);  // it has looked: now it waits
            BlockingDispatch remap;
            if (blocking_prepare(server, client, op, id, remap) == BlockingPrepare::Error)
                return finish();
            BlockingOwners routes;
            uint32_t needed[kMaxThreads] = {};
            pass_fanout(remap.nshards);
            const std::span<const BlockingGroup> posts(remap.state->groups.data(), remap.nshards);
            for (const BlockingGroup& group : posts) {
                const auto owner = server.worker_of_shard(group.shard);
                routes[group.shard] = owner;
                ++needed[owner];
            }
            for (uint32_t owner = 0; owner < server.nthreads(); ++owner) {
                if (needed[owner] && self.fresh_task_slots(server.thread(owner)) < needed[owner]) {
                    self.task_line().refused.assign(needed, server.nthreads());
                    blocking_destroy_unpublished(remap.state);
                    return false;
                }
            }
            if (!admission.current() || server.database_boundary_active() ||
                epoch != DispatchEpoch::capture(server, client, self.id()) ||
                block->cancel_requested.load(std::memory_order_acquire)) {
                blocking_destroy_unpublished(remap.state);
                return false;
            }
            remap.state->deadline_ms = block->deadline_ms;
            for (size_t i = 0; i < block->keys.size(); ++i) {
                remap.state->keys[i].cursor = block->keys[i].cursor;
                remap.state->keys[i].cursor_resolved = block->keys[i].cursor_resolved;
            }
            remap.state->counted.store(block->counted.exchange(false));
            op.detach_blocking_state();
            op.attach_blocking_state(remap.state);
            blocking_start(remap.state, remap.nshards);
            blocking_state_release(block);
            for (const BlockingGroup& group : posts) {
                ThreadCtx& owner = server.thread(routes[group.shard]);
                const Task task{&client, id, group.shard,
                                reinterpret_cast<ScatterState*>(remap.state)};
                if (!owner.post_task_quiet(self.id(), task, self.sig())) std::abort();
            }
            for (uint32_t owner = 0; owner < server.nthreads(); ++owner)
                if (needed[owner])
                    server.thread(owner).flush_task_notify(self.id(), ring, self.sig());
            return true;
        }
        if (phase == BlockingPhase::MovePending) {
            if (block->kind == BlockingKind::Xread &&
                debug_xread_hold.load(std::memory_order_relaxed) == 2)
                debug_xread_stage.store(3, std::memory_order_release);
            continue;
        }
        if (phase != BlockingPhase::MoveRequested ||
            block->active_tasks.load(std::memory_order_acquire) != 0)
            continue;
        // A drain or a seal first seen after this acquire cannot commit before this IO's
        // next tail. Test before the strict XREAD fork and any ACL side effect.
        if (server.resume_paused(self.id()) || !pass_attempt_move()) return false;
        auto admission = Server::DispatchPass(server, self.id());
        blocking_follow_swap(*block, op);
        const auto epoch = DispatchEpoch::capture(server, client, self.id());
        // The pause has come after the timer has asked: nothing runs, and the time ends all the same (look_once_more).
        if (block->last_look && blocking_paused(server, op)) {
            blocking_time_out(*block);
            return finish();
        }
        // The live ACL check precedes the resumed move/read exactly as on the direct path: a
        // denial completes here, on the owning IO, before any owner moves or delivers anything.
        // At the end of the time it is no answer to a command that runs: nothing was there for this client.
        block->not_its_turn.store(false, std::memory_order_relaxed);
        block->acl_checked = true;
        if (acl_recheck_blocking(client, op, self, !block->last_look)) {
            if (block->last_look) blocking_time_out(*block);
            return finish();
        }
#if TOMO_STRICT_BUILD
        if (block->kind == BlockingKind::Xread) {
            if (!blocking_move_eligible(op)) return false;  // as every other command that is woken (xshard_prepare)
            // A single captured stream already constitutes an entire read
            // at M. Recollecting it would let a following XADD widen the
            // answer or XDEL erase it. Multiple streams need a common cut.
            if (block->keys.size() == 1 && !block->keys.front().wake_payload.empty()) {
                const auto& key = block->keys.front();
                if (op.resp3())
                    reply_map_header(op.sink(), 1, true);
                else
                    reply_array_header(op.sink(), 1);
                if (!stream_reply_xread_payload(op, blocking_key_slice(key), key.wake_payload))
                    reply_err(op.sink(), "ERR corrupt stream encoding");
                return finish();
            }
            return strict_blocking_read_dispatch(server, self, ring, client, op, id, *block, pool);
        }
#endif
        ScatterDispatch dispatch;
        const ScatterPrepare prepared = TOMO_TEST_BEFORE(
            blocking, xshard_prepare(server, op, pool, self.id(), client.id(), dispatch));
        if (prepared == ScatterPrepare::Backpressure) {
            // A resumed BLMOVE/BRPOPLPUSH that the window or a barrier refused leaves this frame
            // unconsumed. As in script_window_resume, the barrier's release then ends the sleep.
            // The pre-park sweep recomputes credit_wait.
            if (!server.atomic_can_admit(self.id(), dispatch.force_admission)) {
                self.atomic_admission_state().credit_wait = true;
                self.task_line().move_credit = true;
            }
            return false;
        }
        if (prepared == ScatterPrepare::Error) return finish();
        if (prepared != ScatterPrepare::Ready) {
            reply_err(op.sink(), "ERR internal blocking move routing error");
            return finish();
        }
        BlockingOwners routes;
        pass_fanout(dispatch.nshards);
        uint32_t needed[kMaxThreads] = {};
        uint32_t participants[kMaxThreads];
        uint32_t nparticipants = 0;
        for (uint32_t i = 0; i < dispatch.nshards; i++) {
            const int32_t sid = xshard_dispatch_shard(dispatch, i);
            const uint32_t owner = server.worker_of_shard(sid);
            routes[sid] = owner;
            if (needed[owner]++ == 0) participants[nparticipants++] = owner;
        }
        for (uint32_t i = 0; i < nparticipants; i++) {
            const uint32_t owner = participants[i];
            if (self.fresh_task_slots(server.thread(owner)) < needed[owner]) {
                self.task_line().refused.assign(needed, server.nthreads());
                xshard_abandon_unpublished(dispatch.state, pool, self.id());
                return false;
            }
        }
        if (TOMO_TEST_BLOCKED(blocking_commit,
                              !admission.current() || !blocking_move_eligible(op) ||
                                  epoch != DispatchEpoch::capture(server, client, self.id()) ||
                                  !server.apply_open_allowed())) {
            xshard_abandon_unpublished(dispatch.state, pool, self.id());
            return false;
        }
        dispatch.state->blocking_origin = block;
        block->phase.store(BlockingPhase::Transferred, std::memory_order_release);
        op.detach_blocking_state();
        op.attach_scatter_state(dispatch.state);
        if (dispatch.atomic_write) client.atomic_group_started();
        for (uint32_t i = 0; i < dispatch.nshards; i++) {
            const int32_t sid = xshard_dispatch_shard(dispatch, i);
            ThreadCtx& owner = server.thread(routes[sid]);
            const Task task{&client, id, sid, dispatch.state};
            if (!owner.post_task_quiet(self.id(), task, self.sig())) std::abort();
        }
        for (uint32_t i = 0; i < nparticipants; i++)
            server.thread(participants[i]).flush_task_notify(self.id(), ring, self.sig());
        return true;
    }
    return false;
}
// A close or a kill. True: a parked wait ended here and its op is ready to retire.
bool blocking_cancel_client(Server& server, ThreadCtx& self, Ring& ring, Client& client) {
    bool ended = false;
    if (!client.blocked()) return false;
    for (uint64_t id = client.rob().flush_id(), end = client.rob().dispatch_id(); id != end; id++) {
        BlockingState* state = client.rob().at(id).blocking_state();
        if (!state) continue;  // a transferred move completes through the ordinary scatter path
        // First the request, then the phase: a registrar that parks the waiter meanwhile sees the
        // request (blocking_leave). Whoever works on the wait now honours it, or completes it.
        state->cancel_requested.store(true, std::memory_order_seq_cst);
        if (!blocking_end_wait(*state, self, ring)) continue;
        blocking_release_queues(server, client, *state);
        ended = true;
    }
    return ended;
}

bool blocking_unblock_client(Server& server, ThreadCtx& self, Ring& ring, Client& client,
                             bool error_flavor) {
    if (!client.blocked()) return false;
    for (uint64_t id = client.rob().flush_id(), end = client.rob().dispatch_id(); id != end; id++) {
        BlockingState* state = client.rob().at(id).blocking_state();
        if (!state || !blocking_end_wait(*state, self, ring)) continue;
        // This IO also retires the op, so the shape of the reply is still in time.
        state->unblock_reply.store(error_flavor ? 2 : 1, std::memory_order_relaxed);
        blocking_release_queues(server, client, *state);
        return true;
    }
    return false;
}

void blocking_retire(Server& server, Client& client, Op& op, ThreadCtx& thread) {
    BlockingState* state = op.blocking_state();
    if (!state) return;
    // One predicted-false relaxed load on an already-cold path. A command that completed with
    // real data keeps its reply; only the byte-less cancel shape is filled in here.
    const uint8_t unblock = state->unblock_reply.load(std::memory_order_acquire);
    // replied(), not a raw byte test: a coded reply IS a reply, and reading it as "no reply"
    // would append the UNBLOCKED/timeout error behind it and put two replies on the wire.
    if (__builtin_expect(unblock != 0, false) && !op.replied()) {
        if (unblock == 2)
            reply_err(op.sink(), "UNBLOCKED client unblocked via CLIENT UNBLOCK");
        else
            blocking_reply_timeout(op, state->kind);
    }
    // A command that ran was checked by its executor immediately before running; keep that
    // reply. A deadline, an UNBLOCK and a close executed nothing and never will, so there is
    // nothing to deny (Redis answers them without a check). Probe errors keep this check.
    if (!state->acl_checked) acl_recheck_blocking(client, op, thread);
    if (state->holders() > 1) blocking_release_queues(server, client, *state);
    client.saw(server.atomic_commit_drawn());  // it was served from the newest state
    client.set_blocked(false);
    // RELEASE ONLY WHAT THIS COMMAND ACQUIRED.
    //
    // This used to be an unconditional set_scatter_barrier(false), which released whatever owner
    // happened to be holding the connection's parse barrier -- and the barrier has six owners
    // (see BarrierOwner in net/conn.h). It was correct only by an invariant enforced in another
    // translation unit: io_loop.h:1391 refuses to even PREPARE a blocking command while
    // rob.in_flight() != 0, and the barrier this dispatch then takes stops the parse pass, so a
    // blocking op is provably ALONE in its ROB and no second owner can exist here. Nothing near
    // this line said so, and a relaxed guard or a seventh owner would have made it a live
    // ordering defect of exactly the class t-storeorder fixed.
    //
    // Note the alternative -- clear only at ROB quiescence -- cannot be spelled here: Rob::drain
    // hands each op to this callback while flush_ is still at that op and stores the advanced
    // cursor once per BATCH, so rob().quiesced() is false inside every retire callback, always.
    if (!client.barrier_release(BarrierOwner::Blocking)) server.note_barrier_release_held();
    const bool waited = state->counted.exchange(false, std::memory_order_acq_rel);
    if (waited) server.blocking_client_unparked();
    if (state->unit) {  // where the next pop of this connection begins (blocking_prepare)
        const bool found = state->selected < state->keys.size();
        client.set_pop_from(waited || !found ? Client::PopFrom::Nowhere
                            : state->keys[state->selected].shard == state->keys[0].shard
                                ? Client::PopFrom::First
                                : Client::PopFrom::Later);
    }
    op.detach_blocking_state();
    blocking_state_release(state);
}

void blocking_scatter_retire(Server& server, Client& client, ScatterState& state) {
    BlockingState* block = state.blocking_origin;
    if (!block) return;
    // The move is settled. Its entry gives up its place, and its successor may try the same element
    // (a refused destination leaves the source unchanged).
    block->phase.store(BlockingPhase::Finished, std::memory_order_seq_cst);
    if (block->holders() > 1) blocking_release_queues(server, client, *block);
    // blocking_resume_move_impl checked the live ACL immediately before this scatter executed.
    client.set_blocked(false);
    // The OTHER exit of the same parked lifetime: blocking_resume_move() converted this op from a
    // blocking state to a move scatter IN PLACE, reusing the ROB slot and inheriting the Blocking
    // claim rather than taking a Scatter one. So the release is Blocking here too -- one acquire
    // at dispatch, one release through whichever of the two retire paths runs.
    if (!client.barrier_release(BarrierOwner::Blocking)) server.note_barrier_release_held();
    if (block->counted.exchange(false, std::memory_order_acq_rel)) {
        server.blocking_client_unparked();
        if (block->unit) client.set_pop_from(Client::PopFrom::Nowhere);  // it had to wait
    }
    state.blocking_origin = nullptr;
    blocking_state_release(block);
}

bool blocking_stream_bounds(const BlockingState* state, uint32_t key_index, StreamID& cursor,
                            StreamID& upper, bool& bounded) {
    if (!state || state->kind != BlockingKind::Xread || key_index >= state->keys.size() ||
        !state->keys[key_index].cursor_resolved)
        return false;
    cursor = state->keys[key_index].cursor;
    upper = state->keys[key_index].wake_upper;
    bounded = state->keys[key_index].wake_bounded;
    return true;
}

const std::vector<uint8_t>* blocking_stream_captured_payload(const BlockingState* state,
                                                             uint32_t key_index) {
    if (!state || state->kind != BlockingKind::Xread || key_index >= state->keys.size() ||
        state->keys[key_index].wake_payload.empty())
        return nullptr;
    return &state->keys[key_index].wake_payload;
}

bool blocking_namespace_quiesced(const Op& op) {
    const auto* block = op.blocking_state();
    if (!block || block->active_tasks.load(std::memory_order_acquire)) return false;
    const auto phase = block->phase.load(std::memory_order_acquire);
    return phase == BlockingPhase::Parked || phase == BlockingPhase::RemapRequested ||
           phase == BlockingPhase::Finished;
}

// The command waits in registries only: no owner runs a fragment of it. Its queue entries and
// ready marks live in the shards and move with them. To become an operation again it needs its
// own IO, and that IO asks Server::resume_paused first. A claim (Serving) is not such a wait: it
// ends in a reply, in a request to the IO or back in Parked, and each of them rings the IO.
bool blocking_registry_only(const Op& op) {
    // A move that lost its element before it ran. All its tasks have finished.
    if (const auto* scatter = op.scatter_state(); scatter && scatter->blocking_origin) {
        const auto phase = scatter->blocking_origin->phase.load(std::memory_order_acquire);
        return phase == BlockingPhase::RemapRequested || phase == BlockingPhase::MoveReturned;
    }
    const auto* block = op.blocking_state();
    if (!block || block->active_tasks.load(std::memory_order_acquire)) return false;
    const auto phase = block->phase.load(std::memory_order_acquire);
    return phase == BlockingPhase::Parked || phase == BlockingPhase::MoveRequested ||
           phase == BlockingPhase::RemapRequested || phase == BlockingPhase::MoveReturned ||
           phase == BlockingPhase::Completed || phase == BlockingPhase::Cancelled ||
           phase == BlockingPhase::Finished;
}

bool blocking_wants_dispatch(const Op& op) { return stream_xread_has_block_option(op); }

void blocking_participants(const Server& server, const Op& op, uint64_t owners[2]) {
    for (const BlockingKey& key : op.blocking_state()->keys) {
        const uint32_t owner = server.worker_of_shard(key.shard);
        owners[owner >> 6] |= uint64_t{1} << (owner & 63);
    }
}

}  // namespace tomo
