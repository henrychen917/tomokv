// Strict ExLoop members: the IOP write gate, polling form (STRICT5POLL; the strict build's only
// write gate since strict5adopt, which deleted the park-and-wake gate, strict_iop.inc, and kept
// its entry points, so ex_loop.h and ex_execute.inc only include this file).
//
// IO dispatches as before and attaches the pipeline's ordering information (ord_prev: the
// previous unretired NB write, none when it was already performed, OPT-a). The owner that
// applies an NB write publishes the pipeline's progress (Client::strict_progress_, one exchange
// per applied write, order::wake_successor; no message). Every owner task enters
// strict_gate_or_park() before it installs anything, with the park-and-wake gate's fast path,
// predicate G (the predecessor performed: applied with ord_x <= M, or retired), DEBUG holds and
// R6 rule (an older same-key task of the connection deferred on this owner). A task that must
// wait is DEFERRED in an owner-local FIFO of its connection: one chain per (connection, owner),
// ascending op id. Deferral writes nothing shared.
//
// The poll. Each pass, at ex-loop entry (service_atomic_deferred), the owner evaluates the head
// of every chain (one progress word per connection with deferred work). Runnable heads, and the
// runnable entries behind them, are unlinked and dispatched together through exec_batch: the
// same batched path (owner prefetch, weave, coalesced completion notices, one size publication
// and cleanup per batch) the pass uses for its inbox tasks. A chain that released work is
// evaluated again after its batch has executed, so a connection's next write deferred on this
// owner runs in the same pass (within-pass chaining). While a snapshot is in progress the
// released tasks go through the snapshot scheduler one at a time (R7), as before.
//
// Sleeping. No message is pushed to a busy owner. An owner about to sleep with deferred work
// registers on each such connection (its bit in strict_sleepers_, then the flag bit of the
// progress word, both RMWs) and on M for a head whose predecessor is applied above M, then
// re-checks every head with SC loads. The completer's progress exchange returns the flag (same word:
// either the sleeper's re-check sees the progress or the completer sees the flag), the IO's
// post-drain backstop (flush -> SC fence -> flag) covers predecessors that retire before their
// progress is published or complete where no progress hook runs, and the M publisher rings M
// waiters (N3). Those ring only the registered sleepers.
//
// Why the head is enough (no DEBUG hold armed): the head H is the connection's oldest deferred
// task on this owner, so it is never R6-blocked. If H fails G, its predecessor is not performed.
// Every younger NB write's predecessor chain passes through H (IOP performs a pipeline's NB writes
// in program order; barrier writes are dispatched only after older ops retire), so none of them
// passes G, and every younger R6 follower still has its older same-key task deferred. With a
// DEBUG hold armed a held head can hide a runnable entry, so the poll walks the whole chain.
#if TOMO_STRICT_BUILD
static constexpr uint32_t kStrictNone = UINT32_MAX;
static constexpr uint32_t kStrictKeyFilter = 4096;  // R6 pre-filter counters (power of two)
struct StrictEntry {
    Task task;
    uint64_t parked_us = 0;
    uint64_t key_hash = 0;                              // a point task's one key hash (R6 filter)
    uint32_t chain = kStrictNone;
    uint32_t prev = kStrictNone, next = kStrictNone;    // chain FIFO, ascending op id
    uint32_t older = kStrictNone, newer = kStrictNone;  // owner-wide deferral order (diagnostics)
    uint32_t generation = 0;
    bool live = false;
    bool point = false;  // names exactly one key, key_hash (no scatter, not a local multi-key op)
};
struct StrictChain {
    Client* client = nullptr;  // pinned: a deferred task keeps its op in flight
    uint64_t client_id = 0;
    uint32_t head = kStrictNone, tail = kStrictNone, size = 0;
    uint32_t prev = kStrictNone, next = kStrictNone;  // live chains, creation order
    bool live = false;
    bool registered = false;  // this owner's bit is set in client->strict_sleepers()
    bool repoll = false;      // released work this round: evaluate again after the batch
};
struct StrictState {
    std::vector<StrictEntry> entries;
    std::vector<StrictChain> chains;
    std::vector<uint32_t> free_entries, free_chains;
    std::vector<uint32_t> repoll, repoll_next;  // chains to evaluate again after a batch
    std::vector<uint32_t> table;  // connection -> chain + 1: open addressing, backward-shift erase
    uint32_t table_used = 0;
    uint32_t first = kStrictNone, last = kStrictNone;    // live chains
    uint32_t oldest = kStrictNone, newest = kStrictNone; // deferral order
    size_t count = 0;                                    // deferred tasks
    // R6 pre-filter: deferred point tasks per key-hash bucket, and the deferred tasks whose keys
    // are not one hashed key (scatter, MULTI, local multi-key). A point task finding its bucket
    // empty and nothing opaque deferred has no same-key predecessor here.
    std::array<uint32_t, kStrictKeyFilter> key_filter{};
    uint32_t opaque = 0;
    uint32_t registered = 0;  // chains registered as a sleeper
    uint32_t reported = kStrictNone, reported_generation = 0;  // task named by diagnostics
#ifdef TOMO_CORE_CONCURRENCY_TEST
    uint64_t probes = 0;  // predicate evaluations by the poll
#endif
    StrictState() {
        // The first deferral preallocates; later deferrals and releases reuse these pools.
        entries.reserve(1024); chains.reserve(1024); free_entries.reserve(1024);
        free_chains.reserve(1024); repoll.reserve(1024); repoll_next.reserve(1024);
        table.assign(1024, 0);
    }
};
// The 32-byte strict executor tail (the park-and-wake gate's size); the index is allocated on the
// first deferral.
std::unique_ptr<StrictState> strict_state_;
int64_t strict_diag_next_ms_ = 0;
bool strict_frozen_wake_ = false;
bool strict_servicing_ = false;  // the poll is not reentrant (a nested call leaves it to the outer)
uint8_t strict_reserved_[2]{};
uint32_t strict_gated_ = 0;  // deferred tasks on this owner: the gate's owner-local fast test
std::atomic<bool> strict_wake_{false};
#ifdef TOMO_CORE_CONCURRENCY_TEST
inline static void (*test_strict_after_gate_)() = nullptr;
// Gate instrumentation: fast passes, and gate-entry reads of an Op's strict tail.
inline static std::atomic<uint64_t> test_strict_fast_passes_{0};
inline static std::atomic<uint64_t> test_strict_tail_loads_{0};
struct StrictAllocScope {
    StrictAllocScope() { ++order::test_strict_alloc_scope; }
    ~StrictAllocScope() { --order::test_strict_alloc_scope; }
};
#define TOMO_STRICT_TAIL_LOAD() test_strict_tail_loads_.fetch_add(1, std::memory_order_relaxed)
#define TOMO_STRICT_ALLOC_SCOPE() StrictAllocScope strict_alloc_scope_guard
#else
#define TOMO_STRICT_TAIL_LOAD() ((void)0)
#define TOMO_STRICT_ALLOC_SCOPE() ((void)0)
#endif
bool strict_has_gated() const { return strict_gated_ != 0; }
// The tasks for_each_task_key names by (op.hash, routed key) alone: no scatter (which also
// excludes tagged MULTI tasks) and not a local multi-key execution.
static bool strict_point_task(const Task& task, const Op& op) { return !task.scatter && !op.local_xshard(); }
static bool strict_may_gate(const Op& op) {
    // NB is assigned only to Write and non-RO ScriptRoute specs (order::is_nb_write).
    return op.spec && (op.spec->flags & (CmdFlags::Write | CmdFlags::ScriptRoute));
}
bool strict_reported_live() const {
    const auto& st = *strict_state_;
    return st.reported != kStrictNone && st.entries[st.reported].live &&
           st.entries[st.reported].generation == st.reported_generation;
}
void strict_parked_snapshot(bool force = false) {
    // The owner clock is already sampled once per pass. Diagnostics name the oldest deferred
    // task on their own cadence; forced only when the set gains its first task or loses it.
    if (!force && cached_now_ms_ < strict_diag_next_ms_) return;
    strict_diag_next_ms_ = cached_now_ms_ + 1000;
    if (!strict_gated_) srv_->strict_iop().parked(self_->id(), 0);
    else {
        auto& st = *strict_state_;
        const auto& entry = st.entries[st.oldest];
        st.reported = st.oldest; st.reported_generation = entry.generation;
        const auto& op = entry.task.client->rob().at(entry.task.op_id);
        srv_->strict_iop().parked(self_->id(), st.count, entry.task.client->id(), entry.task.op_id,
                                 uint32_t(entry.parked_us), op.spec ? op.spec->name : "none");
    }
    srv_->strict_iop().watchdog(self_->id());
}

