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
};

enum class BlockingProbe : uint8_t { Empty, Ready, WrongType, MissingGroup, Oom };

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
};

struct BlockingGroup {
    int32_t shard = -1;
    std::vector<uint32_t> keys;
};

struct BlockingState {
    ~BlockingState();
    std::atomic<uint32_t> refs{1};  // the Op/scatter owner plus one per registry alias
    std::atomic<uint32_t> active_tasks{0};
    std::atomic<uint32_t> pending{0};
    std::atomic<uint32_t> candidate{UINT32_MAX};
    std::atomic<BlockingPhase> phase{BlockingPhase::Probe};
    std::atomic<bool> counted{false};
    BlockingState* count_previous = nullptr;
    BlockingState* count_next = nullptr;
    bool count_linked = false;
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
    bool acl_checked = false;
    std::vector<BlockingKey> keys;
    std::vector<BlockingGroup> groups;
    std::atomic<NotifyBatch*> notify{nullptr};
};

// DEBUG-only two-stage schedule: 1 holds before the owner registration recheck;
// 2 lets that recheck run, then retains its last Task until explicitly released.
// No worker is stopped, no timer expires, and no per-client storage is allocated.
extern std::atomic<uint32_t> debug_xread_hold;
extern std::atomic<uint32_t> debug_xread_stage;

