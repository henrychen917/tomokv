// CLIENT TRACKING receipts, key registrations and RESP2/RESP3 invalidation delivery.
// Each connection IO owns its key-to-client table and ClimonConn receipt maps;
// migration extracts/installs a connection's entries at the ownership commit edge.
// Dispatch (including EXEC preparation) records pending obligations; in-order
// retirement enrolls completed reads. A foreign write between execution and
// retirement must invalidate the pending result, while an earlier same-connection
// write cannot erase a later read's not-yet-enrolled completed registration.
// Executor/read-local helpers record observations in selected receipts; completion
// publication makes them available to IO retirement. Unselected ops return at the tag check.
// The synthetic NOTIFY_TRACKING class shares mutation capture with keyspace
// notifications, including expiry and eviction. A changed key goes to the IOs that
// hold it (tracking_route) and there to the clients that hold it. REDIRECT uses
// TrackingDeliver and process-unique IDs across owners, not foreign Client
// pointers. Remote transport has a queue mutex. An invalidation that cannot be
// recorded, sent or framed turns into a whole-cache invalidation
// (tracking_request_flush), so no allocation failure leaves a stale key behind.

#include "notify_batch.h"
#include "prefix_table.h"
#include "t_stream.h"
#include "../core/io_loop.h"

namespace tomo {

namespace {

// Only a flush raised by this connection's own retirement has a certified
// boundary before its reply. Remote/redirected deliveries use normal deferral.
// This check allocates nothing; tracking_emit_invalidation calls it for flushes.
[[gnu::noinline, gnu::cold]]
bool tracking_flush_before_reply(const WbEngine& wb, Client& client) {
    if (!wb.retiring(client)) return false;
    auto& rob = client.rob();
    // ROB publishes flush_id once per drain: earlier slots are already Free,
    // and the first remaining slot is the Op whose callback is running now.
    for (uint64_t id = rob.flush_id(), end = rob.dispatch_id(); id != end; ++id) {
        const Op& op = rob.at(id);
        if (op.state.load(std::memory_order_relaxed) == OpState::Free) continue;
        // Suppression discards this Op's segments; its push must stay OOB.
        // Redis 7.4 puts SYNC's push before +OK and ASYNC's afterward. EXEC's reply can carry
        // values read before its own change, so there the push follows the reply (as in Redis).
        return !op.reply_skip() && !op.has_multi_state() &&
               (op.argc() < 2 || !op.arg(1).eq_icase("async"));
    }
    std::abort();  // a live retirement must still name its current ROB slot
}

// The live membership: which IOs hold a key, by an enrolled result or by a read still in flight.
// An IO enters itself before the first such read can execute and leaves with the last. A writer
// looks its keys up after the change is visible. Both sides fence, so for every pair either the
// read returns the new value or the writer finds the IO. Exact, hence nothing to clear or age.
// One stripe per possible IO keeps concurrent registrations apart.
struct TrackRoutes {
    struct Hash {
        using is_transparent = void;
        size_t operator()(std::string_view key) const {
            return FlatStore::hash_key(Slice(key.data(), static_cast<uint32_t>(key.size())));
        }
    };
    struct alignas(64) Stripe {
        std::mutex mutex;
        std::atomic<size_t> live{0};  // keys.size(), so an unused stripe costs one load
        std::unordered_map<std::string, ClimonIoMask, Hash, std::equal_to<>> keys;
    };
    Stripe stripes[kMaxThreads];