// ---- chain table: connection -> its chain on this owner (owner-local) ----
static uint64_t strict_mix(uint64_t client) {
    uint64_t h = client * 0x9e3779b97f4a7c15ull;
    h ^= h >> 29; h *= 0xbf58476d1ce4e5b9ull;
    return h ^ (h >> 32);
}
uint32_t strict_chain_find(const Client& client) const {
    if (!strict_state_) return kStrictNone;
    const auto& st = *strict_state_;
    if (!st.table_used) return kStrictNone;
    const size_t mask = st.table.size() - 1;
    for (size_t i = strict_mix(client.id()) & mask;; i = (i + 1) & mask) {
        const uint32_t entry = st.table[i];
        if (!entry) return kStrictNone;
        if (st.chains[entry - 1].client == &client) return entry - 1;
    }
}
void strict_table_place(uint32_t c) {
    auto& st = *strict_state_;
    const size_t mask = st.table.size() - 1;
    size_t i = strict_mix(st.chains[c].client_id) & mask;
    while (st.table[i]) i = (i + 1) & mask;
    st.table[i] = c + 1; ++st.table_used;
}
void strict_table_insert(uint32_t c) {
    auto& st = *strict_state_;
    if ((st.table_used + 1) * 2 > st.table.size()) {  // growth only past the high-water mark
        std::vector<uint32_t> old(st.table.size() * 2, 0);
        old.swap(st.table); st.table_used = 0;
        for (const uint32_t entry : old) if (entry) strict_table_place(entry - 1);
    }
    strict_table_place(c);
}
void strict_table_erase(uint32_t c) {
    auto& st = *strict_state_;
    const size_t mask = st.table.size() - 1;
    size_t i = strict_mix(st.chains[c].client_id) & mask;
    while (st.table[i] != c + 1) i = (i + 1) & mask;
    // Backward-shift deletion keeps every probe chain unbroken without tombstones.
    for (size_t j = i;;) {
        j = (j + 1) & mask;
        const uint32_t entry = st.table[j];
        if (!entry) break;
        const size_t home = strict_mix(st.chains[entry - 1].client_id) & mask;
        if (((j - home) & mask) >= ((j - i) & mask)) { st.table[i] = entry; i = j; }
    }
    st.table[i] = 0; --st.table_used;
}
uint32_t strict_chain_open(Client& client) {
    uint32_t c = strict_chain_find(client);
    if (c != kStrictNone) return c;
    auto& st = *strict_state_;
    if (!st.free_chains.empty()) { c = st.free_chains.back(); st.free_chains.pop_back(); }
    else { c = uint32_t(st.chains.size()); st.chains.emplace_back(); }
    auto& chain = st.chains[c];
    chain = StrictChain{};
    chain.client = &client; chain.client_id = client.id(); chain.live = true;
    chain.prev = st.last;
    if (st.last != kStrictNone) st.chains[st.last].next = c; else st.first = c;
    st.last = c;
    strict_table_insert(c);
    return c;
}
// Clears this owner's sleeper bit on the chain's connection. A stale bit (or a stale progress
// flag) costs at most one spurious ring, never a lost one.
void strict_unregister_chain(StrictChain& chain) {
    if (!chain.registered) return;
    chain.client->strict_sleepers(self_->id() / 64).fetch_and(~(uint64_t{1} << (self_->id() % 64)),
                                                             order::release);
    chain.registered = false; --strict_state_->registered;
}
void strict_unregister_sleeps() {
    auto& st = *strict_state_;
    for (uint32_t c = st.first; c != kStrictNone && st.registered; c = st.chains[c].next)
        strict_unregister_chain(st.chains[c]);
}
void strict_chain_close(uint32_t c) {
    auto& st = *strict_state_;
    strict_unregister_chain(st.chains[c]);
    strict_table_erase(c);
    auto& chain = st.chains[c];
    if (chain.prev != kStrictNone) st.chains[chain.prev].next = chain.next; else st.first = chain.next;
    if (chain.next != kStrictNone) st.chains[chain.next].prev = chain.prev; else st.last = chain.prev;
    chain.live = false; chain.client = nullptr; chain.head = chain.tail = kStrictNone;
    st.free_chains.push_back(c);
}