namespace {

// INFO observes only blocking lifetimes, never owner-only queue containers.
// Intrusive membership allocates nothing beyond the existing BlockingState.
std::mutex blocking_count_mutex;
BlockingState* blocking_count_head = nullptr;

void blocking_link_count(BlockingState& state) {
    std::lock_guard<std::mutex> lock(blocking_count_mutex);
    if (state.count_linked) return;
    state.count_next = blocking_count_head;
    if (blocking_count_head) blocking_count_head->count_previous = &state;
    blocking_count_head = &state;
    state.count_linked = true;
}

void blocking_unlink_count(BlockingState& state) {
    std::lock_guard<std::mutex> lock(blocking_count_mutex);
    if (!state.count_linked) return;
    if (state.count_previous)
        state.count_previous->count_next = state.count_next;
    else
        blocking_count_head = state.count_next;
    if (state.count_next) state.count_next->count_previous = state.count_previous;
    state.count_previous = state.count_next = nullptr;
    state.count_linked = false;
}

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

struct BlockingEntry {
    BlockingState* state = nullptr;
    uint32_t key_index = 0;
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

struct BlockingQueue {
    std::deque<BlockingEntry> waiters;
    // Membership is separate from service order: duplicate aliases/retried
    // registration must neither scan the FIFO nor move an existing waiter.
    std::unordered_set<BlockingState*> members;
};

void blocking_state_retain(BlockingState* state) {
    state->refs.fetch_add(1, std::memory_order_relaxed);
}

void blocking_state_release(BlockingState* state) {
    if (state && state->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete state;
}

#ifdef TOMO_BLOCKING_COMPLETION_UNIT
// Test-only (blockrace): fires between the phase store and the participant decision in
// blocking_publish_completion, so a unit can drive the second offerer deterministically.
// Guarded out of every production build; see calib/binary-neutral.sh proof.
void (*blocking_completion_unit_hook)(BlockingState&, ThreadCtx&, Ring&) = nullptr;
#endif
#ifdef TOMO_BLOCKING_UAF_UNIT
// Test-only (blockrace): fires after op.state.exchange(Done) and before the post-Done read of
// state.server/state.client, so a unit can free the BlockingState from a second thread and expose
// the read-after-Done. Guarded out of every production build.
void (*blocking_uaf_after_done_hook)(BlockingState&) = nullptr;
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
            if (parsed.block_ms) {
                timespec now{};
                ::clock_gettime(CLOCK_REALTIME, &now);
                const uint64_t now_ms = static_cast<uint64_t>(now.tv_sec) * 1000 +
                                        static_cast<uint64_t>(now.tv_nsec / 1000000);
                if (parsed.block_ms > static_cast<uint64_t>(INT64_MAX) - now_ms) {
                    reply_err(op.sink(), "ERR timeout is out of range");
                    return false;
                }
                state.deadline_ms = static_cast<int64_t>(now_ms + parsed.block_ms);
            }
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
            if (parsed.block_ms) {
                timespec now{};
                ::clock_gettime(CLOCK_REALTIME, &now);
                const uint64_t now_ms = static_cast<uint64_t>(now.tv_sec) * 1000 +
                                        static_cast<uint64_t>(now.tv_nsec / 1000000);
                if (parsed.block_ms > static_cast<uint64_t>(INT64_MAX) - now_ms) {
                    reply_err(op.sink(), "ERR timeout is out of range");
                    return false;
                }
                state.deadline_ms = static_cast<int64_t>(now_ms + parsed.block_ms);
            }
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
    if (slot != Client::kNoWbSlot) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (sender.ready().set(slot)) sender.wake_if_parked(ring, self.sig());
        return;
    }
    bool expected = false;
    if (!client->retire_queued().compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return;
    if (!sender.post_client(self.id(), client, ring, self.sig())) {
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
// stall11 S3 candidate: keys made ready while publication was deferred (EXEC, scripts), in the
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
        blocking_link_count(state);
        state.server->blocking_client_parked();
    }
}

bool blocking_request_remap(BlockingState& state, ThreadCtx& self, Ring& ring) {
    if (!state.server->databases().remapped() || state.keys.empty()) return false;
    DatabaseMap::Read map(state.server->databases());
    if (map[state.logical_db] == state.keys.front().ns) return false;
    BlockingPhase expected = BlockingPhase::Parked;
    if (!state.phase.compare_exchange_strong(expected, BlockingPhase::RemapRequested,
                                             std::memory_order_acq_rel))
        return false;
    for (const BlockingKey& key : state.keys) state.server->shard(key.shard).set_blocking_dirty();
    blocking_notify_sender(*state.server, self, ring, state.client);
    return true;
}

void blocking_reply_timeout(Op& op, BlockingKind) {
    // Redis 7.4 uses the blocking-command null shape for every member of this family, including
    // BLMOVE and the legacy BRPOPLPUSH.  Under RESP2 that is a null array (`*-1`), not the null
    // bulk string their non-blocking move counterparts return; RESP3 collapses both to `_`.
    reply_null_array(op.sink(), op.resp3());
}

void blocking_finish_cancelled(BlockingState& state, ThreadCtx* self, Ring* ring) {
    // Capture server and client before publishing Done: once Done is visible the connection's IO
    // thread can retire the op and free this BlockingState, so reading state.* after the exchange
    // is a use-after-free.
    Server& server = *state.server;
    Client* client = state.client;
    Op& op = client->rob().at(state.op_id);
    // A completed mutation already handed its slot to persistence. Cancellation
    // must not publish that slot again or let IO recycle a retained receipt.
    if (op.state.load(std::memory_order_acquire) == OpState::AofWait) return;
    slowlog_complete(op);
    if (self && server.aof().configured() && server.aof().defer_completion(self->id(), op, client))
        return;
    if (op.state.exchange(OpState::Done, std::memory_order_acq_rel) != OpState::Done && self &&
        ring) {
#ifdef TOMO_BLOCKING_UAF_UNIT
        if (blocking_uaf_after_done_hook) blocking_uaf_after_done_hook(state);
#endif
        blocking_notify_sender(server, *self, *ring, client);
    }
}

void blocking_task_done(BlockingState& state, ThreadCtx& self, Ring& ring) {
    latency_tracking_pause(state.client->rob().at(state.op_id));
    if (state.active_tasks.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    BlockingPhase phase = state.phase.load(std::memory_order_acquire);
    if (state.cancel_requested.load(std::memory_order_acquire)) {
        state.phase.store(BlockingPhase::Cancelled, std::memory_order_release);
        phase = BlockingPhase::Cancelled;
    }
    if (phase == BlockingPhase::Cancelled) {
        blocking_finish_cancelled(state, &self, &ring);
    } else if (phase == BlockingPhase::Completed) {
        // Capture server and client before publishing Done: once Done is visible the connection's
        // IO thread can retire the op and free this BlockingState, so reading state.* after the
        // exchange is a use-after-free. The MovePending branch below already captures for this.
        Server& server = *state.server;
        Client* client = state.client;
        Op& op = client->rob().at(state.op_id);
        slowlog_complete(op);
        if (server.aof().configured() && server.aof().defer_completion(self.id(), op, client))
            return;
        if (op.state.exchange(OpState::Done, std::memory_order_acq_rel) != OpState::Done) {
#ifdef TOMO_BLOCKING_UAF_UNIT
            if (blocking_uaf_after_done_hook) blocking_uaf_after_done_hook(state);
#endif
            blocking_notify_sender(server, self, ring, client);
        }
    } else if (phase == BlockingPhase::MovePending) {
        // Registration reprobes close the XADD-before-waiter window. Publish
        // IO's resumable phase only when the last owner Task has departed.
        // Until this store IO cannot transfer/free the state; capture the
        // notification inputs before handing it over.
        Server& server = *state.server;
        Client* client = state.client;
        state.phase.store(BlockingPhase::MoveRequested, std::memory_order_release);
        blocking_notify_sender(server, self, ring, client);
    }
}

#if TOMO_STRICT_BUILD
void blocking_strict_m_defer(Shard& shard, Server& server, uint64_t cut);
#endif
BlockingProbe blocking_probe_key(Shard& shard, BlockingState& state, BlockingKey& key) {
#if TOMO_STRICT_BUILD
    struct ProbeCut {
        FlatStore& store;
        uint64_t epoch, origin;
        ProbeCut(Shard& shard, BlockingState& state, BlockingKey& key) : store(shard.store()), epoch(store.atomic_read_epoch()),
                                                     origin(store.atomic_read_origin_conn_id()) {
            // Write serves must observe the same newest committed image as
            // their pop. Their own larger X and rule R order the reply. Only
            // XREAD is a read at M; a push must retain blocked-writer priority.
#ifdef TOMO_STRICT3FIX_OLD_BLOCKING_PROBE
            const bool read = true; // negative-control
#else
            const bool read = state.kind == BlockingKind::Xread;
#endif
            const auto snapshot = read ? state.server->atomic_snapshot() : UINT64_MAX;
            store.atomic_set_read_context(snapshot, state.client->id());
            if (read && store.atomic_has_record(key.hash, blocking_key_slice(key)))
                blocking_strict_m_defer(shard, *state.server, snapshot);
        }
        ~ProbeCut() { store.atomic_set_read_context(epoch, origin); }
    } cut(shard, state, key);
#endif
    KvObj* object = shard.notify_carrier()
                        ? shard.store_find<true>(key.hash, blocking_key_slice(key))
                        : shard.store().find(key.hash, blocking_key_slice(key));
    // Redis's stream probe path uses lookupKeyRead (and LOOKUP_NOEFFECTS when waking a waiter),
    // both of which feed the public hit/miss counters. List/zset blocking probes are write lookups.
    if (state.kind == BlockingKind::Xread || state.kind == BlockingKind::Xreadgroup)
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
        // Freeze this key at the owner-side readiness observation. Re-entry is asynchronous: a
        // pipelined second XADD may execute before the scatter rerun, but Redis wakes the waiter
        // for the first publication rather than widening that already-claimed reply.
        if (!stream_object_last_id(object, key.wake_upper)) return BlockingProbe::WrongType;
        key.wake_bounded = true;
        key.wake_payload.clear();
        const StreamReadResult captured =
            stream_xread_gather(shard, blocking_key_slice(key), key.hash, key.cursor, false,
                                state.count, key.wake_payload, &key.wake_upper);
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

template <bool IofusedPrivateQueue>
uint32_t blocking_task_free_slots(ThreadCtx& owner, uint32_t producer) {
    if constexpr (IofusedPrivateQueue)
        return owner.iofused_task_free_slots(producer);
    else
        return owner.task_free_slots(producer);
}

template <bool IofusedPrivateQueue>
bool blocking_post_task_quiet(ThreadCtx& owner, uint32_t producer, const Task& task,
                              LoopSignals& signals) {
    if constexpr (IofusedPrivateQueue)
        return owner.post_iofused_task_quiet(producer, task, signals);
    else
        return owner.post_task_quiet(producer, task, signals);
}

template <bool IofusedPrivateQueue>
bool blocking_post_groups(BlockingState& state, ThreadCtx& self, Ring& ring, BlockingPhase phase) {
    uint32_t needed[kMaxThreads] = {};
    uint32_t participants[kMaxThreads];
    uint32_t nparticipants = 0;
    for (const BlockingGroup& group : state.groups) {
        const uint32_t owner = state.server->worker_of_shard(group.shard);
        if (needed[owner]++ == 0) participants[nparticipants++] = owner;
    }
    for (uint32_t i = 0; i < nparticipants; i++) {
        const uint32_t owner = participants[i];
        if (blocking_task_free_slots<IofusedPrivateQueue>(state.server->thread(owner), self.id()) <
            needed[owner])
            return false;
    }

    state.pending.store(static_cast<uint32_t>(state.groups.size()), std::memory_order_relaxed);
    state.active_tasks.fetch_add(static_cast<uint32_t>(state.groups.size()),
                                 std::memory_order_relaxed);
    state.phase.store(phase, std::memory_order_release);
    for (const BlockingGroup& group : state.groups) {
        const uint32_t owner_id = state.server->worker_of_shard(group.shard);
        ThreadCtx& owner = state.server->thread(owner_id);
        const Task task{state.client, state.op_id, group.shard,
                        reinterpret_cast<ScatterState*>(&state)};
        if (!blocking_post_task_quiet<IofusedPrivateQueue>(owner, self.id(), task, self.sig()))
            std::abort();
    }
    for (uint32_t i = 0; i < nparticipants; i++) {
        ThreadCtx& owner = state.server->thread(participants[i]);
        owner.flush_task_notify(self.id(), ring, self.sig());
    }
    return true;
}

template <bool IofusedPrivateQueue>
bool blocking_post_selected(BlockingState& state, ThreadCtx& self, Ring& ring) {
    const int32_t shard = state.keys[state.selected].shard;
    ThreadCtx& owner = state.server->thread(state.server->worker_of_shard(shard));
    if (blocking_task_free_slots<IofusedPrivateQueue>(owner, self.id()) == 0) return false;
    state.active_tasks.fetch_add(1, std::memory_order_relaxed);
    state.phase.store(BlockingPhase::Claimed, std::memory_order_release);
    const Task task{state.client, state.op_id, shard, reinterpret_cast<ScatterState*>(&state)};
    if (!blocking_post_task_quiet<IofusedPrivateQueue>(owner, self.id(), task, self.sig()))
        std::abort();
    owner.flush_task_notify(self.id(), ring, self.sig());
    return true;
}

void blocking_request_move(BlockingState& state, ThreadCtx& self, Ring& ring) {
    // A registry wake may overlap the tail of another owner's registration
    // Task. Count this publisher too, so exactly the final participant owns
    // the MovePending -> MoveRequested notification, including active=0 wakes.
    state.active_tasks.fetch_add(1, std::memory_order_acq_rel);
    state.phase.store(BlockingPhase::MovePending, std::memory_order_release);
    blocking_task_done(state, self, ring);
}

void blocking_publish_completion(BlockingState& state, ThreadCtx& self, Ring& ring) {
    // Count this publisher as a participant before storing Completed, exactly as
    // blocking_request_move does for MovePending, so the single final fetch_sub in
    // blocking_task_done selects exactly one offerer. The store->load pair this replaces (store
    // Completed, then load active_tasks) races blocking_task_done's fetch_sub/phase-load pair: two
    // offers force-complete a recycled ROB slot with the pop's reply, and no offer leaves the pop
    // unpublished and the client hung. A plain count keeps active_tasks returning to zero, so
    // flip_liveness.inc:189 and blocking_namespace_quiesced stay correct unchanged.
    state.active_tasks.fetch_add(1, std::memory_order_acq_rel);
    state.phase.store(BlockingPhase::Completed, std::memory_order_release);
#ifdef TOMO_BLOCKING_COMPLETION_UNIT
    if (blocking_completion_unit_hook) blocking_completion_unit_hook(state, self, ring);
#endif
    blocking_task_done(state, self, ring);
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

bool blocking_run_direct(BlockingState& state, Shard& shard, ThreadCtx& self, Ring& ring) {
    std::optional<LatencyTrackingPart> latency_direct;
    if (__builtin_expect(state.server->latency_tracking(), false))
        latency_direct.emplace(self.id(), &state.client->rob().at(state.op_id));
    BlockingKey& key = state.keys[state.selected];
    const Slice key_slice = blocking_key_slice(key);
    Op& op = state.client->rob().at(state.op_id);
#if TOMO_STRICT_BUILD
    // A resumed pop can run in its producer's handler or in owner cron. Its
    // commit ranks belong to this blocked command, never to that producer.
    order::ExecutionScope ord_blocking_scope(self.id(), &op);
#endif
    // A wake served inside the producer's command records the pop's events in the producer's
    // notification context. A deferred wake (after EXEC, a cross-owner script, the owner's
    // blocking cycle) runs with none, and the pop's lpop/rpop/zpop*/del events were dropped
    // (stall11 S6). Give that waiter its own context, as its first execution has
    // (blocking_execute_impl): the events publish with the woken command's completion.
    const bool own_notify =
        !shard.notify_carrier() && (op.spec->flags & CmdFlags::NotifySelected) != 0;
    NotifyExecutionScope notify_scope(shard, &op, own_notify);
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
#if TOMO_STRICT_BUILD
        shard.store().aof().begin_unit();  // strict13aof: this shard's records replay whole
#endif
        for (const auto& stream : state.keys)
            if (stream.shard == shard.id())
                (void)shard.store().aof().record_post_image(shard.store(), stream.hash,
                                                            blocking_key_slice(stream), context);
#if TOMO_STRICT_BUILD
        (void)shard.store().aof().end_unit(&context);
#endif
        blocking_publish_completion(state, self, ring);
        return true;
    }
    if (!shard.watch_write_ready(key_slice)) {
        shard.note_txn_boundary(Shard::TxnServeNote);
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

template <bool IofusedPrivateQueue>
bool blocking_dispatch_selected(BlockingState& state, Shard& shard, ThreadCtx& self, Ring& ring) {
    if (blocking_is_move(state.kind) || state.kind == BlockingKind::Xread) {
        blocking_request_move(state, self, ring);
        return true;
    }
    if (state.keys[state.selected].shard == shard.id()) {
        if (blocking_run_direct(state, shard, self, ring)) return true;
        state.phase.store(BlockingPhase::NeedRegister, std::memory_order_release);
        return blocking_post_groups<IofusedPrivateQueue>(state, self, ring,
                                                         BlockingPhase::Registering);
    }
    state.phase.store(BlockingPhase::NeedSelected, std::memory_order_release);
    return blocking_post_selected<IofusedPrivateQueue>(state, self, ring);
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
                                         strict_m_target)) return false;
        strict_m_target = 0;
        return true;
    }
#endif
    ~BlockingRegistry() {
        for (auto& [key, queue] : queues_)
            while (!queue.waiters.empty()) {
                BlockingState* state = queue.waiters.front().state;
                queue.waiters.pop_front();
                blocking_state_release(state);
            }
    }

    bool add(Shard& shard, BlockingState& state, uint32_t key_index) {
        const BlockingKey& key = state.keys[key_index];
        // Keep the earliest argument position for duplicate keys in one command.
        auto position = queues_.find(BlockingQueueProbe{key.hash, blocking_key_slice(key)});
        try {
            if (position == queues_.end()) {
                position = queues_.try_emplace(BlockingQueueKey{key.key, key.ns, key.hash}).first;
            }
            BlockingQueue& queue = position->second;
            if (!queue.members.insert(&state).second) return true;
            try {
                queue.waiters.push_back(BlockingEntry{&state, key_index});
            } catch (...) {
                queue.members.erase(&state);
                throw;
            }
        } catch (const std::bad_alloc&) {
            if (position != queues_.end() && position->second.waiters.empty())
                queues_.erase(position);
            return false;
        }
        blocking_state_retain(&state);
        shard.blocking_waiter_added();
        state.server->blocking_waiter_added();
        return true;
    }

    uint32_t publish(Shard& shard, uint64_t hash, Slice key, int64_t now_ms, ThreadCtx& self,
                     Ring& ring) {
        ServiceScope scope(servicing_);
        auto position = queues_.find(BlockingQueueProbe{hash, key});
        if (position == queues_.end()) return 0;
        const uint32_t work = service(shard, position->second, now_ms, self, ring);
        if (position->second.waiters.empty()) queues_.erase(position);
        return work;
    }

    uint32_t sweep(Shard& shard, int64_t now_ms, bool check_values, ThreadCtx& self, Ring& ring) {
        ServiceScope scope(servicing_);
        uint32_t work = 0;
        for (auto position = queues_.begin(); position != queues_.end();) {
            BlockingQueue& queue = position->second;
            // Deadline/stale scan covers EVERY entry, not just the front: a waiter parked behind
            // a longer-lived one still times out at ITS deadline (redis semantics), and dead
            // entries (disconnects, completions from other queues) must not accumulate mid-queue
            // behind a forever-waiter.
            size_t i = 0;
            while (i < queue.waiters.size()) {
                BlockingState& state = *queue.waiters[i].state;
                BlockingPhase phase = state.phase.load(std::memory_order_acquire);
                if (phase == BlockingPhase::Parked && blocking_request_remap(state, self, ring))
                    phase = BlockingPhase::RemapRequested;
                phase = honour_cancel(state, phase, self, ring);
                if (!blocking_phase_live(phase)) {
                    if (claimed_here(state, phase, queue.waiters[i].key_index)) {
                        shard.set_blocking_dirty();
                        work++;
                        i++;
                        continue;
                    }
                    remove_at_from_shard(shard, queue, i);
                    work++;
                    continue;
                }
                if (phase == BlockingPhase::Parked && state.deadline_ms &&
                    now_ms >= state.deadline_ms) {
                    BlockingPhase expected = BlockingPhase::Parked;
                    if (state.phase.compare_exchange_strong(expected, BlockingPhase::Completed,
                                                            std::memory_order_acq_rel)) {
                        Op& op = state.client->rob().at(state.op_id);
                        blocking_reply_timeout(op, state.kind);
                        remove_at_from_shard(shard, queue, i);
                        blocking_publish_completion(state, self, ring);
                        work++;
                        continue;
                    }
                }
                i++;
            }
            if (check_values && !queue.waiters.empty())
                work += service(shard, queue, now_ms, self, ring);
            if (queue.waiters.empty())
                position = queues_.erase(position);
            else
                ++position;
        }
        return work;
    }

    void stream_removed(Shard& shard, Slice key, bool wrongtype, ThreadCtx& self, Ring& ring) {
        // A lazy expiry reached from our own probe will be observed by that
        // probe. Never invalidate its queue iterator recursively.
        if (servicing_) {
            shard.set_blocking_dirty();
            return;
        }
        const auto position = queues_.find(BlockingQueueProbe{FlatStore::hash_key(key), key});
        if (position == queues_.end()) return;
        auto& queue = position->second;
        for (size_t i = 0; i < queue.waiters.size();) {
            BlockingState& state = *queue.waiters[i].state;
            auto phase = state.phase.load(std::memory_order_acquire);
            if (state.kind != BlockingKind::Xreadgroup || !blocking_phase_live(phase) ||
                !state.phase.compare_exchange_strong(phase, BlockingPhase::Claimed,
                                                     std::memory_order_acq_rel)) {
                ++i;
                continue;
            }
            // The old group must fail before a later command can install a
            // same-named group. No lookup of the not-yet-replaced table here.
            Op& op = state.client->rob().at(state.op_id);
            state.acl_checked = true;
            if (!acl_recheck_blocking(*state.client, op, self)) {
                if (wrongtype)
                    reply_wrongtype(op.sink());
                else
                    stream_xreadgroup_reply_nogroup(op);
            }
            remove_at_from_shard(shard, queue, i);
            blocking_publish_completion(state, self, ring);
        }
        if (queue.waiters.empty()) queues_.erase(position);
    }

private:
    struct ServiceScope {
        bool& active;
        bool previous;
        explicit ServiceScope(bool& value) : active(value), previous(value) { active = true; }
        ~ServiceScope() { active = previous; }
    };
    bool servicing_ = false;

    // CLIENT KILL, CLIENT UNBLOCK and a disconnect only request cancellation (the requesting IO
    // stores cancel_requested): the waiter stays Parked until an owner visit honours it. Both
    // the sweep AND the push path (service) honour it before anything can claim the waiter, or a
    // push that the requester issued after its KILL/UNBLOCK reply hands the element to a closed
    // (or unblocked) client: Redis frees/unblocks the client before it replies.
    static BlockingPhase honour_cancel(BlockingState& state, BlockingPhase phase, ThreadCtx& self,
                                       Ring& ring) {
        if (!state.cancel_requested.load(std::memory_order_acquire) || !blocking_phase_live(phase))
            return phase;
        if (state.phase.compare_exchange_strong(phase, BlockingPhase::Cancelled,
                                                std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
            // Count this canceller as a participant before finishing, exactly as
            // blocking_request_move does, so the single final fetch_sub picks one finisher even
            // against a racing task_done. The old CAS-then-load-active_tasks pair was the same
            // unprotected store->load shape as the completion race.
            state.active_tasks.fetch_add(1, std::memory_order_acq_rel);
            blocking_task_done(state, self, ring);
        }
        return state.phase.load(std::memory_order_acquire);
    }

    // A front waiter that was still registering when data arrived is claimed by its finishing
    // owner through this queue's candidate, and takes its element in a task posted here. Until
    // it has, it keeps its place and this owner keeps re-servicing: serving the waiters behind
    // it first would hand them its element (Redis serves the longest-waiting client first).
    static bool claimed_here(const BlockingState& state, BlockingPhase phase, uint32_t key_index) {
        return (phase == BlockingPhase::Claimed || phase == BlockingPhase::NeedSelected) &&
               state.candidate.load(std::memory_order_acquire) == key_index;
    }

    void remove_at_from_shard(Shard& shard, BlockingQueue& queue, size_t index) {
        BlockingState* state = queue.waiters[index].state;
        queue.members.erase(state);
        queue.waiters.erase(queue.waiters.begin() + static_cast<ptrdiff_t>(index));
        shard.blocking_waiter_removed();
        state->server->blocking_waiter_removed();
        blocking_state_release(state);
    }

    void remove_front_from_shard(Shard& shard, BlockingQueue& queue) {
        remove_at_from_shard(shard, queue, 0);
    }

    uint32_t service(Shard& shard, BlockingQueue& queue, int64_t, ThreadCtx& self, Ring& ring) {
        uint32_t work = 0;
        size_t i = 0;
        while (i < queue.waiters.size()) {
            BlockingEntry entry = queue.waiters[i];
            BlockingState& state = *entry.state;
            BlockingPhase phase = state.phase.load(std::memory_order_acquire);
            if (phase == BlockingPhase::Parked && blocking_request_remap(state, self, ring))
                phase = BlockingPhase::RemapRequested;
            phase = honour_cancel(state, phase, self, ring);
            if (!blocking_phase_live(phase)) {
                if (claimed_here(state, phase, entry.key_index)) {
                    shard.set_blocking_dirty();
                    return work + 1;
                }
                remove_at_from_shard(shard, queue, i);
                work++;
                continue;
            }
            // No parked operation may start another owner mutation after the
            // namespace drain. In-progress probe/register waves still finish.
            if (phase == BlockingPhase::Parked && state.server->database_boundary_active())
                return work;
            BlockingKey& key = state.keys[entry.key_index];
            const BlockingProbe probe = blocking_probe_key(shard, state, key);
            const bool group_error =
                state.kind == BlockingKind::Xreadgroup &&
                (probe == BlockingProbe::MissingGroup || probe == BlockingProbe::WrongType);
            if (probe != BlockingProbe::Ready && !group_error) {
                // One key may have list and group readers. An absent list must
                // not hide a later XREADGROUP's missing-group error. Skipping
                // an ineligible type/cursor preserves FIFO among ready peers.
                i++;
                continue;
            }
            if (phase == BlockingPhase::Registering) {
                blocking_atomic_min(state.candidate, entry.key_index);
                if (state.phase.load(std::memory_order_acquire) != BlockingPhase::Registering)
                    continue;
                // The front waiter is still registering on another owner and will take one
                // element through its candidate. The waiters behind it were not examined: keep
                // this owner's queues dirty so a later cycle serves them once it has. Without
                // this, a timeout-0 follower waits for the next push while the data sits here.
                shard.set_blocking_dirty();
                return work + 1;
            }
            BlockingPhase expected = BlockingPhase::Parked;
            if (!state.phase.compare_exchange_strong(expected, BlockingPhase::Claimed,
                                                     std::memory_order_acq_rel))
                continue;
            state.selected = entry.key_index;
            if (blocking_is_move(state.kind)) {
                remove_at_from_shard(shard, queue, i);
                blocking_request_move(state, self, ring);
                return work + 1;
            }
            if (state.kind == BlockingKind::Xread) {
                if (__builtin_expect(state.server->climon_armed() & Server::kClimonTracking, false))
                    tracking_observe_wake(shard, state.client->rob().at(state.op_id));
                remove_at_from_shard(shard, queue, i);
                blocking_request_move(state, self, ring);
                work++;
                continue;
            }
            if (!blocking_run_direct(state, shard, self, ring)) {
                // An undecided EXEC can refuse the pop. Keep its queue position
                // and alias pin until a later owner turn can actually serve it.
                state.phase.store(BlockingPhase::Parked, std::memory_order_release);
                shard.set_blocking_dirty();
                return work + 1;
            }
            remove_at_from_shard(shard, queue, i);
            // Consume sequentially on the owner while the collection stays non-empty. This is
            // still FIFO handoff (one claimed context at a time), but a multi-element LPUSH/ZADD
            // does not strand later waiters behind data made ready by the same committed write.
            // The scan resumes at the same index: the served entry's removal shifted the next
            // waiter into position i.
            work++;
        }
        return work;
    }

    std::unordered_map<BlockingQueueKey, BlockingQueue, BlockingQueueHash, BlockingQueueEqual>
        queues_;
};

// Registry destruction runs only after all executor and IO threads have joined. Gauge values are no
// longer observable then; release the context refs without pretending an owner is still publishing.
void blocking_registry_destroy(BlockingRegistry* registry) { delete registry; }

BlockingRegistry* blocking_registry_get(Shard& shard, bool create) {
    void*& slot = shard.blocking_registry_slot();
    if (!slot && create) slot = new (std::nothrow) BlockingRegistry;
    return static_cast<BlockingRegistry*>(slot);
}

void blocking_reset_probes(BlockingState& state) {
    for (BlockingKey& key : state.keys) key.probe = BlockingProbe::Empty;
    state.candidate.store(UINT32_MAX, std::memory_order_relaxed);
}

template <bool IofusedPrivateQueue>
bool blocking_finish_probe(BlockingState& state, Shard& shard, ThreadCtx& self, Ring& ring) {
    if (state.cancel_requested.load(std::memory_order_acquire)) {
        state.phase.store(BlockingPhase::Cancelled, std::memory_order_release);
        return true;
    }
    uint32_t selected = UINT32_MAX;
    bool wrong_type = false, missing_group = false, oom = false;
    if (blocking_pick(state, selected, wrong_type, missing_group, oom)) {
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
        return blocking_dispatch_selected<IofusedPrivateQueue>(state, shard, self, ring);
    }
    blocking_reset_probes(state);
    BlockingPhase expected = BlockingPhase::Probe;
    if (!state.phase.compare_exchange_strong(expected, BlockingPhase::NeedRegister,
                                             std::memory_order_acq_rel, std::memory_order_acquire))
        return true;
    return blocking_post_groups<IofusedPrivateQueue>(state, self, ring, BlockingPhase::Registering);
}

template <bool IofusedPrivateQueue>
bool blocking_finish_registration(BlockingState& state, Shard& shard, ThreadCtx& self, Ring& ring) {
    if (state.cancel_requested.load(std::memory_order_acquire)) {
        state.phase.store(BlockingPhase::Cancelled, std::memory_order_release);
        return true;
    }
    uint32_t selected = UINT32_MAX;
    bool wrong_type = false, missing_group = false, oom = false;
    const bool picked = blocking_pick(state, selected, wrong_type, missing_group, oom);
    const uint32_t signaled = state.candidate.load(std::memory_order_acquire);
    if (!picked && signaled != UINT32_MAX) selected = signaled;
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
        return blocking_dispatch_selected<IofusedPrivateQueue>(state, shard, self, ring);
    }
    BlockingPhase expected = BlockingPhase::Registering;
    if (!state.phase.compare_exchange_strong(expected, BlockingPhase::Parked,
                                             std::memory_order_acq_rel, std::memory_order_acquire))
        return true;
    blocking_count_parked(state);
    return true;
}

}  // namespace

BlockingState::~BlockingState() {
    blocking_unlink_count(*this);
    notify_discard_batch(notify.exchange(nullptr));
}

void blocking_key_counts(const Server& server, uint64_t& keys, uint64_t& on_nokey) {
    std::unordered_map<std::string, bool> distinct;
    std::lock_guard<std::mutex> lock(blocking_count_mutex);
    for (auto* state = blocking_count_head; state; state = state->count_next) {
        if (state->server != &server) continue;
        for (const auto& key : state->keys) {
            std::string identity(1, static_cast<char>(key.ns));
            identity += key.key;
            distinct[identity] |= state->kind == BlockingKind::Xreadgroup;
        }
    }
    keys = distinct.size();
    on_nokey = 0;
    for (const auto& [key, missing] : distinct) on_nokey += missing;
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

Shard::~Shard() { blocking_registry_destroy(static_cast<BlockingRegistry*>(blocking_registry_)); }

void blocking_bind_executor(Server* server, ThreadCtx* self, Ring* ring) {
    (void)server;
    blocking_tls_self = self;
    blocking_tls_ring = ring;
}

BlockingPrepare blocking_prepare(Server& server, Client& client, Op& op, uint64_t op_id,
                                 BlockingDispatch& dispatch) {
    auto* state = new (std::nothrow) BlockingState;
    if (!state) {
        reply_err(op.sink(), "ERR out of memory");
        return BlockingPrepare::Error;
    }
    state->server = &server;
    state->client = &client;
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
    dispatch.state = state;
    dispatch.nshards = static_cast<uint32_t>(state->groups.size());
    return BlockingPrepare::Ready;
}

int32_t blocking_dispatch_shard(const BlockingDispatch& dispatch, uint32_t index) {
    return dispatch.state && index < dispatch.state->groups.size()
               ? dispatch.state->groups[index].shard
               : -1;
}

void blocking_destroy_unpublished(BlockingState* state) { blocking_state_release(state); }

void blocking_start(BlockingState* state, uint32_t tasks) {
    state->pending.store(tasks, std::memory_order_relaxed);
    state->active_tasks.store(tasks, std::memory_order_relaxed);
    state->phase.store(BlockingPhase::Probe, std::memory_order_release);
}

template <bool IofusedPrivateQueue>
bool blocking_execute_impl(Server&, ThreadCtx& self, Ring& ring, const Task& task, Shard& shard,
                           Op& op) {
    const bool notify = (op.spec->flags & CmdFlags::NotifySelected) != 0;
    NotifyExecutionScope notify_scope(shard, op, notify);
    BlockingState& state = *op.blocking_state();
    std::optional<LatencyTrackingPart> latency_part;
    if (__builtin_expect(state.server->latency_tracking(), false))
        latency_part.emplace(self.id(), &op);
    if (state.cancel_requested.load(std::memory_order_acquire)) {
        state.phase.store(BlockingPhase::Cancelled, std::memory_order_release);
        blocking_task_done(state, self, ring);
        return true;
    }
    const BlockingPhase phase = state.phase.load(std::memory_order_acquire);
    // Keep each namespace's existing GCC branch weighting outside this cold
    // path; the body audit pairs these hints with the TU's inlining budget.
    const bool hold = blocking_debug_xread_hold(state, phase);
    if (kSingleDatabase ? hold : __builtin_expect(hold, false)) return false;
    if (phase == BlockingPhase::Cancelled) {
        blocking_task_done(state, self, ring);
        return true;
    }
    if (phase == BlockingPhase::NeedRegister) {
        if (!blocking_post_groups<IofusedPrivateQueue>(state, self, ring,
                                                       BlockingPhase::Registering))
            return false;
        blocking_task_done(state, self, ring);
        return true;
    }
    if (phase == BlockingPhase::NeedSelected) {
        if (!blocking_post_selected<IofusedPrivateQueue>(state, self, ring)) return false;
        blocking_task_done(state, self, ring);
        return true;
    }
    if (phase == BlockingPhase::Claimed) {
        bool complete = true;
        if (blocking_is_move(state.kind) || state.kind == BlockingKind::Xread) {
            blocking_request_move(state, self, ring);
        } else if (!blocking_run_direct(state, shard, self, ring)) {
            blocking_reset_probes(state);
            state.phase.store(BlockingPhase::NeedRegister, std::memory_order_release);
            complete = blocking_post_groups<IofusedPrivateQueue>(state, self, ring,
                                                                 BlockingPhase::Registering);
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
            !blocking_finish_probe<IofusedPrivateQueue>(state, shard, self, ring))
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
                    Server::debug_stall_us(us);  // widen the probe/add window (F6c control)
                if (!registry->add(shard, state, index)) {
                    blocking_fail_registration_oom(state, op, self, ring);
                    blocking_task_done(state, self, ring);
                    return true;
                }
                added_any = true;
            }
        }
        // F6c: add-then-fence-then-reprobe. registry->add() made this waiter visible to the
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
            !blocking_finish_registration<IofusedPrivateQueue>(state, shard, self, ring))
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

bool blocking_execute(Server& server, ThreadCtx& self, Ring& ring, const Task& task, Shard& shard,
                      Op& op) {
    return blocking_execute_impl<false>(server, self, ring, task, shard, op);
}

bool blocking_execute_iofused(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                              Shard& shard, Op& op) {
    return blocking_execute_impl<true>(server, self, ring, task, shard, op);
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

void blocking_key_created(const void* store, Slice) {
    if (!blocking_tls_self) return;
    // Signal readiness; serving here would observe a partially applied command.
    // Private staging stores are absent; their commit signals the real shards.
    for (Shard* shard : blocking_tls_self->shards())
        if (&shard->store() == store && shard->has_blocking_waiters()) {
            shard->set_blocking_dirty();
            return;
        }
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

// stall11 S3 candidate: serve the deferred ready keys in signal order. A shard that moved to
// another owner meanwhile is skipped; its dirty flag makes the new owner sweep it.
static uint32_t blocking_serve_deferred_ready(ThreadCtx& self, Ring& ring) {
    if (blocking_tls_deferred_ready.empty() || blocking_tls_defer_plain) return 0;
    std::vector<BlockingDeferredReady> ready;
    ready.swap(blocking_tls_deferred_ready);
    uint32_t work = 0;
    for (const BlockingDeferredReady& item : ready) {
        Shard& shard = *item.shard;
        if (!shard.has_blocking_waiters() || shard.server()->worker_of_shard(shard.id()) != self.id())
            continue;
        if (BlockingRegistry* registry = blocking_registry_get(shard, false))
            work += registry->publish(shard, item.hash,
                                      Slice(item.key.data(), static_cast<uint32_t>(item.key.size()), item.ns),
                                      shard.now_ms(), self, ring);
    }
    return work;
}

void blocking_script_publication_finished(bool previous) {
    blocking_tls_defer_plain = previous;
    if (previous || !blocking_tls_self) return;
    if (blocking_tls_ring) (void)blocking_serve_deferred_ready(*blocking_tls_self, *blocking_tls_ring);
    for (Shard* shard : blocking_tls_self->shards()) blocking_cleanup_published(*shard);
}

void blocking_plain_mutation_published(Shard& shard, Op& op) {
    if (!shard.has_blocking_waiters()) return;
    // A preceding atomic decision is visible before its coordinator posts the
    // owner's dirty notification. The executor calls here before preparing the
    // next plain view: probe that decided state even in this notification gap,
    // so CREATE cannot replace a deleted group before its old waiter fails.
    // This hook is confined to the existing MVCC/foreign-write slow path.
    shard.set_blocking_dirty();
    if (op.spec->flags & CmdFlags::ScriptRoute) {
        // The outer plain view, if present, must close before these reads.
        blocking_script_publication_finished(blocking_tls_defer_plain);
        return;
    }
    blocking_cleanup_published(shard);
}

void blocking_cleanup_published(Shard& shard) {
    if (blocking_tls_defer_plain || !blocking_tls_self || !blocking_tls_ring ||
        !shard.has_blocking_waiters() || !shard.take_blocking_dirty())
        return;
    BlockingRegistry* registry = blocking_registry_get(shard, false);
    if (registry)
        registry->sweep(shard, shard.now_ms(), true, *blocking_tls_self, *blocking_tls_ring);
}

uint32_t blocking_owner_cycle(Server&, ThreadCtx& self, Ring& ring, int64_t now_ms,
                              bool timeout_beat) {
    uint32_t work = blocking_serve_deferred_ready(self, ring);
    for (Shard* shard : self.shards()) {
        if (!shard->has_blocking_waiters()) continue;
        BlockingRegistry* registry = blocking_registry_get(*shard, false);
        if (!registry) continue;
        const bool dirty = shard->take_blocking_dirty()
#if TOMO_STRICT_BUILD
                           | registry->strict_m_ready(*shard)
#endif
                           ;
        if (dirty || timeout_beat) work += registry->sweep(*shard, now_ms, dirty, self, ring);
    }
    return work;
}

// F7: the owner's pre-park re-check. A producer sets a shard dirty (seq_cst) and then wakes the
// owner conditionally on parked_; if that wake loses the race with the owner's park, this re-check
// -- run after arm_blocked()'s seq_cst fence -- still finds the flag and keeps the owner off the
// 50 ms timeout. Cold: the caller only reaches it with blocked clients present.
bool blocking_owner_dirty_pending(ThreadCtx& self) {
    for (Shard* shard : self.shards())
        if (shard->has_blocking_waiters() && shard->blocking_dirty_pending()) return true;
    return false;
}

void blocking_atomic_published(Server& server, ThreadCtx& self, Ring& ring, ScatterState& state) {
    if (!(state.atomic_apply || state.atomic_write || state.atomic_pop) ||
        state.epoch.load(std::memory_order_acquire) == 0 ||
        state.aborted.load(std::memory_order_acquire))
        return;
    // F6c producer half: order the commit's published data before the count read below, so a
    // waiter still registering on one of these shards is either seen here (dirty + wake) or sees
    // this data in its own post-add reprobe.
    Shard::blocking_publish_fence();
    bool owners[kMaxThreads] = {};
    for (uint32_t i = 0; i < state.nsub; i++) {
        Shard& shard = server.shard(state.groups[i].shard);
        if (!shard.has_blocking_waiters()) continue;
        shard.set_blocking_dirty();
        owners[server.worker_of_shard(shard.id())] = true;
    }
    for (uint32_t tid = 0; tid < server.nthreads(); tid++)
        if (owners[tid]) server.thread(tid).wake_if_parked(ring, self.sig());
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
    if (!block || state.final_reply != FinalReply::Nil) return false;
    // Every scatter task has finished, and an atomic attempt has decided its
    // read dependencies. Keep the ROB slot and Blocking barrier: no nil reply
    // may retire a timeout-zero move that lost its source before resumption.
    server.atomic_apply_close(self.id(), state.apply_open);
    for (const BlockingKey& key : block->keys) server.shard(key.shard).set_blocking_dirty();
    block->phase.store(BlockingPhase::RemapRequested, std::memory_order_release);
    blocking_notify_sender(server, self, ring, block->client);
    return true;
}

#if TOMO_STRICT_BUILD
bool strict_blocking_read_dispatch(Server&, ThreadCtx&, Ring&, Client&, Op&, uint64_t,
                                  BlockingState&, ScatterArenaPool&);
#endif
template <bool IofusedPrivateQueue>
bool blocking_resume_move_impl(Server& server, ThreadCtx& self, Ring& ring, Client& client,
                               ScatterArenaPool& pool) {
    if (!client.blocked()) return false;
    for (uint64_t id = client.rob().flush_id(), end = client.rob().dispatch_id(); id != end; id++) {
        Op& op = client.rob().at(id);
        BlockingState* block = op.blocking_state();
        if (ScatterState* scatter = op.scatter_state();
            scatter && scatter->blocking_origin &&
            scatter->blocking_origin->phase.load(std::memory_order_acquire) ==
                BlockingPhase::RemapRequested) {
            block = scatter->blocking_origin;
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
        if (block &&
            block->phase.load(std::memory_order_acquire) == BlockingPhase::RemapRequested &&
            block->active_tasks.load(std::memory_order_acquire) == 0 &&
            block->refs.load(std::memory_order_acquire) == 1) {
            if (server.database_boundary_active()) return false;
            if (client.closing() || block->cancel_requested.load(std::memory_order_acquire)) {
                block->phase.store(BlockingPhase::Cancelled, std::memory_order_release);
                op.state.store(OpState::Done, std::memory_order_release);
                return true;
            }
            if (block->deadline_ms && now_realtime_ms() >= block->deadline_ms) {
                blocking_reply_timeout(op, block->kind);
                block->phase.store(BlockingPhase::Completed, std::memory_order_release);
                op.state.store(OpState::Done, std::memory_order_release);
                return true;
            }
            // Every old owner has dropped its alias. Rebuild routes on the owning IO,
            // retaining the original deadline and resolved XREAD cursors (including '$').
            if constexpr (!kSingleDatabase) multidb_stamp(server, op, block->logical_db);
            BlockingDispatch remap;
            if (blocking_prepare(server, client, op, id, remap) == BlockingPrepare::Error) {
                block->phase.store(BlockingPhase::Completed, std::memory_order_release);
                op.state.store(OpState::Done, std::memory_order_release);
                return true;
            }
            uint32_t needed[kMaxThreads] = {};
            for (const BlockingGroup& group : remap.state->groups)
                ++needed[server.worker_of_shard(group.shard)];
            for (uint32_t owner = 0; owner < server.nthreads(); ++owner) {
                if (needed[owner] && blocking_task_free_slots<IofusedPrivateQueue>(
                                         server.thread(owner), self.id()) < needed[owner]) {
                    blocking_destroy_unpublished(remap.state);
                    return false;
                }
            }
            remap.state->deadline_ms = block->deadline_ms;
            for (size_t i = 0; i < block->keys.size(); ++i) {
                remap.state->keys[i].cursor = block->keys[i].cursor;
                remap.state->keys[i].cursor_resolved = block->keys[i].cursor_resolved;
            }
            remap.state->counted.store(block->counted.exchange(false));
            blocking_unlink_count(*block);
            if (remap.state->counted.load()) blocking_link_count(*remap.state);
            op.detach_blocking_state();
            op.attach_blocking_state(remap.state);
            blocking_start(remap.state, remap.nshards);
            blocking_state_release(block);
            for (const BlockingGroup& group : remap.state->groups) {
                ThreadCtx& owner = server.thread(server.worker_of_shard(group.shard));
                const Task task{&client, id, group.shard,
                                reinterpret_cast<ScatterState*>(remap.state)};
                if (!blocking_post_task_quiet<IofusedPrivateQueue>(owner, self.id(), task,
                                                                   self.sig()))
                    std::abort();
            }
            for (uint32_t owner = 0; owner < server.nthreads(); ++owner)
                if (needed[owner])
                    server.thread(owner).flush_task_notify(self.id(), ring, self.sig());
            return true;
        }
        if (block && block->phase.load(std::memory_order_acquire) == BlockingPhase::MovePending) {
            if (block->kind == BlockingKind::Xread &&
                debug_xread_hold.load(std::memory_order_relaxed) == 2)
                debug_xread_stage.store(3, std::memory_order_release);
            continue;
        }
        if (!block ||
            block->phase.load(std::memory_order_acquire) != BlockingPhase::MoveRequested ||
            block->active_tasks.load(std::memory_order_acquire) != 0)
            continue;
        // The live ACL check precedes the resumed move/read exactly as on the direct path: a
        // denial completes here, on the owning IO, before any owner moves or delivers anything.
        block->acl_checked = true;
        if (acl_recheck_blocking(client, op, self)) {
            block->phase.store(BlockingPhase::Completed, std::memory_order_release);
            op.state.store(OpState::Done, std::memory_order_release);
            return true;
        }
#if TOMO_STRICT_BUILD
        if (block->kind == BlockingKind::Xread)
            return strict_blocking_read_dispatch(server, self, ring, client, op, id, *block, pool);
#endif
        ScatterDispatch dispatch;
        // BUGS9: the full-window waiver tests this connection (atomic_window_waiver). INT10A: in
        // the lean strict engine too (its resumed moves had no waiver: blockwake f8 there).
        self.atomic_admission_state().waiver_client = &client;
        const ScatterPrepare prepared =
            xshard_prepare(server, op, pool, self.id(), client.id(), dispatch);
        self.atomic_admission_state().waiver_client = nullptr;
        if (prepared == ScatterPrepare::Backpressure) {
            // F8: a resumed BLMOVE/BRPOPLPUSH the global atomic window refused leaves this frame
            // unconsumed, and nothing else may wake this IO. Arm the credit doorbell exactly as
            // script_window_resume does, so a credit retirement or barrier clear rings it instead
            // of the 50 ms park timeout. The pre-park sweep cleared credit_wait and recomputes it.
            if (!server.atomic_can_admit(self.id()))
                self.atomic_admission_state().credit_wait = true;
            return false;
        }
        if (prepared == ScatterPrepare::Error) {
            block->phase.store(BlockingPhase::Completed, std::memory_order_release);
            op.state.store(OpState::Done, std::memory_order_release);
            return true;
        }
        if (prepared != ScatterPrepare::Ready) {
            reply_err(op.sink(), "ERR internal blocking move routing error");
            block->phase.store(BlockingPhase::Completed, std::memory_order_release);
            op.state.store(OpState::Done, std::memory_order_release);
            return true;
        }
        uint32_t needed[kMaxThreads] = {};
        uint32_t participants[kMaxThreads];
        uint32_t nparticipants = 0;
        for (uint32_t i = 0; i < dispatch.nshards; i++) {
            const int32_t sid = xshard_dispatch_shard(dispatch, i);
            const uint32_t owner = server.worker_of_shard(sid);
            if (needed[owner]++ == 0) participants[nparticipants++] = owner;
        }
        for (uint32_t i = 0; i < nparticipants; i++) {
            const uint32_t owner = participants[i];
            if (blocking_task_free_slots<IofusedPrivateQueue>(server.thread(owner), self.id()) <
                needed[owner]) {
                xshard_abandon_unpublished(dispatch.state, pool, self.id());
                return false;
            }
        }
        dispatch.state->blocking_origin = block;
        block->phase.store(BlockingPhase::Transferred, std::memory_order_release);
        op.detach_blocking_state();
        op.attach_scatter_state(dispatch.state);
        if (dispatch.atomic_write) client.atomic_group_started();
        for (uint32_t i = 0; i < dispatch.nshards; i++) {
            const int32_t sid = xshard_dispatch_shard(dispatch, i);
            ThreadCtx& owner = server.thread(server.worker_of_shard(sid));
            const Task task{&client, id, sid, dispatch.state};
            if (!blocking_post_task_quiet<IofusedPrivateQueue>(owner, self.id(), task, self.sig()))
                std::abort();
        }
        for (uint32_t i = 0; i < nparticipants; i++)
            server.thread(participants[i]).flush_task_notify(self.id(), ring, self.sig());
        return true;
    }
    return false;
}

bool blocking_resume_move(Server& server, ThreadCtx& self, Ring& ring, Client& client,
                          ScatterArenaPool& pool) {
#if TOMO_SPLIT_BUILD  // no FLIP drain in the default build: always allowed
    if (!server.flip_blocked_dispatch_allowed(self.id())) return false;
#endif
    return blocking_resume_move_impl<false>(server, self, ring, client, pool);
}

bool blocking_resume_move_iofused(Server& server, ThreadCtx& self, Ring& ring, Client& client,
                                  ScatterArenaPool& pool) {
    return blocking_resume_move_impl<true>(server, self, ring, client, pool);
}

bool blocking_cancel_client(Server& server, ThreadCtx& self, Ring& ring, Client& client) {
    bool finished_here = false;
    if (!client.blocked()) return false;
    for (uint64_t id = client.rob().flush_id(), end = client.rob().dispatch_id(); id != end; id++) {
        Op& op = client.rob().at(id);
        BlockingState* state = op.blocking_state();
        if (!state) continue;  // a transferred move completes through the ordinary scatter path
        state->cancel_requested.store(true, std::memory_order_release);
        BlockingPhase phase = state->phase.load(std::memory_order_acquire);
        bool owners[kMaxThreads] = {};
        for (const BlockingKey& key : state->keys) {
            Shard& shard = server.shard(key.shard);
            if (!shard.has_blocking_waiters()) continue;
            shard.set_blocking_dirty();
            owners[server.worker_of_shard(key.shard)] = true;
        }
        for (uint32_t tid = 0; tid < server.nthreads(); tid++)
            if (owners[tid]) server.thread(tid).wake_if_parked(ring, self.sig());
        // MoveRequested is handed exclusively to this IO after the requesting owner dropped its
        // final Task reference. It may have no registry alias to trigger an owner cleanup pass.
        if ((phase == BlockingPhase::MoveRequested || phase == BlockingPhase::RemapRequested) &&
            state->active_tasks.load(std::memory_order_acquire) == 0 &&
            state->phase.compare_exchange_strong(phase, BlockingPhase::Cancelled,
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {
            blocking_finish_cancelled(*state, nullptr, nullptr);
            finished_here = true;
        }
    }
    return finished_here;
}

bool blocking_request_unblock(Client& client, bool error_flavor) {
    if (!client.blocked()) return false;
    bool any = false;
    for (uint64_t id = client.rob().flush_id(), end = client.rob().dispatch_id(); id != end; id++) {
        BlockingState* state = client.rob().at(id).blocking_state();
        if (!state) continue;
        state->unblock_reply.store(error_flavor ? 2 : 1, std::memory_order_release);
        any = true;
    }
    return any;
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
    // reply. Completions that executed nothing (timeout, unblock, probe errors) keep this check.
    if (!state->acl_checked) acl_recheck_blocking(client, op, thread);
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
    if (state->counted.exchange(false, std::memory_order_acq_rel))
        server.blocking_client_unparked();
    blocking_unlink_count(*state);
    op.detach_blocking_state();
    blocking_state_release(state);
}

void blocking_scatter_retire(Server& server, Client& client, ScatterState& state) {
    BlockingState* block = state.blocking_origin;
    if (!block) return;
    // A refused destination leaves the source unchanged. Retiring the attempted
    // move is the point at which its successor may try that same ready element.
    if (blocking_is_move(block->kind)) {
        ThreadCtx& sender = server.thread(client.ifid_thread());
        for (const auto& key : block->keys) {
            auto& shard = server.shard(key.shard);
            if (!shard.has_blocking_waiters()) continue;
            shard.set_blocking_dirty();
            if (Ring* ring = sender.ring())
                server.thread(server.worker_of_shard(key.shard))
                    .wake_if_parked(*ring, sender.sig());
        }
    }
    // blocking_resume_move_impl checked the live ACL immediately before this scatter executed.
    client.set_blocked(false);
    // The OTHER exit of the same parked lifetime: blocking_resume_move() converted this op from a
    // blocking state to a move scatter IN PLACE, reusing the ROB slot and inheriting the Blocking
    // claim rather than taking a Scatter one. So the release is Blocking here too -- one acquire
    // at dispatch, one release through whichever of the two retire paths runs.
    if (!client.barrier_release(BarrierOwner::Blocking)) server.note_barrier_release_held();
    if (block->counted.exchange(false, std::memory_order_acq_rel))
        server.blocking_client_unparked();
    blocking_unlink_count(*block);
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
           phase == BlockingPhase::Completed || phase == BlockingPhase::Cancelled;
}

bool blocking_wants_dispatch(const Op& op) { return stream_xread_has_block_option(op); }

}  // namespace tomo