    Stripe& stripe(std::string_view key) {
        return stripes[(Hash{}(key) >> 32) % std::size(stripes)];  // the maps use the low half
    }
    void enter(const std::string& key, uint32_t io) {
        auto& s = stripe(key);
        {
            std::lock_guard lock(s.mutex);
            s.keys[key].add(io);
            s.live.store(s.keys.size(), std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    void leave(std::string_view key, uint32_t io) {
        auto& s = stripe(key);
        std::lock_guard lock(s.mutex);
        const auto found = s.keys.find(key);
        if (found == s.keys.end()) std::abort();
        auto& word = found->second.words[ClimonIoMask::word(io)];
        word &= ~(uint64_t{1} << (io % 64));
        if (!found->second) s.keys.erase(found);
        s.live.store(s.keys.size(), std::memory_order_relaxed);
    }
    ClimonIoMask find(std::string_view key) {
        auto& s = stripe(key);
        if (!s.live.load(std::memory_order_relaxed)) return {};
        std::lock_guard lock(s.mutex);
        const auto found = s.keys.find(key);
        return found == s.keys.end() ? ClimonIoMask{} : found->second;
    }
};
TrackRoutes g_track_routes;

// Which IOs have a BCAST client for a prefix. A key that is looked up after a prefix was entered
// finds it; one looked up before was changed before the client had its reply.
PrefixTable<ClimonIoMask> g_track_prefixes;
void track_prefix_change(const std::string& prefix, uint32_t io, bool enter) {
    g_track_prefixes.change(prefix, [&](ClimonIoMask& ios) {
        if (enter)
            ios.add(io);
        else
            ios.words[ClimonIoMask::word(io)] &= ~(uint64_t{1} << (io % 64));
        return bool(ios);
    });
}
// Release certificates follow actual publication, never speculative fire points.
// A separate line avoids false sharing with the membership above.
alignas(64) std::atomic<uint64_t> g_tracking_clock{1};
void tracking_read_marker(Shard& shard, Op& op) { tracking_execute_read(shard, op); }

// Explicit BCAST prefixes cannot overlap; adding the implicit empty prefix later is Redis's
// exception, handled after validation below and with per-prefix delivery above.
bool track_prefix_overlaps(const std::string& a, const std::string& b) {
    const size_t shortest = std::min(a.size(), b.size());
    return std::memcmp(a.data(), b.data(), shortest) == 0;
}

// EVAL/EVALSHA/FCALL and their _RO forms: numkeys, then the declared KEYS. Dispatch owns any
// grammar error and its reply; an invalid count simply registers nothing here.
bool tracking_script_keys(const Op& op, uint32_t& count) {
    if (op.argc() < 3) return false;
    const Slice value = op.arg(2);
    if (!value.n) return false;
    uint64_t parsed = 0;
    for (uint32_t i = 0; i < value.n; ++i) {
        const uint8_t c = static_cast<uint8_t>(value.p[i]);
        if (c < '0' || c > '9') return false;
        parsed = parsed * 10 + (c - '0');
        if (parsed > op.argc() - 3) return false;
    }
    count = static_cast<uint32_t>(parsed);
    return true;
}

}  // namespace

ClimonIoMask tracking_route(Slice key) {
    std::atomic_thread_fence(std::memory_order_seq_cst);  // pairs with TrackRoutes::enter
    ClimonIoMask route = g_track_routes.find(key.sv());
    g_track_prefixes.visit(key.sv(), [&](size_t, const ClimonIoMask& ios) {
        for (uint32_t w = 0; w < std::size(route.words); ++w) route.words[w] |= ios.words[w];
        return true;
    });
    return route;
}

uint64_t tracking_clock_observe() { return g_tracking_clock.load(std::memory_order_acquire); }

uint64_t tracking_clock_commit() {
    const uint64_t stamp = g_tracking_clock.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (!stamp) std::abort();  // never reuse a certificate
    return stamp;
}

void tracking_observe_read(Shard& shard, Op& op) {
    if (!op.spec || op.spec->handler_notify != tracking_read_marker) return;
    auto& read = *static_cast<IoLoop::TrackingRead*>(const_cast<CommandSpec*>(op.spec));
    uint64_t stamp = tracking_clock_observe();
    const uint64_t epoch = shard.server()->atomic_snapshot();
    if (op.has_read_cut() && op.read_cut(epoch) < epoch) {
        // A pinned snapshot can precede execution. Certify only a world its cut includes.
        stamp = op.read_cut(epoch) >= read.dispatch_epoch ? read.dispatch_stamp : 0;
    }
    // STRICTFIX8 3(b): a unit seals its write certificate before its ticket draw (EXEC:
    // notify_tracking_commit precedes atomic_commit_group_cas) and M covers that ticket later, so
    // a read on a shard holding version records can resolve below a sealed write: its clock sample
    // would be newer than that write's certificate and suppress the write's invalidation (a stale
    // client cache). Such a read certifies no world (the conservative 0 above): every later
    // invalidation of its keys is delivered; a spurious one is allowed, a missed one is not.
    // strict13aof item 2: the default engine has the same window (the seal precedes the decision
    // CAS and the safe-watermark publication), so it applies the same rule.
    if (shard.store().atomic_has_records()) stamp = 0;
    // Each cell has exactly one writer. A shard without a key of this read has none.
    if (auto* cell = read.cell(shard.id())) cell->observed = std::min(cell->observed, stamp);
}

// Redis enrolls a blocking read when it parks and again when the woken command re-runs; the
// waking write invalidates the first enrolment. Here the woken reply is captured by the owner's
// readiness probe after that write (blocking_probe_key), so the probe certifies the enrolment.
// observed keeps the park-time minimum for the delivery decision. The owner is this shard's
// only writer, and the IO reads the slot only at retirement, after the reply's publication.
void tracking_observe_wake(Shard& shard, Op& op) {
    if (!op.spec || op.spec->handler_notify != tracking_read_marker) return;
    auto& read = *static_cast<IoLoop::TrackingRead*>(const_cast<CommandSpec*>(op.spec));
    auto* cell = read.stream ? read.cell(shard.id()) : nullptr;
    if (!cell) return;
    // A single-owner command (or a local script, at its end) serves parked readers from its own
    // handler, after all of its writes but before its epilogue seals its publication certificate.
    // Seal it now (idempotent) so this capture's observation follows the write it captured. A
    // scatter or EXEC batch can still gain other owners' writes, so it is never sealed early; its
    // capture, like any sweep without a carrier, keeps the conservative pre-seal observation.
    Op* waking = shard.notify_carrier();
    if (waking && !waking->has_scatter_state() && !waking->has_blocking_state() &&
        !waking->has_multi_state())
        notify_tracking_commit(*waking);
    cell->woken = std::min(cell->woken, tracking_clock_observe());
}

// The executing owner is the activation's only writer of these flags; the IO reads them at
// retirement, after the reply's publication. Every nested command names exactly one key, and
// the script layer already refused any undeclared one.
void tracking_note_script_read(Op& parent, Slice key, uint64_t call) {
    if (!parent.spec || parent.spec->handler_notify != tracking_read_marker) return;
    auto& read = *static_cast<IoLoop::TrackingRead*>(const_cast<CommandSpec*>(parent.spec));
    const auto found = read.script_keys.find(key.sv());
    if (found != read.script_keys.end() && !read.script_reads[found->second])
        read.script_reads[found->second] = call;
}

void tracking_observe_local(Server& server, Op& op, uint64_t stamp) {
    (void)server;
    if (!op.spec || op.spec->handler_notify != tracking_read_marker) return;
    auto& read = *static_cast<IoLoop::TrackingRead*>(const_cast<CommandSpec*>(op.spec));
    for (auto& cell : read.cells) cell.observed = std::min(cell.observed, stamp);
}

// ---- registration --------------------------------------------------------------------------

void IoLoop::tracking_note_prefix_registered(const std::string& prefix, bool added) {
    (void)prefix;
    srv_->climon_note_tracking_prefix_delta(added ? 1 : -1);
}

// Enter a client under those of its prefixes it is not entered under yet, or remove it from all.
void IoLoop::tracking_note_bcast(uint64_t id, bool added) {
    ClimonConn* state = climon_conn_find(id);
    if (!state) return;
    for (const std::string& prefix : state->prefixes) {
        if (!added) {
            const auto entry = tracking_prefixes_.find(prefix);
            if (entry == tracking_prefixes_.end() || !entry->second.members.erase(id)) continue;
            if (!entry->second.members.empty()) continue;
            track_prefix_change(prefix, self_->id(), false);
            tracking_bcast_drop(*entry);
            continue;
        }
        const auto [entry, fresh] = tracking_prefixes_.try_emplace(prefix);
        try {
            if (fresh) ++tracking_prefix_lengths_[prefix.size()];
        } catch (const std::bad_alloc&) {
            tracking_prefixes_.erase(entry);
            throw;
        }
        auto& members = entry->second.members;
        try {
            const bool first = members.empty();
            if (!members.try_emplace(id, TrackingPrefix::Member{state, tracking_changes_}).second)
                continue;
            if (first) track_prefix_change(prefix, self_->id(), true);
        } catch (const std::bad_alloc&) {
            members.erase(id);
            tracking_bcast_drop(*entry);
            throw;
        }
    }
}

// Forget a prefix nobody here asks for any more. With a batch still listed it waits for the pass.
void IoLoop::tracking_bcast_drop(TrackingPrefixes::value_type& entry) {
    if (!entry.second.members.empty() || entry.second.dirty) return;
    const auto length = tracking_prefix_lengths_.find(entry.first.size());
    if (!--length->second) tracking_prefix_lengths_.erase(length);
    tracking_prefixes_.erase(entry.first);
}

// This IO holds a key while a client here has it enrolled or has a read of it in flight, or while
// such a client has left and its route is still open.
bool IoLoop::tracking_holds(std::string_view key) const {
    return climon_track_keys_.contains(key) || tracking_waiting_.contains(key) ||
           tracking_departed_.contains(key);
}

// A read of this key by this client is about to be dispatched. Null: the same receipt already
// claims the key.
IoLoop::TrackingPending* IoLoop::tracking_wait(ClimonConn& state, uint64_t id, std::string_view key,
                                               uint64_t receipt) {
    if (const auto found = state.tracking_pending.find(key);
        found != state.tracking_pending.end()) {
        TrackingPending& pending = found->second;
        if (std::exchange(pending.receipt, receipt) == receipt) return nullptr;
        ++pending.reads;
        return &pending;
    }
    auto waiting = tracking_waiting_.find(key);
    const bool first = waiting == tracking_waiting_.end();
    const bool enter = first && !tracking_holds(key);
    if (first) waiting = tracking_waiting_.try_emplace(std::string(key), nullptr).first;
    TrackingPending* pending = nullptr;
    try {
        if (enter) g_track_routes.enter(waiting->first, self_->id());
        try {
            pending =
                &state.tracking_pending.try_emplace(waiting->first, TrackingPending{&*waiting, id})
                     .first->second;
        } catch (const std::bad_alloc&) {
            if (enter) g_track_routes.leave(key, self_->id());
            throw;
        }
    } catch (const std::bad_alloc&) {
        if (first) tracking_waiting_.erase(waiting);
        throw;
    }
    pending->receipt = receipt;
    pending->reads = 1;
    pending->next = waiting->second;
    if (pending->next) pending->next->previous = pending;
    waiting->second = pending;
    return pending;
}

// One read of this key by this client is over. The last one ends the claim.
void IoLoop::tracking_wait_end(ClimonConn& state, TrackingPending& pending) {
    if (--pending.reads) return;
    auto& waiting = *pending.key;
    (pending.previous ? pending.previous->next : waiting.second) = pending.next;
    if (pending.next) pending.next->previous = pending.previous;
    state.tracking_pending.erase(std::string_view(waiting.first));  // a view of waiting.first
    if (waiting.second) return;
    if (!climon_track_keys_.contains(waiting.first) && !tracking_departed_.contains(waiting.first))
        g_track_routes.leave(waiting.first, self_->id());
    tracking_waiting_.erase(waiting.first);
}

// Remove one client from an enrolled key. Returns false once the key itself is gone.
bool IoLoop::tracking_unenroll(TrackedKeys::iterator key, size_t owner) {
    auto& owners = key->second;
    owners[owner] = owners.back();
    owners.pop_back();
    srv_->climon_note_tracking_item_delta(-1);
    if (!owners.empty()) return true;
    srv_->climon_note_tracking_key_delta(-1);
    const std::string name = std::move(climon_track_keys_.extract(key).key());
    if (!tracking_holds(name)) g_track_routes.leave(name, self_->id());
    return false;
}

// A whole-cache invalidation withdraws every enrollment and pending read of this IO.
void IoLoop::tracking_withdraw_all() {
    for (auto& [id, state] : climon_conn_) {
        state.tracking_enrolled.clear();
        state.enrolled_storage = 0;
        for (auto& read : state.tracking_reads) {
            read.second->canceled = true;
            read.second->canceled_early = state.sends_ahead();
        }
        state.tracking_pending.clear();
    }
    for (const auto& [key, clients] : tracking_waiting_)
        if (!climon_track_keys_.contains(key) && !tracking_departed_.contains(key))
            g_track_routes.leave(key, self_->id());
    tracking_waiting_.clear();
    for (const auto& [key, owners] : climon_track_keys_) {
        srv_->climon_note_tracking_item_delta(-static_cast<int64_t>(owners.size()));
        srv_->climon_note_tracking_key_delta(-1);
        if (!tracking_departed_.contains(key)) g_track_routes.leave(key, self_->id());
    }
    climon_track_keys_.clear();
}

// Record a pending read on the connection IO, from climon_armed_gate or
// tracking_prepare_multi with tracking enabled. Borrow client/op/state; state owns
// the receipt, key strings and per-shard observation arrays through retirement.
// BCAST uses prefix subscriptions and returns without a receipt. PreserveCaching
// commands leave CACHING intact; other commands consume it even when ineligible.
// The caller's dispatch publishes the selected spec; this helper does not publish
// completion. Invalid key grammar/probe failure skips registration; allocations
// may throw. A queued MULTI op retains its registry spec until execution selection.
void IoLoop::tracking_register_read(Client* client, ClimonConn& state, Op& op) {
    // Redis preserves CACHING across every CLIENT command, including introspection and errors.
    // Consuming it before TRACKINGINFO both hides the flag and loses the following OPTIN read's
    // invalidation (or wrongly subscribes an exempted OPTOUT read). CLIENT has no keys to enroll.
    if (op.spec && (op.spec->flags & CmdFlags::PreserveCaching)) return;
    const bool caching = state.caching_armed;
    state.caching_armed = false;  // CLIENT subcommands above do not consume the choice
    const CommandSpec* spec = op.spec;
    if (!spec) return;
    // Redis enrolls the keys of each read-only command a script runs, for its caller, in both the
    // writable and _RO forms; never the script command's own argument range. A script can read
    // only its declared KEYS, so those carry the pending obligations and retirement enrolls the
    // ones its read commands actually read (tracking_note_script_read).
    const bool script = (spec->flags & CmdFlags::ScriptRoute) != 0;
    // Only genuine reads register. A write from the tracking connection is not a subscription.
    if (!script && (!(spec->flags & CmdFlags::Readonly) || (spec->flags & CmdFlags::Write))) return;
    // Writes consumed CACHING above, but cannot enroll in either tracking mode.
    // BCAST hears of every change by its prefixes, behind the replies of all reads that are under way. Only a read
    // in which the client is blocked can get its reply behind that, so only XREAD BLOCK needs a receipt.
    const bool stream = (spec->flags & CmdFlags::StreamRoute) != 0;
    if (state.bcast && !stream) return;
    // OPTIN: register only when the previous command was CLIENT CACHING yes.
    // OPTOUT: register unless the previous command was CLIENT CACHING no.
    if (state.optin && !caching) return;
    if (state.optout && caching) return;

    uint32_t first = spec->first_key > 0 ? static_cast<uint32_t>(spec->first_key) : 0;
    uint32_t end = spec->last_key < 0
                       ? op.argc()
                       : std::min<uint32_t>(op.argc(), static_cast<uint32_t>(spec->last_key) + 1);
    if (stream) {
        // Registration must not append a parser error to the real reply; dispatch owns that error.
        Op probe;
        for (uint32_t i = 0; i < op.argc(); ++i)
            if (!probe.push_arg(op.arg(i))) return;
        StreamXreadArgs parsed;
        {
            ErrorStatsProbe metadata_only;
            if (!stream_parse_xread(probe, parsed)) return;
        }
        if (state.bcast && !parsed.block) return;
        first = parsed.first_key;
        end = first + parsed.key_count;
    }
    if (script) {
        uint32_t count = 0;
        if (!tracking_script_keys(op, count) || !count) return;
        first = 3;
        end = first + count;
    }
    if (!first) return;
    const int32_t step = spec->key_step > 0 ? spec->key_step : 1;
    const uint64_t stamp = tracking_clock_observe();
    const size_t most = end > first ? (end - first + step - 1) / step : 0;
    // The table owns the receipt first, so whatever fails below finds the keys claimed so far.
    auto& slot = state.tracking_reads[&op];
    try {
        slot = TrackingRead::make(op.spec, stamp, srv_->atomic_snapshot(), most);
        TrackingRead& read = *slot;
        const uint64_t receipt = ++tracking_receipts_;
        for (uint32_t i = first; i < end; i += static_cast<uint32_t>(step)) {
            const Slice key = op.arg(i);
            // Publish interest before execution. A foreign write must find this IO
            // even though the read has not retired yet.
            TrackingPending* pending = tracking_wait(state, client->id(), key.sv(), receipt);
            if (!pending) continue;
            const size_t n = read.keys.size();
            read.keys = {read.keys.data(), n + 1};
            read.keys[n] = {pending, 0, uint32_t(srv_->router().shard_of(FlatStore::hash_key(key))),
                            pending->frames};
        }
        read.place_cells();
        for (size_t i = 0; i < read.keys.size(); ++i)
            read.cells[i] = {read.keys[i].cell, UINT64_MAX, UINT64_MAX};
        if (read.keys.size() > 1) {
            std::ranges::sort(read.cells, {}, &TrackingRead::Cell::shard);
            const auto rest = std::ranges::unique(read.cells, {}, &TrackingRead::Cell::shard);
            read.cells = read.cells.first(rest.begin() - read.cells.begin());
        }
        for (auto& key : read.keys) key.cell = read.cell(key.cell) - read.cells.data();
        read.stream = stream;
        read.after_write = state.write_ahead;
        if (script) {
            read.script_reads.assign(read.keys.size(), 0);
            // The owner looks keys up while this IO may cancel the claims: it needs its own names.
            for (size_t i = 0; i < read.keys.size(); ++i)
                read.script_keys.emplace(read.keys[i].name(), i);
        }
        read.handler_notify = tracking_read_marker;
    } catch (const std::bad_alloc&) {
        if (slot) tracking_release_read(state, *slot);
        state.tracking_reads.erase(&op);
        throw;
    }
    // A queued receipt is not selected for execution. clientcompat_post() routes
    // registration through EXEC preparation, which selects the receipt itself; its compatibility
    // control can also collect receipts while MULTI is queueing, without replacing the registry spec.
    if (!multi_session_active(*client)) op.spec = slot.get();
}

void IoLoop::tracking_register_key(uint64_t id, const std::string& name, TrackingEnrollment entry) {
    if (srv_->cfg().tracking_table_max_keys &&
        climon_track_keys_.size() >= srv_->cfg().tracking_table_max_keys &&
        climon_track_keys_.find(name) == climon_track_keys_.end()) {
        // Bounded-table eviction of a completed
        // registration sends an invalidation rather than silently removing it.
        size_t bucket;
        do {
            bucket = next_random() % climon_track_keys_.bucket_count();
        } while (climon_track_keys_.bucket_size(bucket) == 0);
        auto sampled = climon_track_keys_.begin(bucket);
        std::advance(sampled, next_random() % climon_track_keys_.bucket_size(bucket));
        auto victim = climon_track_keys_.find(sampled->first);
        if (victim != climon_track_keys_.end()) {
            const Slice vkey(victim->first.data(), static_cast<uint32_t>(victim->first.size()));
            for (bool more = true; more;) {
                const size_t last = victim->second.size() - 1;
                const uint64_t owner = victim->second[last];
                if (ClimonConn* target = climon_conn_find(owner)) {
                    tracking_deliver_frame(*target, owner, vkey, false);
                    auto entry = target->tracking_enrolled.find(victim->first);
                    if (entry != target->tracking_enrolled.end()) target->erase_enrollment(entry);
                }
                more = tracking_unenroll(victim, last);
            }
        }
    }
    ClimonConn* state = climon_conn_find(id);
    if (!state) return;
    if (const auto known = state->tracking_enrolled.find(name);
        known != state->tracking_enrolled.end()) {
        // The client may still hold the earlier result, under another command (GET k, then MGET k j).
        // A change between the two reads is owed to it, also when its event comes after the later
        // one. So the older certificate counts for the changes of others, the newer one for its own.
        TrackingEnrollment& held = known->second;
        held = {std::min(held.stamp, entry.stamp),
                std::max({held.stamp, held.own, entry.stamp, entry.own})};
        return;
    }
    if (!tracking_holds(name)) g_track_routes.enter(name, self_->id());
    try {
        auto& owners = climon_track_keys_[name];
        if (owners.size() == owners.capacity()) owners.reserve(owners.size() * 2 + 1);
        auto [mine, inserted] = state->tracking_enrolled.emplace(name, entry);
        if (inserted) state->enrolled_storage += client_storage::heap(mine->first);
        // Nothing below can fail, so the three tables agree.
        if (owners.empty()) srv_->climon_note_tracking_key_delta(1);
        owners.push_back(id);
        srv_->climon_note_tracking_item_delta(1);
    } catch (const std::bad_alloc&) {
        const auto key = climon_track_keys_.find(name);
        if (key != climon_track_keys_.end() && key->second.empty()) climon_track_keys_.erase(key);
        if (!tracking_holds(name)) g_track_routes.leave(name, self_->id());
        throw;
    }
}

// A receipt gives up its claims. Its keys must not be used afterwards.
void IoLoop::tracking_release_read(ClimonConn& state, TrackingRead& receipt) {
    receipt.canceled = true;
    for (auto& key : receipt.keys) tracking_wait_end(state, *key.pending);
}

// The reply is final. Enroll this key of the read, unless the result is already stale: then the
// client is told, once.
void IoLoop::tracking_settle_read(ClimonConn& state, uint64_t id, Op& op,
                                  const TrackingRead& receipt, size_t i) {
    TrackingPending& obligation = *receipt.keys[i].pending;
    const TrackingRead::Cell& cell = receipt.cells[receipt.keys[i].cell];
    const std::string& key = obligation.key->first;
    const Slice name(key.data(), static_cast<uint32_t>(key.size()));
    uint64_t stamp = receipt.exec_child ? receipt.keys[i].stamp : cell.observed;
    if (stamp == UINT64_MAX) stamp = 0;  // no successful observation certificate
    // The ordinary retirement hook runs before notify_take_batch.
    // Include a lazy reap observed by this read, but never a later
    // write by the script. EXEC has already resolved each key above.
    if (!receipt.exec_child && (op.has_notify_state() || op.has_scatter_state())) {
        const uint64_t own =
            notify_tracking_plain_stamp(op, Slice(name.p, name.n, op.physical_db),
                                        receipt.script_reads.empty() ? 0 : receipt.script_reads[i]);
        if (own) {
            // The read has changed the key itself: it found its deadline passed. The client is
            // told once that earlier results are gone, and the fresh one stands for the key.
            const auto old = state.tracking_enrolled.find(key);
            if (old != state.tracking_enrolled.end() && old->second.stamp < own) {
                if (obligation.delivered < own && !state.noloop) {
                    tracking_deliver_frame(state, id, name, false);
                    obligation.told(own, true);
                }
                old->second.stamp = own;
            }
            stamp = own;
        }
    }
    // A woken XREAD enrolls with its wake probe's certificate (tracking_observe_wake).
    uint64_t enrol = stamp;
    if (!receipt.exec_child && cell.woken != UINT64_MAX) enrol = cell.woken;
    // A declared key the script never read: neither enrolled nor owed a delivery.
    if (!receipt.script_reads.empty() && !receipt.script_reads[i]) return;
    if (state.bcast) {  // nothing to enroll: only what can have gone out in front of the reply is said again
        const auto covers = [&](const std::string& prefix) { return key.starts_with(prefix); };
        if (enrol < obligation.invalidated && (state.prefixes.empty() || std::ranges::any_of(state.prefixes, covers)))
            tracking_deliver_frame(state, id, name, false);
        return;
    }
    // The stamp is a lower bound: the read may have seen a change that is newer than it. A read
    // that is not enrolled for that needs an invalidation behind its reply. One that was sent
    // before the read was dispatched, or while the client was blocked in it, is not.
    if (stamp < obligation.invalidated) {
        const bool holds_it = enrol >= obligation.invalidated;
        if (obligation.delivered < obligation.invalidated ||
            (!holds_it && obligation.frames == receipt.keys[i].frames)) {
            tracking_deliver_frame(state, id, name, false);
            obligation.told(obligation.invalidated, true);
        }
        if (!holds_it) return;
    }
    // Nobody is told of an own write under NOLOOP. It takes the read's entry away only if the
    // read is surely the older one. The writes ahead of the read had their stamps when it was
    // dispatched, or have them now if one was in flight.
    const uint64_t own = receipt.after_write ? tracking_clock_observe() : receipt.dispatch_stamp;
    if (std::max(enrol, own) < obligation.own) return;
    if (!state.tracking_on) return;
    tracking_register_key(id, key, {enrol, own});
}

void IoLoop::tracking_retire_read(Client& client, Op& op) {
    ClimonConn* state = climon_conn_find(client.id());
    if (!state) return;
    auto read = state->tracking_reads.find(&op);
    if (read == state->tracking_reads.end()) return;
    auto& receipt = *read->second;
    if (!receipt.canceled) {
        for (size_t i = 0; i < receipt.keys.size(); ++i) try {
                tracking_settle_read(*state, client.id(), op, receipt, i);
            } catch (const std::bad_alloc&) {
                // The client may keep a result that nothing here can invalidate any more.
                state->tracking_flush = tracking_flush_clients_ = pubsub_pass_pending_ = true;
            }
        tracking_release_read(*state, receipt);
    } else if (receipt.canceled_early && state->tracking_on) try {
            tracking_deliver_frame(*state, client.id(), Slice(), true);
        } catch (const std::bad_alloc&) {
            state->tracking_flush = tracking_flush_clients_ = pubsub_pass_pending_ = true;
        }
    op.spec = receipt.original;
    state->tracking_reads.erase(read);
    tracking_drained(*state);
}

// The command was tried and had to wait, and now it is answered without being run (a script keeps its worker busy).
void IoLoop::tracking_give_up(ClimonConn& state, Op& op) {
    const auto read = state.tracking_reads.find(&op);
    if (read == state.tracking_reads.end()) return;
    if (!read->second->canceled) tracking_release_read(state, *read->second);
    state.tracking_reads.erase(read);
    tracking_drained(state);
}

// Tracking stays armed after OFF until the last receipt retires, and while an EXEC may still
// turn it on.
void IoLoop::tracking_drained(ClimonConn& state) {
    if (!state.tracking_draining || state.tracking_exec || !state.tracking_reads.empty()) return;
    state.tracking_draining = false;
    if (!climon_local_trackers_) std::abort();
    --climon_local_trackers_;
    client_routing_refresh_masks();
    srv_->climon_tracking_removed();
    climon_refresh_armed();
}

// The cold suppressing drain's retire hook stays SPECIAL-only (zc_ptr state, as in the hot serve)
// for every connection except a tracking one, whose plain reads enroll at retirement (above).
// Decided per connection before each drain; an owner with no local tracker answers without a probe.
bool IoLoop::tracking_retire_plain(Client* client) {
    if (!climon_local_trackers_) return false;
    const ClimonConn* state = climon_conn_find(client->id());
    return state && (state->tracking_on || state->tracking_draining);
}

void IoLoop::tracking_forget_client(uint64_t id, ClimonConn& state) {
    // OFF/RESET can run with older reads still executing. Their spec copies live until
    // retirement; cancellation is IO-owned and never consulted by the executor. An OFF inside
    // EXEC cancels the children before it. A later child belongs to the mode that follows.
    for (auto& [op, read] : state.tracking_reads) {
        if (read->canceled || read->unit > state.tracking_unit) continue;
        tracking_release_read(state, *read);
    }
    tracking_depart(id, state);
    state.tracking_enrolled.clear();
    state.enrolled_storage = 0;
    if (!state.tracking_exec) state.tracking_flush = false;
    tracking_release_flush(state);  // no obligation survives its TRACKING configuration
    tracking_note_bcast(id, false);
    for (const std::string& prefix : state.prefixes) tracking_note_prefix_registered(prefix, false);
    state.prefixes.clear();
    if (state.tracking_on) {
        state.tracking_on = false;
        state.bcast = state.optin = state.optout = state.noloop = false;
        state.caching_armed = false;
        state.redirect = 0;
        state.tracking_draining = true;
        tracking_drained(state);
        if (state.client) command_client_set_tracking_view(state.client, -1, false, false);
    }
}

// ---- a tracking client moves ---------------------------------------------------------------

// Stay entered for the keys of a connection that is about to leave, until its route is closed.
void IoLoop::tracking_route_hold(const std::vector<std::string>& keys) {
    size_t held = 0;
    try {
        for (; held < keys.size(); ++held) ++tracking_departed_[keys[held]];
    } catch (const std::bad_alloc&) {
        tracking_route_release(keys, held);
        throw;
    }
}

void IoLoop::tracking_route_release(const std::vector<std::string>& keys, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const auto found = tracking_departed_.find(keys[i]);
        if (found == tracking_departed_.end()) std::abort();
        if (--found->second) continue;
        tracking_departed_.erase(found);
        if (!tracking_holds(keys[i])) g_track_routes.leave(keys[i], self_->id());
    }
}

// Drop its enrollments from this IO's index. The connection keeps its own list.
void IoLoop::tracking_depart(uint64_t id, const ClimonConn& state) {
    for (const auto& [key, stamp] : state.tracking_enrolled) {
        const auto found = climon_track_keys_.find(key);
        if (found == climon_track_keys_.end()) std::abort();
        const auto& owners = found->second;
        const auto mine = std::find(owners.begin(), owners.end(), id);
        if (mine == owners.end()) std::abort();
        tracking_unenroll(found, mine - owners.begin());
    }
}

// Enter them in the index of its new IO. Nothing was reserved for this: without memory the rest
// is forgotten here, and the client is owed a whole-cache invalidation, which forgets it there.
void IoLoop::tracking_arrive(uint64_t id, ClimonConn& state) {
    const auto enrolled = std::exchange(state.tracking_enrolled, {});
    // Re-entry can stop at any key. Charge only the successful insertions.
    state.enrolled_storage = 0;
    try {
        for (const auto& [key, entry] : enrolled) tracking_register_key(id, key, entry);
    } catch (const std::bad_alloc&) {
        state.tracking_flush = tracking_flush_clients_ = pubsub_pass_pending_ = true;
    }
}

// ---- delivery ------------------------------------------------------------------------------

void IoLoop::tracking_emit_invalidation(Client* target, bool redirected, Slice key, bool flush,
                                        bool batched) {
    // Redis decides after resolving REDIRECT. RESP3 always has a push channel; RESP2 only has a
    // valid carriage when another connection is the target and that connection is in pub/sub mode.
    const bool resp3_push = target->resp3();
    if (!resp3_push && (!redirected || !target->subscriber_mode())) return;

    SmallBuf<128> frame;
    if (resp3_push) {
        reply_push_header(frame, 2);
        reply_bulk(frame, Slice("invalidate", 10));
    } else {
        // RESP2 legacy carriage: the invalidation arrives as an ordinary pub/sub message on the
        // reserved __redis__:invalidate channel.
        reply_array_header(frame, 3);
        reply_bulk(frame, Slice("message", 7));
        reply_bulk(frame, Slice("__redis__:invalidate", 20));
    }
    if (flush) {
        // Whole-cache invalidation uses RESP3 null (`_`) or RESP2 null BULK (`$-1`).
        if (resp3_push)
            frame.append("_\r\n", 3);
        else
            frame.append("$-1\r\n", 5);
    } else if (batched) {
        frame.append(key.p, key.n);  // an already framed, sorted array of keys
    } else {
        reply_array_header(frame, 1);
        reply_bulk(frame, key);
    }
    if (frame.failed()) {
        target->fail_output();
        enqueue_serve(target);
        mark_active(target);
        return;
    }
    if (flush && tracking_own_flush_ && tracking_flush_before_reply(wb_, *target)) {
        // climon_flush_completed runs after every shard has completed and
        // before scatter retirement assembles this flush's reply. Seal older
        // bytes and append a whole frame, without the generic OOB frontier
        // which would put the self-invalidation behind +OK.
        if (!output_admit_push(target, frame.size())) return;
        if (target->append_oob(frame.data(), frame.size())) srv_->note_oob_frame_segmented();
        enqueue_serve(target);
        mark_active(target);
    } else {
        climon_push_wire(target, std::string(frame.data(), frame.size()));
    }
    srv_->climon_note_invalidation();
}

void IoLoop::tracking_redirect_broken(ClimonConn& state) {
    state.broken_redirect = true;
    Client* client = state.client;
    command_client_set_tracking_view(client, static_cast<int64_t>(state.redirect), state.bcast,
                                     true);
    if (client && !client->dead() && !client->closing() && client->resp3()) {
        SmallBuf<64> frame;
        reply_push_header(frame, 2);
        reply_bulk(frame, Slice("tracking-redir-broken", 21));
        reply_int(frame, static_cast<long long>(state.redirect));
        climon_push_wire(client, std::string(frame.data(), frame.size()));
    }
}

// A RESP2 target is a subscriber, so the usual redirect needs no walk over the connections.
Client* IoLoop::tracking_target(uint64_t id) const {
    if (const auto found = pubsub_local_.find(id); found != pubsub_local_.end())
        return found->second.client;
    if (const auto found = climon_conn_.find(id);
        found != climon_conn_.end() && found->second.client)
        return found->second.client;
    for (Client* client : self_->clients())
        if (client && client->id() == id) return client;
    return nullptr;
}

// owner_id names the TRACKING connection. The frame goes to it, or to its REDIRECT target.
void IoLoop::tracking_deliver_frame(ClimonConn& state, uint64_t owner_id, Slice key, bool flush,
                                    bool batched,
                                    const std::shared_ptr<PubSubNotificationChain>& chain) {
    if (!state.redirect) {
        Client* target = state.client;
        if (!target || target->dead() || target->closing()) return;
        tracking_emit_invalidation(target, false, key, flush, batched);
        return;
    }
    // REDIRECT: the target may be owned by another io thread.
    uint32_t owner_io = 0;
    if (!client_find(state.redirect, owner_io)) {
        // Detect the missing target on delivery, without a disconnect callback;
        // tracking stays ON. A RESP3 tracking client receives a `tracking-redir-broken` push
        // on EVERY subsequent invalidation attempt; a RESP2 one sees nothing on the wire and only
        // the TRACKINGINFO flag changes.
        tracking_redirect_broken(state);
        return;
    }
    if (owner_io == self_->id()) {
        Client* target = tracking_target(state.redirect);
        if (!target || target->dead() || target->closing()) {
            tracking_redirect_broken(state);
            return;
        }
        tracking_emit_invalidation(target, true, key, flush, batched);
        return;
    }
    ClimonEvent event(*this, PubSubEventKind::TrackingDeliver);
    event->target_io = owner_io;
    event->origin_io = self_->id();
    event->client_id = state.redirect;
    event->caller_id = owner_id;
    event->op_id = state.tracking_generation;
    event->subscribe = true;
    event->pattern = batched;
    event->count = flush ? 1 : 0;
    event->channel.assign(key.p, key.n);
    // Without room there the client is owed one whole-cache invalidation instead.
    if (!event.post_within(owner_io, notify_tracking_bytes(key)))
        tracking_defer_flush(state, chain);
}

// One owner's local pass over a changed key.
void IoLoop::tracking_invalidate_local(Slice key, uint64_t writer_id, uint64_t stamp,
                                       const std::shared_ptr<PubSubNotificationChain>& chain) {
    if (!stamp) std::abort();  // every transport must carry its publication certificate
    const std::string_view name = key.sv();
    const auto conn = [this](uint64_t id) -> ClimonConn& {
        ClimonConn* state = climon_conn_find(id);
        if (!state) std::abort();  // every index entry leaves with its connection
        return *state;
    };
    for (const auto& [length, count] : tracking_prefix_lengths_) {
        if (length > name.size()) break;
        const auto found = tracking_prefixes_.find(name.substr(0, length));
        if (found == tracking_prefixes_.end()) continue;
        TrackingPrefix& prefix = found->second;
        if (!prefix.dirty) {
            tracking_dirty_.push_back(&*found);
            prefix.dirty = true;
        }
        pubsub_pass_pending_ = true;
        auto change = prefix.changed.find(name);
        if (change == prefix.changed.end())
            change = prefix.changed.try_emplace(std::string(name)).first;
        if (stamp >= change->second.stamp) {
            change->second.stamp = stamp;
            change->second.writer = writer_id;
        }
        change->second.order = ++tracking_changes_;
    }
    // Reads in flight first. They settle at retirement against what is noted here.
    if (const auto waiting = tracking_waiting_.find(name); waiting != tracking_waiting_.end())
        for (TrackingPending* pending = waiting->second; pending; pending = pending->next) {
            const bool own = pending->client == writer_id && conn(writer_id).noloop;
            uint64_t& newest = own ? pending->own : pending->invalidated;
            newest = std::max(newest, stamp);
        }
    auto found = climon_track_keys_.find(name);
    if (found == climon_track_keys_.end()) return;
    for (size_t i = found->second.size(); i--;) {
        const uint64_t id = found->second[i];
        ClimonConn& state = conn(id);
        const auto enrolled = state.tracking_enrolled.find(name);
        if (enrolled == state.tracking_enrolled.end()) std::abort();
        const bool own = state.noloop && id == writer_id;
        if (std::max(enrolled->second.stamp, own ? enrolled->second.own : 0) >= stamp) continue;
        if (!own) tracking_deliver_frame(state, id, key, false, false, chain);
        if (const auto pending = state.tracking_pending.find(name);
            !own && pending != state.tracking_pending.end())
            pending->second.told(stamp, !state.sends_ahead());
        state.erase_enrollment(enrolled);
        if (!tracking_unenroll(found, i)) return;
    }
}

// pubsub_pass_flush calls after draining notification events and before clearing
// its pending bit; flush_ready then enters bounded reply serving. One frame per
// prefix carries the keys accumulated for that prefix. Remember suppressed
// writes too: the NOLOOP decision uses the last writer of each key.
uint32_t IoLoop::tracking_bcast_flush(const std::shared_ptr<PubSubNotificationChain>& chain) {
    uint32_t work = 0;
    // Redis's order: by prefix, then by client. The last one is taken off before it is sent, so
    // the list is right whatever fails.
    std::sort(tracking_dirty_.begin(), tracking_dirty_.end(),
              [](const auto* a, const auto* b) { return a->first > b->first; });
    while (!tracking_dirty_.empty()) {
        auto& entry = *tracking_dirty_.back();
        tracking_dirty_.pop_back();
        entry.second.dirty = false;
        try {
            tracking_bcast_frames(entry, work, chain);
        } catch (const std::bad_alloc&) {
            if (chain) throw;  // the stage falls back to a whole-cache invalidation of all
            for (auto& [id, member] : entry.second.members) member.state->tracking_flush = true;
            tracking_flush_clients_ = pubsub_pass_pending_ = true;
        }
        tracking_bcast_drop(entry);
    }
    return work;
}

// Send one prefix's batch. The members share one array of keys. Its own array gets only a client
// that must not see all of them: one that joined after the first, or a NOLOOP client that wrote.
void IoLoop::tracking_bcast_frames(TrackingPrefixes::value_type& entry, uint32_t& work,
                                   const std::shared_ptr<PubSubNotificationChain>& chain) {
    const auto changed = std::exchange(entry.second.changed, {});
    if (entry.second.members.empty() || changed.empty()) return;
    std::vector<const std::pair<const std::string, TrackingPrefix::Change>*> keys;
    keys.reserve(changed.size());
    std::unordered_set<uint64_t> writers;
    uint64_t oldest = UINT64_MAX;
    for (const auto& change : changed) {
        keys.push_back(&change);
        writers.insert(change.second.writer);
        oldest = std::min(oldest, change.second.order);
    }
    std::ranges::sort(keys, {},
                      [](const auto* change) -> const std::string& { return change->first; });
    using Array = SmallBuf<128>;
    const auto frame = [&](Array& array, auto&& wanted) {
        const size_t count = std::ranges::count_if(keys, wanted);
        if (!count) return false;
        reply_array_header(array, count);
        for (const auto* key : keys)
            if (wanted(key))
                reply_bulk(array,
                           Slice(key->first.data(), static_cast<uint32_t>(key->first.size())));
        return true;
    };
    Array common;
    bool built = false;
    for (auto& [id, member] : entry.second.members) {
        ClimonConn& state = *member.state;
        const bool skip_own = state.noloop && writers.contains(id);
        const auto deliver = [&](const Array& array) {
            if (array.failed() || array.size() > UINT32_MAX)
                tracking_deliver_frame(state, id, {}, true, false, chain);  // drop the whole cache
            else
                tracking_deliver_frame(state, id,
                                       Slice(array.data(), static_cast<uint32_t>(array.size())),
                                       false, true, chain);
            ++work;
        };
        if (!skip_own && member.since < oldest) {
            if (!std::exchange(built, true)) frame(common, [](const auto*) { return true; });
            deliver(common);
            continue;
        }
        Array own;
        if (frame(own, [&, id = id, since = member.since](const auto* key) {
                return key->second.order > since && !(skip_own && key->second.writer == id);
            }))
            deliver(own);
    }
}

void IoLoop::tracking_broadcast_keys(const std::vector<std::string>& keys, uint64_t writer_id,
                                     uint64_t stamp) {
    if (keys.empty() || !srv_->climon_tracking_io_mask()) return;
    std::set<std::string_view> seen;
    std::vector<PubSubEventItem> items;
    items.reserve(keys.size());
    for (const std::string& key : keys) {
        // One command can fire more than one notification for the SAME key (a type change plus
        // a value change, a MULTI body touching it twice). A client must see one invalidation.
        if (keys.size() > 1 && !seen.insert(key).second) continue;
        items.push_back(PubSubEventItem{0, false, stamp, key});
    }
    tracking_post_keys(items, writer_id);
}

// Send the wanted ones of these changed keys to one IO. Without memory, or room in its inbox, it
// gets a whole-cache flush instead. A strict sender must join that control too.
template <typename Wanted>
void IoLoop::tracking_post_items(uint32_t io, const std::vector<PubSubEventItem>& items,
                                 Wanted&& wanted, uint64_t writer_id,
                                 const std::shared_ptr<PubSubNotificationChain>& chain) {
    bool posted = false, counted = false;
    try {
        ClimonEvent event(*this, PubSubEventKind::TrackingInvalidate);
        event->origin_io = self_->id();
        event->caller_id = writer_id;
        uint64_t bytes = 0;
        for (size_t i = 0; i < items.size(); ++i) {
            if (!wanted(i)) continue;
            const std::string& key = items[i].value;
            bytes += notify_tracking_bytes(Slice(key.data(), static_cast<uint32_t>(key.size())));
            event->items.push_back(items[i]);
        }
        if (event->items.empty()) return;
        event->notification = chain;
        if ((counted = chain != nullptr))
            chain->tracking_pending.fetch_add(1, std::memory_order_relaxed);
        posted = event.post_within(io, bytes);
    } catch (const std::bad_alloc&) {
    }
    if (posted) return;
    if (counted) chain->tracking_pending.fetch_sub(1, std::memory_order_relaxed);
    if (chain)
        strict_tracking_flush(ClimonIoMask::only(io), chain);
    else
        tracking_request_flush(ClimonIoMask::only(io));
}

// Send every key to the IOs that hold it, and only to them. A strict stage passes its chain and
// waits for each recipient; otherwise this IO applies its own part at once.
void IoLoop::tracking_post_keys(const std::vector<PubSubEventItem>& items, uint64_t writer_id,
                                const std::shared_ptr<PubSubNotificationChain>& chain) {
    std::vector<ClimonIoMask> routes;
    ClimonIoMask targets;
    routes.reserve(items.size());
    for (const auto& item : items) {
        const ClimonIoMask& route = routes.emplace_back(
            tracking_route(Slice(item.value.data(), static_cast<uint32_t>(item.value.size()))));
        for (uint32_t w = 0; w < std::size(route.words); ++w) targets.words[w] |= route.words[w];
    }
    if (!chain && targets.contains(self_->id())) {
        PubSubEvent local;
        local.kind = PubSubEventKind::TrackingInvalidate;
        local.caller_id = writer_id;
        for (size_t i = 0; i < items.size(); ++i)
            if (routes[i].contains(self_->id())) local.items.push_back(items[i]);
        /* TOMO_TOOL_BIND tracking_handle_event */ tracking_handle_event(local);
    }
    for (uint32_t io : srv_->placement().ifid_threads())
        if (targets.contains(io) && (chain || io != self_->id()))
            tracking_post_items(
                io, items, [&](size_t i) { return routes[i].contains(io); }, writer_id, chain);
}

void IoLoop::tracking_broadcast_flush() {
    const ClimonIoMask mask = srv_->climon_tracking_io_mask();
    if (!mask) return;
    if (mask.contains(self_->id())) {
        PubSubEvent local;
        local.kind = PubSubEventKind::TrackingFlush;
        local.route_mask = mask;
        // This connection's own FLUSH pushes before its reply. See tracking_flush_before_reply.
        tracking_own_flush_ = true;
        tracking_handle_event(local);
        tracking_own_flush_ = false;
    }
    for (uint32_t io : srv_->placement().ifid_threads()) {
        if (io == self_->id() || !mask.contains(io)) continue;
        try {
            ClimonEvent event(*this, PubSubEventKind::TrackingFlush);
            event->target_io = io;
            event->origin_io = self_->id();
            event->route_mask = mask;
            event.post(io);
        } catch (const std::bad_alloc&) {
            tracking_request_flush(ClimonIoMask::only(io));
        }
    }
}

// The fallback when single invalidations were lost or did not fit: every tracking client of
// these IOs drops its whole cache. It allocates nothing here, so it cannot fail as well.
void IoLoop::tracking_request_flush(const ClimonIoMask& targets) {
    if (!targets) return;
    tracking_owe_flush(targets);
    srv_->tracking_flush_requested();
}

void IoLoop::tracking_request_flush() { tracking_request_flush(srv_->climon_tracking_io_mask()); }

void IoLoop::tracking_defer_flush(ClimonConn& state,
                                  const std::shared_ptr<PubSubNotificationChain>& chain) {
    state.tracking_flush = tracking_flush_clients_ = pubsub_pass_pending_ = true;
    if (!chain) return;
    auto& waiters = state.tracking_flush_waiters;
    if (std::find(waiters.begin(), waiters.end(), chain) != waiters.end()) return;
    waiters.push_back(chain);
    chain->tracking_pending.fetch_add(1, std::memory_order_relaxed);
}

void IoLoop::tracking_release_flush(ClimonConn& state) {
    for (const auto& chain : state.tracking_flush_waiters) strict_tracking_done(chain);
    state.tracking_flush_waiters.clear();
}

void IoLoop::tracking_owe_flush(ClimonIoMask targets) {
    if (targets.contains(self_->id())) {
        tracking_flush_owed_ = pubsub_pass_pending_ = true;
        const ClimonIoMask moved = tracking_moved_to();
        for (uint32_t w = 0; w < std::size(moved.words); ++w) targets.words[w] |= moved.words[w];
    }
    for (uint32_t io : srv_->placement().ifid_threads()) {
        if (io == self_->id() || !targets.contains(io)) continue;
        ThreadCtx& peer = srv_->thread(io);
        delivery_marker(peer, !peer.post_tracking_flush(*self_, ring_));
    }
}

// Pass boundary, outside every reply drain: the frame follows all replies dispatched so far, so
// it also covers results that are still on their way to the client. A client that has no room
// for the frame keeps its debt for the next pass.
uint32_t IoLoop::tracking_flush_pass() {
    uint32_t work = 0;
    // A client that is moving here may be meant as well, so it has to be installed first.
    if (tracking_flush_owed_ && self_->client_transfers_quiesced()) {
        tracking_flush_owed_ = false;
        for (auto& [id, state] : climon_conn_)
            state.tracking_flush = state.tracking_on || state.tracking_exec;
        tracking_withdraw_all();
        tracking_flush_clients_ = true;
    }
    if (std::exchange(tracking_flush_clients_, false))
        for (auto& [id, state] : climon_conn_) {
            // A mode change normally settles at EXEC end. A strict stage
            // already owes the current mode a delivery before it can end.
            if (!state.tracking_flush ||
                (state.tracking_exec && state.tracking_flush_waiters.empty()))
                continue;
            state.tracking_flush = false;
            try {
                tracking_deliver_frame(state, id, Slice(), true);
            } catch (const std::bad_alloc&) {
                state.tracking_flush = tracking_flush_clients_ = true;
            }
            if (!state.tracking_flush) {
                tracking_release_flush(state);
                ++work;
            }
        }
    if (tracking_flush_clients_)
        climon_armed_cached_ |= kClimonRefreshPending;  // pubsub_pass_flush clears its own bit
    return work;
}

// Apply a borrowed local-stack or queued event on the receiving IO; its caller
// retains/deletes the event. Update this IO's tracking tables or deliver a frame.
// Re-resolve IDs after migration, forwarding to the current owner; rejected
// redirects affect the source only when target ID and generation still match.
// No foreign Client pointer crosses the transport. pubsub_post publishes remote
// events under the queue mutex and can spin for wake-channel space. Missing
// destinations are dropped or reported to the redirect source; allocations may throw.
void IoLoop::tracking_handle_event(PubSubEvent& event) {
    switch (event.kind) {
        case PubSubEventKind::TrackingInvalidate:
            // Whoever could not be told about its key here is told to drop everything.
            try {
                for (const PubSubEventItem& item : event.items)
                    tracking_invalidate_local(
                        Slice(item.value.data(), static_cast<uint32_t>(item.value.size())),
                        event.caller_id, item.count, event.notification);
                /* TOMO_TOOL_BIND tracking_forward_stale */ tracking_forward_stale(event);
                // BCAST and redirected frames must enter their destination
                // queues before this strict stage acknowledges delivery.
                if (event.notification) tracking_bcast_flush(event.notification);
            } catch (const std::bad_alloc&) {
                if (event.notification)
                    strict_tracking_flush(srv_->climon_tracking_io_mask(), event.notification);
                else
                    tracking_request_flush();
            }
            if (event.notification) strict_tracking_done(event.notification);
            break;
        case PubSubEventKind::TrackingFlush: {
            // A whole-cache invalidation does not clear Redis's pending
            // prefix keys: the pass still emits its BCAST arrays afterward.
            for (auto& [id, state] : climon_conn_) {
                state.tracking_flush |= state.tracking_exec;
                if (!state.tracking_on) continue;
                try {
                    tracking_deliver_frame(state, id, Slice(), true, false, event.notification);
                } catch (const std::bad_alloc&) {
                    tracking_defer_flush(state, event.notification);
                }
            }
            tracking_withdraw_all();
            if (event.notification) {
                // A forwarded flush follows the transfer and precedes ClientRouteClosed.
                // The new owner cannot move that client again before the fence closes.
                // Follow the open routes once, even if a peer also got an earlier broadcast.
                if (!event.rebind)
                    strict_tracking_flush(tracking_moved_to(), event.notification, true);
                strict_tracking_done(event.notification);
            } else
                tracking_owe_flush(tracking_moved_to());
            break;
        }
        case PubSubEventKind::TrackingDeliver:
            try {
                // The frame goes to its target, a rejection back to the tracking client. Transport
                // carries only process-unique IDs, so either may have moved since.
                const auto pass_on = [&](uint32_t io, bool rejected) {
                    ClimonEvent next(*this, PubSubEventKind::TrackingDeliver);
                    *next = event;
                    next->bytes = 0;  // that room belongs to the event received here
                    next->origin_io = self_->id();
                    next->target_io = io;
                    next->rebind = rejected;
                    next.post(io);
                    srv_->tracking_forwarded_stale_added(!rejected);
                };
                uint32_t io = 0;
                if (client_find(event.rebind ? event.caller_id : event.client_id, io) &&
                    io != self_->id()) {
                    pass_on(io, event.rebind);
                    break;
                }
                if (event.rebind) {
                    ClimonConn* source = climon_conn_find(event.caller_id);
                    if (source && source->tracking_on && source->redirect == event.client_id &&
                        source->tracking_generation == event.op_id)
                        tracking_redirect_broken(*source);
                    break;
                }
                Client* target = tracking_target(event.client_id);
                if (!target || target->dead() || target->closing()) {
                    if (event.subscribe && event.caller_id && client_find(event.caller_id, io))
                        pass_on(io, true);
                    break;
                }
                tracking_emit_invalidation(
                    target, event.subscribe,
                    Slice(event.channel.data(), static_cast<uint32_t>(event.channel.size())),
                    event.count != 0, event.pattern);
                break;
            } catch (const std::bad_alloc&) {
                // The tracking client's IO still knows whom to tell. Let it flush instead.
                uint32_t io = 0;
                if (client_find(event.caller_id ? event.caller_id : event.client_id, io))
                    tracking_request_flush(ClimonIoMask::only(io));
                break;
            }
        default:
            break;
    }
}

// The IOs that tracking clients of this one have moved to. While their routes are open, what
// arrives here may be meant for them. They may get it a second time: a key leaves the index with
// its first invalidation, and a repeated whole-cache invalidation is harmless.
ClimonIoMask IoLoop::tracking_moved_to() const {
    ClimonIoMask ios;
    for (const auto& [id, route] : routing_forward_)
        if (route.tracking) ios.add(route.destination);
    return ios;
}

void IoLoop::tracking_forward_stale(const PubSubEvent& event) {
    const ClimonIoMask moved = tracking_moved_to();
    if (!moved) return;
    for (uint32_t io : srv_->placement().ifid_threads()) {
        if (!moved.contains(io)) continue;
        uint64_t passed = 0;
        tracking_post_items(
            io, event.items,
            [&](size_t i) {
                const bool departed = tracking_departed_.contains(event.items[i].value);
                passed += departed;
                return departed;
            },
            event.caller_id, event.notification);
        srv_->tracking_forwarded_stale_added(passed);
    }
}

// ---- CLIENT TRACKING / CACHING / GETREDIR / TRACKINGINFO ------------------------------------

void IoLoop::tracking_reply_trackinginfo(Client* client, Op& op) {
    ClimonConn* state = climon_conn_find(client->id());
    auto sink = op.sink();
    // Redis 7.4 reports exactly three fields here; the table counters live in INFO instead.
    reply_map_header(sink, 3, op.resp3());

    reply_bulk(sink, Slice("flags", 5));
    std::vector<const char*> flags;
    if (!state || !state->tracking_on) {
        flags.push_back("off");
    } else {
        flags.push_back("on");
        if (state->bcast) flags.push_back("bcast");
        if (state->optin) flags.push_back("optin");
        if (state->optout) flags.push_back("optout");
        if (state->optin && state->caching_armed) flags.push_back("caching-yes");
        if (state->optout && state->caching_armed) flags.push_back("caching-no");
        if (state->noloop) flags.push_back("noloop");
    }
    if (state && state->broken_redirect) flags.push_back("broken_redirect");
    reply_set_header(sink, flags.size(), op.resp3());
    for (const char* flag : flags)
        reply_bulk(sink, Slice(flag, static_cast<uint32_t>(std::strlen(flag))));

    reply_bulk(sink, Slice("redirect", 8));
    // Tracking off reports -1; on reports the redirect id (0 when none was requested), and a
    // broken redirect keeps reporting the id of the connection that went away.
    if (!state || !state->tracking_on)
        reply_int(sink, -1);
    else
        reply_int(sink, static_cast<long long>(state->redirect));

    reply_bulk(sink, Slice("prefixes", 8));
    // `flags` uses a SET in RESP3; `prefixes` uses an array in both protocols.
    const size_t nprefix = state ? state->prefixes.size() : 0;
    reply_array_header(sink, nprefix);
    if (state)
        for (const std::string& prefix : state->prefixes)
            reply_bulk(sink, Slice(prefix.data(), static_cast<uint32_t>(prefix.size())));
}

// Handle validated CLIENT commands (argc >= 2) on the connection IO, including
// IO-local EXEC children. Borrow client/op; this IO owns the tracking maps and
// prefix strings. Unrecognized subcommands return NotHandled; argument/mode
// errors return Sync with a reply. ON assigns a generation via the tracking
// clock's acq_rel fetch_add and refreshes global arming. tracking_ack_enable may
// release-publish the current ROB slot and defer OK behind a PubSub barrier until
// owners apply its config version; EXEC children instead complete synchronously.
// Allocations may throw except the deferred-timer allocation handled by that helper.
IoLoop::ClimonStartResult IoLoop::tracking_client_subcommand(Client* client, Op& op) {
    // Phase 1: answer tracking introspection without changing subscriptions.
    const Slice sub = op.arg(1);

    if (sub.eq_icase("getredir")) {
        if (op.argc() != 2) {
            climon_wrong_args(op, "getredir");
            return ClimonStartResult::Sync;
        }
        ClimonConn* state = climon_conn_find(client->id());
        reply_int(op.sink(),
                  state && state->tracking_on ? static_cast<long long>(state->redirect) : -1);
        return ClimonStartResult::Sync;
    }

    if (sub.eq_icase("trackinginfo")) {
        if (op.argc() != 2) {
            climon_wrong_args(op, "trackinginfo");
            return ClimonStartResult::Sync;
        }
        tracking_reply_trackinginfo(client, op);
        return ClimonStartResult::Sync;
    }

    // Phase 2: validate and arm the next-command CACHING choice.
    if (sub.eq_icase("caching")) {
        if (op.argc() != 3) {
            climon_wrong_args(op, "caching");
            return ClimonStartResult::Sync;
        }
        ClimonConn* state = climon_conn_find(client->id());
        // Check tracking state first, so `CLIENT CACHING maybe` on a
        // non-tracking connection reports the mode error, not a syntax error.
        if (!state || !state->tracking_on) {
            reply_err(
                op.sink(),
                "ERR CLIENT CACHING can be called only when the client is in tracking mode with "
                "OPTIN or OPTOUT mode enabled");
            return ClimonStartResult::Sync;
        }
        const bool yes = op.arg(2).eq_icase("yes");
        if (!yes && !op.arg(2).eq_icase("no")) {
            reply_err(op.sink(), "ERR syntax error");
            return ClimonStartResult::Sync;
        }
        if (yes && !state->optin) {
            reply_err(
                op.sink(),
                "ERR CLIENT CACHING YES is only valid when tracking is enabled in OPTIN mode.");
            return ClimonStartResult::Sync;
        }
        if (!yes && !state->optout) {
            reply_err(
                op.sink(),
                "ERR CLIENT CACHING NO is only valid when tracking is enabled in OPTOUT mode.");
            return ClimonStartResult::Sync;
        }
        state->caching_armed = true;
        reply_ok(op.sink());
        return ClimonStartResult::Sync;
    }

    // Phases 3 and 4: parse TRACKING options into temporary values and validate the change.
    if (!sub.eq_icase("tracking")) return ClimonStartResult::NotHandled;
    ClimonConn* existing = climon_conn_find(client->id());
    TrackingChange change;
    if (!tracking_parse_change(tracking_mode(existing), op, change)) return ClimonStartResult::Sync;
    auto& [enable, bcast, optin, optout, noloop, redirect, prefixes] = change;

    // Phase 5: apply OFF or install ON state, then acknowledge configuration readiness.
    if (!enable) {
        if (existing) {
            tracking_forget_client(client->id(), *existing);
            existing->broken_redirect = false;
            climon_conn_release(client->id());
            climon_refresh_armed();
        }
        reply_ok(op.sink());
        return ClimonStartResult::Sync;
    }

    ClimonConn& state = climon_conn_get(client);
    if (!state.tracking_on) {
        state.tracking_on = true;
        if (!state.tracking_draining) {
            climon_local_trackers_++;
            srv_->climon_set_tracking_io(self_->id(), true);
            srv_->climon_tracking_added();
        }
        state.tracking_draining = false;
    }
    // Redis REPLACES the per-call modifiers rather than accumulating them: a plain
    // `CLIENT TRACKING on` after `on OPTIN`/`on NOLOOP` clears optin/noloop.
    // Only an explicit contradiction (OPTIN while OPTOUT is held) is refused, above.
    state.bcast = bcast;
    // Omitting PREFIX adds the implicit empty prefix even to an existing explicit
    // prefix set. It bypasses the supplied-prefix collision checks above, is registered once,
    // and sorts first for TRACKINGINFO and later overlap errors. Repeated ON BCAST must not
    // duplicate either the subscription or its allocation/accounting.
    if (bcast && prefixes.empty() &&
        std::find(state.prefixes.begin(), state.prefixes.end(), std::string{}) ==
            state.prefixes.end())
        prefixes.emplace_back();
    state.optin = optin;
    state.optout = optout;
    state.noloop = noloop;
    state.write_end_id = client->rob().dispatch_id() + 1;  // the writes before it were not noted
    state.redirect = redirect;
    state.tracking_generation = tracking_clock_commit();
    state.broken_redirect = false;
    for (std::string& prefix : prefixes) {
        tracking_note_prefix_registered(prefix, true);
        state.prefixes.push_back(std::move(prefix));
    }
    std::sort(state.prefixes.begin(), state.prefixes.end());  // redis reports them sorted
    command_client_set_tracking_view(client, static_cast<int64_t>(redirect), bcast, false);
    if (bcast) tracking_note_bcast(client->id(), true);
    climon_refresh_armed();
    return tracking_ack_enable(client, op);
}

IoLoop::TrackingMode IoLoop::tracking_mode(const ClimonConn* state) {
    if (!state || !state->tracking_on) return {};
    return {true, state->bcast, state->optin, state->optout, state->prefixes};
}

// Parse and validate one CLIENT TRACKING against the mode it would change. False leaves the
// error in the reply. EXEC preparation runs it on a copy of each child to know which reads the
// child will track, so it changes nothing else.
bool IoLoop::tracking_parse_change(const TrackingMode& held, Op& op, TrackingChange& change) {
    auto& [enable, bcast, optin, optout, noloop, redirect, prefixes] = change;
    if (op.argc() < 3) {
        reply_err(op.sink(), "ERR wrong number of arguments for 'client|tracking' command");
        return false;
    }
    if (op.arg(2).eq_icase("on"))
        enable = true;
    else if (!op.arg(2).eq_icase("off")) {
        reply_syntax(op.sink());
        return false;
    }

    for (uint32_t i = 3; i < op.argc(); i++) {
        const Slice token = op.arg(i);
        if (token.eq_icase("redirect")) {
            if (++i >= op.argc()) {
                reply_syntax(op.sink());
                return false;
            }
            int64_t id = 0;
            if (!climon_parse_i64(op.arg(i), id)) {
                reply_err(op.sink(), "ERR value is not an integer or out of range");
                return false;
            }
            // A negative or zero id parses fine and then simply names no connection.
            uint32_t owner_io = 0;
            if (id <= 0 || !command_client_directory_find(static_cast<uint64_t>(id), owner_io)) {
                reply_err(op.sink(), "ERR The client ID you want redirect to does not exist");
                return false;
            }
            redirect = static_cast<uint64_t>(id);
        } else if (token.eq_icase("bcast")) {
            bcast = true;
        } else if (token.eq_icase("prefix")) {
            if (++i >= op.argc()) {
                reply_syntax(op.sink());
                return false;
            }
            prefixes.emplace_back(op.arg(i).p, op.arg(i).n);
        } else if (token.eq_icase("optin")) {
            optin = true;
        } else if (token.eq_icase("optout")) {
            optout = true;
        } else if (token.eq_icase("noloop")) {
            noloop = true;
        } else {
            reply_syntax(op.sink());
            return false;
        }
    }

    // Phase 4: validate mode transitions, then ordered prefix collisions.
    //   1 OPTIN+OPTOUT together        4 OPTIN/OPTOUT switch on an already-on client
    //   2 PREFIX without BCAST         5 BCAST combined with OPTIN/OPTOUT
    //   3 BCAST switch on an           6 for each supplied prefix, overlap with held prefixes,
    //     already-on client              then with later prefixes supplied by this command
    // OFF still parses options above, but skips these mode/prefix constraints.
    if (!enable) return true;

    if (optin && optout) {
        reply_err(op.sink(), "ERR You can't specify both OPTIN mode and OPTOUT mode");
        return false;
    }
    if (!prefixes.empty() && !bcast) {
        reply_err(op.sink(), "ERR PREFIX option requires BCAST mode to be enabled");
        return false;
    }
    if (held.on && held.bcast != bcast) {
        reply_err(op.sink(),
                  "ERR You can't switch BCAST mode on/off before disabling tracking for this "
                  "client, and then re-enabling it with a different mode.");
        return false;
    }
    // Adding a mode the connection did not have is legal; CONTRADICTING the held one is not.
    if ((held.optin && optout) || (held.optout && optin)) {
        reply_err(op.sink(),
                  "ERR You can't switch OPTIN/OPTOUT mode before disabling tracking for this "
                  "client, and then re-enabling it with a different mode.");
        return false;
    }
    if (bcast && (optin || optout)) {
        reply_err(op.sink(), "ERR OPTIN and OPTOUT are not compatible with BCAST");
        return false;
    }
    // Validation is ordered by the supplied prefix, not by collision category: with held "a"
    // and supplied "b", "", Redis reports the supplied b/empty collision before empty/held a.
    for (size_t a = 0; a < prefixes.size(); a++) {
        for (const std::string& prior : held.prefixes)
            if (track_prefix_overlaps(prefixes[a], prior)) {
                std::string error = "ERR Prefix '";
                error += prefixes[a];
                error += "' overlaps with an existing prefix '";
                error += prior;
                error += "'. Prefixes for a single client must not overlap.";
                reply_err(op.sink(), error.c_str());
                return false;
            }
        for (size_t b = a + 1; b < prefixes.size(); b++)
            if (track_prefix_overlaps(prefixes[a], prefixes[b])) {
                // Name the first-listed prefix first in the collision error.
                std::string error = "ERR Prefix '";
                error += prefixes[a];
                error += "' overlaps with another provided prefix '";
                error += prefixes[b];
                error += "'. Prefixes for a single client must not overlap.";
                reply_err(op.sink(), error.c_str());
                return false;
            }
    }
    return true;
}

}  // namespace tomo