// ---- entries ----
// Inserts task into chain c at its op-id position (equal ids keep arrival order). Arrivals are
// almost always the youngest, so the walk starts at the tail.
uint32_t strict_new_entry(const Task& task, uint32_t c, uint64_t now, bool point, uint64_t hash) {
    auto& st = *strict_state_;
    uint32_t e;
    if (!st.free_entries.empty()) { e = st.free_entries.back(); st.free_entries.pop_back(); }
    else { e = uint32_t(st.entries.size()); st.entries.emplace_back(); }
    auto& node = st.entries[e];
    const uint32_t generation = node.generation + 1;
    node = StrictEntry{};
    node.task = task; node.parked_us = now; node.key_hash = hash; node.chain = c;
    node.generation = generation; node.live = true; node.point = point;
    if (point) ++st.key_filter[hash & (kStrictKeyFilter - 1)]; else ++st.opaque;
    auto& chain = st.chains[c];
    uint32_t after = chain.tail;
    while (after != kStrictNone && st.entries[after].task.op_id > task.op_id) after = st.entries[after].prev;
    node.prev = after;
    node.next = after == kStrictNone ? chain.head : st.entries[after].next;
    if (node.prev != kStrictNone) st.entries[node.prev].next = e; else chain.head = e;
    if (node.next != kStrictNone) st.entries[node.next].prev = e; else chain.tail = e;
    ++chain.size;
    node.older = st.newest;
    if (st.newest != kStrictNone) st.entries[st.newest].newer = e; else st.oldest = e;
    st.newest = e;
    ++st.count; ++strict_gated_;
    return e;
}
// Unlinks e from its chain (an emptied chain is closed by the poll) and the deferral order.
void strict_drop_entry(uint32_t e) {
    auto& st = *strict_state_;
    auto& node = st.entries[e];
    auto& chain = st.chains[node.chain];
    if (node.prev != kStrictNone) st.entries[node.prev].next = node.next; else chain.head = node.next;
    if (node.next != kStrictNone) st.entries[node.next].prev = node.prev; else chain.tail = node.prev;
    --chain.size;
    if (node.older != kStrictNone) st.entries[node.older].newer = node.newer; else st.oldest = node.newer;
    if (node.newer != kStrictNone) st.entries[node.newer].older = node.older; else st.newest = node.older;
    if (node.point) --st.key_filter[node.key_hash & (kStrictKeyFilter - 1)]; else --st.opaque;
    node.live = false;
    node.chain = node.prev = node.next = node.older = node.newer = kStrictNone;
    st.free_entries.push_back(e);
    --st.count; --strict_gated_;
}

// ---- the predicate ----
// G: the predecessor is performed. Read from the pipeline's progress word: a younger NB write
// applied (IOP: the predecessor was performed before it passed its own G), or the predecessor
// itself applied with ord_x <= M; otherwise the predecessor retired (rule R: performed). Pure:
// it arms nothing (a busy owner just polls again; only an owner about to sleep registers).
// *target: the X of a predecessor applied above M. Loads are SC for the pre-sleep handshake. An
// ord_x read from a slot already reused can only belong to a retired predecessor (performed).
bool strict_gate_ready(const Task& task, const Op& op, uint64_t* target) {
    if (!(op.ord_flags & order::NB) || op.ord_prev == order::none) return true;
#if defined(TOMO_STRICT3_NO_GATE) || defined(TOMO_STRICT3_GATE_AT_DECISION)
    return true;
#endif
    auto& client = *task.client;
    const uint64_t prev = op.ord_prev;
    const uint64_t applied = client.strict_progress().load(std::memory_order_seq_cst) >> 1;
    if (applied > prev + 1) return true;  // a younger NB write of this pipeline was applied
    auto& rob = client.rob();
    if (applied == prev + 1) {
        const auto x = rob.at(prev).ord_x.load(std::memory_order_seq_cst);
#ifdef TOMO_STRICT3_GATE_APPLIED_ONLY
        (void)x;
        return true;
#else
        if (!x || srv_->atomic_snapshot() >= x) return true;
        if (rob.strict_flush_id() > prev) return true;
        if (target) *target = x;
        return false;
#endif
    }
    // Not published as applied: retired, or completed at a Done site without the progress hook
    // (then retirement publishes it), or not applied yet.
    return rob.strict_flush_id() > prev;
}
bool strict_gate_ready(const Task& task, uint64_t* target = nullptr) {
    if (!task.client) return true;
    return strict_gate_ready(task, task.client->rob().at(task.op_id), target);
}

// R6: an older same-key task of this connection deferred on this owner. Only the connection's
// own chain is visited, and only its entries older than the task (ascending op id).
uint32_t strict_held_predecessor(const Task& task, Op& op, int32_t shard) {
    if (!strict_gated_) return kStrictNone;
    auto& st = *strict_state_;
    // O(1) pre-filter. Same key implies same hash, so a point task whose hash bucket holds no
    // deferred point task, on an owner with nothing opaque deferred, has no same-key predecessor.
    const bool point = strict_point_task(task, op);
    if (point && !st.opaque && !st.key_filter[op.hash & (kStrictKeyFilter - 1)]) return kStrictNone;
    const uint32_t c = strict_chain_find(*task.client);
    if (c == kStrictNone) return kStrictNone;
    auto& rob = task.client->rob();
    for (uint32_t e = st.chains[c].head; e != kStrictNone; e = st.entries[e].next) {
        const auto& entry = st.entries[e];
        if (entry.task.op_id >= task.op_id) break;
        if (point && entry.point && entry.key_hash != op.hash) continue;  // distinct keys
        if (xshard_tasks_share_key(entry.task, rob.at(entry.task.op_id), task, op, shard)) return e;
    }
    return kStrictNone;
}
// gate=false skips only G (an op-level, monotone predicate already witnessed on this owner).
// DEBUG holds and same-key predecessors are per task and remain.
bool strict_task_waits(const Task& task, Op& op, uint64_t* target, bool gate) {
    const auto shard = task_shard(task);
    if (shard < 0) return false;
    auto& iop = srv_->strict_iop();
    if (iop.holds_armed() && iop.held(task.client->id(), shard)) return true;
    if (gate && !strict_gate_ready(task, op, target)) return true;
    return strict_held_predecessor(task, op, shard) != kStrictNone;
}
// F8: GatePassed is an NB write's per-owner witness; no other task records one.
void strict_admitted(Op& op) {
    if (!(op.ord_flags & order::NB)) return;
#ifdef TOMO_CORE_CONCURRENCY_TEST
    if (test_strict_after_gate_) test_strict_after_gate_();
#endif
    // IO's publication flags stay immutable; the witness is an atomic per-owner bit.
    op.ord_gate_owners[self_->id() / 64].fetch_or(uint64_t{1} << (self_->id() % 64), order::relaxed);
}
bool strict_passed_here(const Op& op) const {
    return op.ord_gate_owners[self_->id() / 64].load(order::relaxed) &
           (uint64_t{1} << (self_->id() % 64));
}
// An entry whose op still owes G on this owner (an NB write that has not passed it here).
bool strict_entry_owes_gate(uint32_t e) const {
    const Task& task = strict_state_->entries[e].task;
    const Op& op = task.client->rob().at(task.op_id);
    return strict_may_gate(op) && (op.ord_flags & order::NB) && !strict_passed_here(op);
}
// Can deferred entry e run now: DEBUG holds, G (unless this owner already witnessed it) and R6
// against the older entries still deferred in the same chain (none for a head).
bool strict_entry_waits(uint32_t e, uint64_t* target) {
    auto& st = *strict_state_;
    const auto& entry = st.entries[e];
    const Task& task = entry.task;
    Op& op = task.client->rob().at(task.op_id);
    const auto shard = task_shard(task);
    if (shard < 0) return false;
    auto& iop = srv_->strict_iop();
    if (iop.holds_armed() && iop.held(task.client->id(), shard)) return true;
    if (strict_entry_owes_gate(e) && !strict_gate_ready(task, op, target)) return true;
    for (uint32_t o = st.chains[entry.chain].head; o != e; o = st.entries[o].next) {
        const auto& older = st.entries[o];
        if (older.task.op_id >= task.op_id) break;
        if (entry.point && older.point && older.key_hash != entry.key_hash) continue;
        if (xshard_tasks_share_key(older.task, task.client->rob().at(older.task.op_id), task, op, shard))
            return true;
    }
    return false;
}

// ---- the gate ----
// Defers task on this owner. Owner-local only: the poll re-evaluates it every pass.
bool strict_defer(const Task& task, Op& op) {
    {
        TOMO_STRICT_ALLOC_SCOPE();
        if (!strict_state_) strict_state_ = std::make_unique<StrictState>();
        strict_new_entry(task, strict_chain_open(*task.client), order::clock_us(),
                         strict_point_task(task, op), op.hash);
    }
    auto& iop = srv_->strict_iop();
    iop.note(self_->id(), order::Counter::GateParks);
    // A first deferred task publishes its diagnostic record before the count.
    if (strict_state_->count == 1) strict_parked_snapshot(true);
    else {
        iop.gated(self_->id(), strict_state_->count);
        strict_parked_snapshot();
    }
    return true;
}
// Owner with deferred tasks or an armed DEBUG hold: holds, G and R6 for every task.
[[gnu::noinline]] bool strict_gate_slow(const Task& task) {
    Op& op = task.client->rob().at(task.op_id);
    bool nb = false;
    if (strict_may_gate(op)) { TOMO_STRICT_TAIL_LOAD(); nb = op.ord_flags & order::NB; }
#ifdef TOMO_STRICT3FIX_NC_BYPASS
    // negative-control: an NB write executes without G and without its witness.
    if (nb) return false;
#endif
    // Re-entry through the snapshot/execute wrappers, a retry, or a sibling fragment on
    // this owner neither re-evaluates nor recounts G once this owner recorded its witness.
    // Each task still honours holds and its own same-key predecessors.
    const bool gate = nb && !strict_passed_here(op);
    if (gate) srv_->strict_iop().note(self_->id(), order::Counter::GateChecks);
    if (!strict_task_waits(task, op, nullptr, gate)) {
        if (gate) strict_admitted(op);
        return false;
    }
    return strict_defer(task, op);
}
// The gate entry for every owner task, before tagged MULTI, claims, candidates, tickets or
// ordinary mutation. true: the task was deferred (the poll runs it).
bool strict_gate_or_park(const Task& task) {
    if (!task.client) return false;
    if (__builtin_expect(strict_gated_ || srv_->strict_iop().holds_armed(), false))
        return strict_gate_slow(task);
    // Nothing is deferred here: no same-key predecessor can be (R6), so only G remains.
    Op& op = task.client->rob().at(task.op_id);
    if (__builtin_expect(!strict_may_gate(op), true)) {
#ifdef TOMO_CORE_CONCURRENCY_TEST
        test_strict_fast_passes_.fetch_add(1, std::memory_order_relaxed);
#endif
        return false;  // a read: the Op's strict tail is not loaded
    }
    TOMO_STRICT_TAIL_LOAD();
    if (!(op.ord_flags & order::NB)) return false;  // barrier/IO-classified write: no G, no witness
#ifdef TOMO_STRICT3FIX_NC_BYPASS
    return false;  // negative-control: an NB write executes without G and without its witness
#endif
    if (strict_passed_here(op)) return false;
    srv_->strict_iop().note(self_->id(), order::Counter::GateChecks);
    // OPT-a elided the predecessor, or it is already performed: minimal work.
    if (op.ord_prev == order::none || strict_gate_ready(task, op, nullptr)) {
        strict_admitted(op);
        return false;
    }
    return strict_defer(task, op);
}

// ---- the poll ----
// Releases entry e (which may run now): unlinks it and records its G witness and wait sample.
Task strict_release(uint32_t e, uint64_t& now) {
    auto& st = *strict_state_;
    const Task task = st.entries[e].task;
    const uint64_t parked = st.entries[e].parked_us;
    {
        TOMO_STRICT_ALLOC_SCOPE();
        strict_drop_entry(e);
    }
    Op& op = task.client->rob().at(task.op_id);
    if (strict_may_gate(op)) strict_admitted(op);
    if (!now) now = order::clock_us();  // one timestamp per poll
    srv_->strict_iop().note_wait(self_->id(), now > parked ? now - parked : 0);
    return task;
}
// Moves chain c's runnable prefix into batch[n..cap): the head, then each following entry that
// may run once the entries before it have run. An entry that owes G stops the walk behind an NB
// write taken in this round: its predecessor is at or after that write, which has not executed.
// true: the chain released work (evaluate it again after the batch).
bool strict_take_runnable(uint32_t c, Task* batch, uint32_t& n, uint32_t cap, uint64_t& now,
                          uint64_t& polls, bool holds) {
    auto& st = *strict_state_;
    bool took = false, nb_taken = false;
    for (uint32_t e = st.chains[c].head; e != kStrictNone && n < cap;) {
        const uint32_t next = st.entries[e].next;
        const bool owes = strict_entry_owes_gate(e);
        if (owes && nb_taken) break;
        ++polls;
#ifdef TOMO_CORE_CONCURRENCY_TEST
        ++st.probes;
#endif
#ifdef TOMO_STRICT5POLL_NC_EARLY_RELEASE
        // negative-control: the poll releases a deferred task without its predecessor's predicate.
        const bool waits = false;
#else
        const bool waits = strict_entry_waits(e, nullptr);
#endif
        if (waits) {
            if (!holds) break;  // the head must wait: nothing behind it may run (header)
            e = next;           // DEBUG hold: a held entry can hide a runnable one
            continue;
        }
        const Task task = strict_release(e, now);
        const Op& op = task.client->rob().at(task.op_id);
        nb_taken |= strict_may_gate(op) && (op.ord_flags & order::NB);
        std::construct_at(&batch[n++], task);
        took = true;
        e = next;
    }
    return took;
}
// The batched poll: every chain's runnable prefix rides exec_batch, the pass's batched
// dispatch path. Chains that released work are evaluated again after their batch executed
// (within-pass chaining) until no chain releases anything.
template <bool IofusedPrivateQueue = false>
uint32_t strict_poll_batched(uint64_t& now, uint64_t& polls) {
    static_assert(std::is_trivially_copyable_v<Task> && std::is_trivially_destructible_v<Task>);
    alignas(Task) std::byte storage[sizeof(Task) * kExecBatch];
    auto& batch = *reinterpret_cast<Task(*)[kExecBatch]>(storage);
    auto& st = *strict_state_;
    const bool holds = srv_->strict_iop().holds_armed();
    uint32_t n = 0, work = 0;
    auto flush = [&] {
        if (!n) return;
        const uint32_t ran = n;
        n = 0;
        exec_batch<IofusedPrivateQueue>(batch, ran);
        work += ran;
    };
    auto visit = [&](uint32_t c) {
        auto& chain = st.chains[c];
        if (!chain.live) return;
        while (strict_take_runnable(c, batch, n, kExecBatch, now, polls, holds)) {
            if (!st.chains[c].repoll && st.chains[c].size) {
                st.chains[c].repoll = true;
                TOMO_STRICT_ALLOC_SCOPE();
                st.repoll_next.push_back(c);
            }
            if (n < kExecBatch) break;
            flush();  // a full batch: run it, then continue with this chain
        }
        if (!st.chains[c].size) {
            TOMO_STRICT_ALLOC_SCOPE();
            strict_chain_close(c);  // execution only appends chains: closing c is safe here
        }
    };
    // First round: every chain, in creation order. Execution only appends chains, so the
    // successor index stays valid across a flush.
    for (uint32_t c = st.first; c != kStrictNone;) {
        const uint32_t next = st.chains[c].next;
        visit(c);
        c = next;
    }
    flush();
    // Within-pass chaining: chains that released work, until none releases anything.
    while (!st.repoll_next.empty()) {
        st.repoll.swap(st.repoll_next);
        st.repoll_next.clear();
        for (const uint32_t c : st.repoll) {
            if (!st.chains[c].live || !st.chains[c].repoll) continue;
            st.chains[c].repoll = false;
            visit(c);
        }
        flush();
    }
    return work;
}
// While a snapshot is in progress, released tasks honour the freeze and pre-image capture
// through the snapshot scheduler, one at a time (R7).
template <bool IofusedPrivateQueue = false>
uint32_t strict_poll_snapshot(uint64_t& now, uint64_t& polls) {
    auto& st = *strict_state_;
    const bool holds = srv_->strict_iop().holds_armed();
    uint32_t work = 0;
    for (uint32_t c = st.first; c != kStrictNone;) {
        for (uint32_t e = st.chains[c].head; e != kStrictNone;) {
            ++polls;
#ifdef TOMO_CORE_CONCURRENCY_TEST
            ++st.probes;
#endif
#ifdef TOMO_STRICT5POLL_NC_EARLY_RELEASE
            const bool waits = false;  // negative-control (see strict_take_runnable)
#else
            const bool waits = strict_entry_waits(e, nullptr);
#endif
            if (waits) {
                if (!holds) break;
                e = st.entries[e].next;
                continue;
            }
            const Task task = strict_release(e, now);
            const bool complete = execute_snapshot_task<IofusedPrivateQueue>(task, true);
            if (!complete) xshard_retries_.push_back(task);
            ++work;
            e = st.chains[c].head;  // execution may have deferred again: start from the head
        }
        const uint32_t next = st.chains[c].next;  // execution only appends chains
        if (!st.chains[c].size) {
            TOMO_STRICT_ALLOC_SCOPE();
            strict_chain_close(c);
        }
        c = next;
    }
    return work;
}
// Every pass: one progress word per connection with deferred work. Busy owners receive no
// messages; the doorbell is rung only for an owner that registered before sleeping (and by M
// for the blocking serves armed on it, and by DEBUG hold releases).
template <bool IofusedPrivateQueue = false>
uint32_t strict_service_held() {
    strict_parked_snapshot();
    // Consume the doorbell while frozen, retaining its work in owner state.
    // Freeze completion already wakes the owner; a true doorbell must not spin it.
    if (snapshot_blocks_tasks()) { strict_suspend_wake(); return 0; }
    bool woke = strict_frozen_wake_;
    strict_frozen_wake_ = false;
    if (strict_wake_.load(std::memory_order_relaxed)) woke |= strict_wake_.exchange(false, order::sc);
    uint32_t work = 0;
    if (woke && srv_->blocking_waiters())
        work += blocking_owner_cycle(*srv_, *self_, ring_, cached_now_ms_, false);
    if (!strict_gated_ || strict_servicing_) return work;
    auto& st = *strict_state_;
    if (st.registered) strict_unregister_sleeps();  // awake: a busy owner takes no messages
    strict_servicing_ = true;
    uint64_t now = 0, polls = 0;
    if (__builtin_expect(snapshot_owner_state_ != SnapshotOwnerState::None, false))
        work += strict_poll_snapshot<IofusedPrivateQueue>(now, polls);
    else
        work += strict_poll_batched<IofusedPrivateQueue>(now, polls);
    strict_servicing_ = false;
    auto& iop = srv_->strict_iop();
    iop.note_n(self_->id(), order::Counter::GatePolls, polls);
    // One O(1) check per poll keeps the named oldest task current.
    if (st.count && !strict_reported_live()) strict_parked_snapshot(true);
    iop.gated(self_->id(), st.count);
    return work;
}

// ---- sleeping ----
void strict_bind_sleeper() {
    srv_->strict_iop().bind_sleeper(self_->id(), [](void* loop) {
        return static_cast<ExLoopT*>(loop)->strict_prepare_sleep();
    }, this);
}
// Iop::prepare_park calls this on the owner's park path, after arm_blocked. The owner registers
// on every connection it holds deferred work for (its sleeper bit, then the progress word's
// flag: SC RMWs) and, for a head whose predecessor is applied above M, on M (MWaiters, N3),
// then re-checks every head with SC loads. Either the re-check sees the progress, the
// predecessor's retirement or M, or the completer's progress exchange sees the flag (same word), the
// IO's post-drain check sees it (SC fence), or the M publisher sees the M waiter; each rings
// the registered sleepers. true: a deferred task is runnable now (do not sleep).
bool strict_prepare_sleep() {
    if (!strict_gated_ || !strict_state_) return false;
    if (snapshot_blocks_tasks()) return false;  // frozen: freeze completion wakes the owner
    auto& st = *strict_state_;
    auto& iop = srv_->strict_iop();
#ifndef TOMO_STRICT5POLL_NC_NO_SLEEP_REGISTER
    const unsigned word = self_->id() / 64;
    const uint64_t me = uint64_t{1} << (self_->id() % 64);
    uint64_t registrations = 0;
    for (uint32_t c = st.first; c != kStrictNone; c = st.chains[c].next) {
        auto& chain = st.chains[c];
        if (!chain.size) continue;
        if (!chain.registered) {
            chain.client->strict_sleepers(word).fetch_or(me, order::sc);
            chain.registered = true; ++st.registered; ++registrations;
        }
        // Every sleep sets the flag again: a completer clears it when it rings.
        chain.client->strict_progress().fetch_or(1, order::sc);
    }
    iop.note_n(self_->id(), order::Counter::SleepRegistrations, registrations);
#endif
    const bool holds = iop.holds_armed();
    for (uint32_t c = st.first; c != kStrictNone; c = st.chains[c].next) {
        for (uint32_t e = st.chains[c].head; e != kStrictNone; e = st.entries[e].next) {
            uint64_t target = 0;
            if (!strict_entry_waits(e, &target)) return true;
#ifndef TOMO_STRICT5POLL_NC_NO_SLEEP_REGISTER
            // A refused arm means M already covers the target: runnable now.
            if (target && !srv_->strict_m_wait(self_->id(), target)) return true;
#endif
            if (!holds) break;  // only a DEBUG hold can hide a runnable entry behind the head
        }
    }
    return false;
}

// ---- reap and freezes ----
// Joined cleanup: IO owns the abandoned Ops/scatter states; the index owns only borrowed
// Task references, which must disappear before Client teardown.
void strict_reap_index() {
    if (!strict_state_) return;
    auto& st = *strict_state_;
    if (st.registered) strict_unregister_sleeps();
    st.entries.clear(); st.chains.clear(); st.free_entries.clear(); st.free_chains.clear();
    st.repoll.clear(); st.repoll_next.clear();
    std::fill(st.table.begin(), st.table.end(), 0u);
    st.table_used = 0; st.registered = 0;
    st.first = st.last = st.oldest = st.newest = st.reported = kStrictNone;
    st.count = 0; strict_gated_ = 0;
    st.key_filter.fill(0); st.opaque = 0;
}
void strict_suspend_wake() {
    strict_frozen_wake_ |= strict_wake_.exchange(false, order::sc);
    // A frozen owner runs nothing: it need not be rung for deferred work until it thaws.
    if (strict_state_ && strict_state_->registered) strict_unregister_sleeps();
}
#undef TOMO_STRICT_TAIL_LOAD
#undef TOMO_STRICT_ALLOC_SCOPE
#endif
