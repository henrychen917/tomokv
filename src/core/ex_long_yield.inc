// Included inside ExLoopT. TLS is owned exclusively by this physical executor;
// it allocates nothing while off and adds no bytes to any locked layout.
struct LongYieldPending {
    Task task;
    bool scan = false;
    bool resumed = false;
    ScanYieldState scan_state;
    FlatStore* store = nullptr;
    const char* pin = nullptr;
    std::string integer;
    uint64_t pos = 0, end = 0, first = 0, count = 0;
    uint32_t limit = 0;
    uint8_t first_mask = 255, last_mask = 255;
    uint64_t started = 0, rotation = 0;
    uint64_t last_slice_ns = 0, last_slice_rotation = 0;
    SlowlogArm arm;
    int64_t now_ms = 0;
};
// Serverless fixtures override primitive budgets to exercise boundaries with small data.
#ifdef TOMO_LONG_YIELD_TEST_BUDGETS
inline static thread_local uint32_t long_yield_limit_ = 262144;
inline static thread_local uint32_t long_yield_scan_limit_ = 128;
inline static thread_local uint64_t long_yield_quantum_ns_ = kLongYieldQuantumNs;
#else
static constexpr uint32_t long_yield_limit_ = 262144;
static constexpr uint32_t long_yield_scan_limit_ = 128;
static constexpr uint64_t long_yield_quantum_ns_ = kLongYieldQuantumNs;
#endif
inline static constinit thread_local uint64_t long_yield_rotation_id_ = 0;
inline static constinit thread_local uint64_t long_yield_service_end_ = 0;
inline static constinit thread_local bool long_yield_was_frozen_ = false;
// Explicit owner teardown avoids registering a nontrivial TLS destructor while off.
inline static constinit thread_local std::list<LongYieldPending>* long_yield_pending_ = nullptr;
struct LongYieldContext {
    ExLoopT* loop;
    const Task& task;
    bool suspended = false;
    uint64_t started = 0;
};
bool long_yield_suspended() const {
    return static_cast<LongYieldContext*>(long_yield_hook.context)->suspended;
}
// Same word-wise population count as the ordinary handler; owner-only bytes.
static uint64_t long_yield_popcount(const uint8_t* bytes, size_t length) {
    uint64_t count = 0;
    while (length >= sizeof(uint64_t)) {
        uint64_t word;
        std::memcpy(&word, bytes, sizeof(word));
        count += __builtin_popcountll(word);
        bytes += sizeof(word); length -= sizeof(word);
    }
    while (length--) count += __builtin_popcount(*bytes++);
    return count;
}
// A single step touches at most limit bytes, including masked edge bytes.
// GCC 13 puts the 17-byte POPCNT loop at +0x120. Keep its back edge in the
// same cache line as its target, even when other objects move at link time.
[[gnu::aligned(64)]] static bool long_yield_step(LongYieldPending& p) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(p.pin ? p.pin : p.integer.data());
    const uint64_t stop = std::min(p.end + 1, p.pos + p.limit);
    while (p.pos < stop && (p.pos == p.first || p.pos == p.end)) {
        unsigned mask = 255;
        if (p.pos == p.first) mask &= p.first_mask;
        if (p.pos == p.end) mask &= p.last_mask;
        p.count += __builtin_popcount(bytes[p.pos++] & mask);
    }
    const uint64_t middle_end = std::min(stop, p.end);
    if (p.pos < middle_end) {
        p.count += long_yield_popcount(bytes + p.pos, middle_end - p.pos);
        p.pos = middle_end;
    }
    if (p.pos < stop) {
        p.count += __builtin_popcount(bytes[p.pos++] & p.last_mask);
    }
    return p.pos > p.end;
}
[[gnu::cold]] [[gnu::noinline]] void long_yield_start(LongYieldContext& context, Shard& sh, Op& op,
                      const char* bytes, uint32_t length, int64_t start, int64_t end,
                      bool bits, bool integer) {
    const int64_t total = bits ? int64_t(length) * 8 : length;
    if (start < 0 && end < 0 && start > end) {
        reply_int(op.sink(), 0); return;
    }
    if (start < 0) start += total;
    if (end < 0) end += total;
    start = std::max<int64_t>(start, 0);
    end = std::min<int64_t>(std::max<int64_t>(end, 0), total - 1);
    if (start > end) { reply_int(op.sink(), 0); return; }
    LongYieldPending p;
    p.task = context.task;
    if (p.task.shard < 0) p.task.shard = op.shard;
    p.store = &sh.store();
    p.limit = long_yield_limit_;
    p.rotation = long_yield_rotation_id_;
    p.first = p.pos = bits ? uint64_t(start) >> 3 : start;
    p.end = bits ? uint64_t(end) >> 3 : end;
    if (bits) {
        p.first_mask = uint8_t(255u >> (start & 7));
        p.last_mask = uint8_t(255u << (7 - (end & 7)));
    }
    // Values no larger than N retain the synchronous behavior. Their selected
    // range fits one step. Integer bytes are a private copy, never a stack borrow.
    if (integer) p.integer.assign(bytes, length);
    else p.pin = bytes;
    if (length <= p.limit) {
        long_yield_step(p);
        reply_int(op.sink(), p.count);
        return;
    }
    auto& stats = srv_->long_yield_stats(self_->id());
    stats.slices.fetch_add(1, std::memory_order_relaxed);
    if (long_yield_step(p)) { reply_int(op.sink(), p.count); return; }
    if (!long_yield_pending_) {
        long_yield_pending_ = new std::list<LongYieldPending>;
    }
    p.arm = slowlog_arm_;
    p.started = context.started;
    p.now_ms = cached_now_ms_;
    // Allocate the node first. borrow() has its own rollback on allocation failure.
    if (long_yield_pending_->empty()) {
        long_yield_restart(long_yield_service_end_, now_ns());
        long_yield_was_frozen_ = false;
    }
    p.last_slice_ns = now_ns();
    p.last_slice_rotation = long_yield_rotation_id_;
    ++long_yield_diagnostics.admissions;
    long_yield_diagnostics.owner = self_->id();
    long_yield_pending_->push_back(std::move(p));
    long_yield_diagnostics.pending = long_yield_pending_->size();
    long_yield_diagnostics.pending_max = std::max(long_yield_diagnostics.pending_max,
                                                long_yield_diagnostics.pending);
    auto& pending = long_yield_pending_->back();
    try {
        if (pending.pin) pending.store->borrow(pending.pin);
    } catch (...) {
        long_yield_pending_->pop_back();
        long_yield_diagnostics.pending = long_yield_pending_->size();
        throw;
    }
    stats.commands.fetch_add(1, std::memory_order_relaxed);
    if (pending.pin) stats.pins.fetch_add(1, std::memory_order_relaxed);
    context.suspended = true;
    if (pending.arm.latency_tracking) latency_tracking_part(self_->id(), op, context.started);
}

[[gnu::cold]] [[gnu::noinline]] void long_yield_scan_start(LongYieldContext& context, Shard& sh, Op& op, ScanYieldState&& state) {
    auto& stats = srv_->long_yield_scan_stats(self_->id());
    stats.slices.fetch_add(1, std::memory_order_relaxed);
    if (long_yield_scan_step(sh, op, state)) { long_yield_scan_reply(op, state); return; }
    LongYieldPending p;
    p.task = context.task;
    if (p.task.shard < 0) p.task.shard = op.shard;
    p.scan = true; p.scan_state = std::move(state);
    p.rotation = long_yield_rotation_id_;
    p.arm = slowlog_arm_; p.started = context.started; p.now_ms = cached_now_ms_;
    if (!long_yield_pending_) {
        long_yield_pending_ = new std::list<LongYieldPending>;
    }
    if (long_yield_pending_->empty()) {
        long_yield_restart(long_yield_service_end_, now_ns());
        long_yield_was_frozen_ = false;
    }
    p.last_slice_ns = now_ns();
    p.last_slice_rotation = long_yield_rotation_id_;
    ++long_yield_diagnostics.admissions;
    long_yield_diagnostics.owner = self_->id();
    long_yield_pending_->push_back(std::move(p));
    long_yield_diagnostics.pending = long_yield_pending_->size();
    long_yield_diagnostics.pending_max = std::max(long_yield_diagnostics.pending_max,
                                                long_yield_diagnostics.pending);
    stats.commands.fetch_add(1, std::memory_order_relaxed);
    context.suspended = true;
    if (slowlog_arm_.latency_tracking) latency_tracking_part(self_->id(), op, context.started);
}

template <bool IofusedPrivateQueue = false, bool Track = false>
[[gnu::cold]] [[gnu::noinline]] bool execute_long_yield(const Task& t) {
    if constexpr (!Track)
        if (slowlog_arm_.latency_tracking) return execute_long_yield<IofusedPrivateQueue, true>(t);
    ++long_yield_diagnostics.yielding_entries;
    LongYieldContext yield_context{this, t, false, slowlog_arm_.armed() ? now_ns() : 0};
    struct HookScope {
        LongYieldHook previous;
        HookScope(LongYieldContext& context) : previous(long_yield_hook) {
            Op* public_op = context.task.client && !context.task.scatter && !multi_task_tagged(context.task)
                                ? &context.task.client->rob().at(context.task.op_id) : nullptr;
            bool scan_enabled = context.loop->srv_->thread_mode() == ThreadMode::Fused;
#if defined(TOMO_LONG_YIELD_TEST_BUDGETS) && defined(TOMO_LONG_YIELD_SPLIT_NEGATIVE) && defined(TOMO_SCAN_YIELD_NO_PROGRESS)
            // Preserve the historical split continuation falsifier in a test image only.
            scan_enabled = true;
#endif
            long_yield_hook = {long_yield_limit_ ? public_op : nullptr,
                              scan_enabled && long_yield_scan_limit_ ? public_op : nullptr,
                              long_yield_scan_limit_,
                              [](void* ctx, Shard& sh, Op& op, ScanYieldState&& state) {
                                  auto& context = *static_cast<LongYieldContext*>(ctx);
                                  context.loop->long_yield_scan_start(context, sh, op, std::move(state));
                              },
                              &context,
                              [](void* ctx, Shard& sh, Op& op, const char* bytes, uint32_t length,
                                 int64_t start, int64_t end, bool bits, bool integer) {
                                  auto& context = *static_cast<LongYieldContext*>(ctx);
                                  context.loop->long_yield_start(context, sh, op, bytes, length,
                                                               start, end, bits, integer);
                              }};
        }
        ~HookScope() { long_yield_hook = previous; }
    } hook_scope(yield_context);
    SlowlogTiming timing(t.client && slowlog_arm_.armed() ? &t.client->rob().at(t.op_id) : nullptr,
                         t.client ? t.client->id() : 0, self_->id(),
                         yield_context.started, cached_now_ms_, slowlog_arm_);
    constexpr bool Timed = true;
    constexpr bool LatencyTracking = Track;
    constexpr bool ReadLocalNoEvict = false;
    constexpr bool Yielding = true;
#include "ex_execute.inc"
}
public:
// Compatibility single-step driver for revision 1--3 serverless cases.
// Production split and fused loops use owner_service() below.
uint32_t long_yield_split_pass() {
    const uint32_t work = long_yield_rotation();
    return work ? work : uint32_t(long_yield_pending_ && !long_yield_pending_->empty());
}
// The existing sidecar guard keeps all timing out of the unarmed prologue.
// Keep the previous service end across the entire ordinary rotation, including IO.
[[gnu::cold]] [[gnu::noinline]] void long_yield_note_rotation() {
    auto& d = long_yield_diagnostics;
    if (d.rotation_pending && !d.rotation_serviced) ++d.missed;
    d.rotation_pending = long_yield_pending_ && !long_yield_pending_->empty();
    d.rotation_serviced = false;
    if (d.rotation_pending) {
        ++d.rotations;
        d.owner = self_->id();
        d.retry += !xshard_retries_.empty();
        d.deferred += !ordered_deferred_.empty();
    }
    if (long_yield_pending_) ++long_yield_rotation_id_;
}
void long_yield_begin_rotation() {
    if (!long_yield_pending_) return;
    long_yield_note_rotation();
}
// Runtime policy: one common oldest-first budget for both commands and images.
// Existing rotation() remains the single-step primitive for earlier unit cases.
[[gnu::cold]] [[gnu::noinline]] uint32_t long_yield_service_pending(bool (*ready)(void*) = nullptr, void* context = nullptr, Ring* prepared = nullptr
#ifdef TOMO_SIGNALACCT_WITNESS
    , void (*submitted)(void*) = nullptr, void* witness = nullptr
#endif
) {
    auto& d = long_yield_diagnostics;
    ++d.calls;
    if (!d.rotation_serviced && d.rotation_pending) ++d.serviced;
    d.rotation_serviced = true;
    if (long_yield_pending_->empty()) {
        ++d.empty;
        delete long_yield_pending_; long_yield_pending_ = nullptr;
        return 0;
    }
    const uint64_t now = now_ns();
    if (long_yield_freeze(long_yield_service_end_, long_yield_was_frozen_,
                          now, snapshot_blocks_tasks())) { ++d.frozen; return 1; }
    // Only admitted, nonempty long service reaches this point. Fused IO supplies
    // its network ring; split execution uses its own wake/persistence ring.
#ifdef TOMO_SIGNALACCT_WITNESS
    const uint64_t early_before = d.early_submit_rotations;
#endif
    uint64_t early_ns = 0;
    if (!self_->stop_flag().load(std::memory_order_relaxed))
        early_ns = submit_before_long(prepared ? *prepared : ring_, d,
                                     [] { return now_ns(); });
#ifdef TOMO_SIGNALACCT_WITNESS
    if (submitted && d.early_submit_rotations != early_before) submitted(witness);
#endif
    const uint64_t since = now - long_yield_service_end_ + early_ns;
    const uint32_t rule = kLongYieldRule;
    const auto service = long_yield_service(since, long_yield_quantum_ns_,
        [] { return now_ns(); },
        [&] { return !self_->stop_flag().load(std::memory_order_relaxed) &&
                     long_yield_rotation(false, true); },
        [&] { return !long_yield_pending_->empty(); },
        [&] { return ready ? ready(context) : self_->long_yield_inbound_ready(); }, rule);
    d.gave_way += service.gave_way;
    if (service.slices) ++d.ran;
    else if (self_->stop_flag().load(std::memory_order_relaxed)) ++d.stopped;
    else ++d.frozen; // freeze may begin between admission and the slice
    long_yield_service_end_ = now_ns();
    auto& stats = srv_->long_yield_service_stats(self_->id());
    stats.rule_slices[rule].fetch_add(service.slices, std::memory_order_relaxed);
    stats.slices.fetch_add(service.slices, std::memory_order_relaxed);
    stats.timed.fetch_add(service.timed, std::memory_order_relaxed);
    stats.drained.fetch_add(service.drained, std::memory_order_relaxed);
    if (service.elapsed > stats.max_ns.load(std::memory_order_relaxed))
        stats.max_ns.store(service.elapsed, std::memory_order_relaxed);
    const bool pending = !long_yield_pending_->empty();
    if (!pending) { delete long_yield_pending_; long_yield_pending_ = nullptr; }
    return uint32_t(service.slices) + pending;
}
// Cold park audit; report an attempted park without allowing pending work to sleep.
bool long_yield_park_pending() const {
    if (held_pending()) return true;
    if (!long_yield_pending_ || long_yield_pending_->empty()) return false;
    ++long_yield_diagnostics.park_pending;
    return true;
}
// Existing null-sidecar guard leaves the unarmed batch path unchanged.
__attribute__((always_inline)) inline uint32_t long_yield_owner_service(bool (*ready)(void*) = nullptr, void* context = nullptr, Ring* prepared = nullptr
#ifdef TOMO_SIGNALACCT_WITNESS
    , void (*submitted)(void*) = nullptr, void* witness = nullptr
#endif
) {
    if (!long_yield_pending_) return 0;
    return long_yield_service_pending(ready, context, prepared
#ifdef TOMO_SIGNALACCT_WITNESS
        , submitted, witness
#endif
    );
}
// Single-slice primitive when oldest=true; otherwise retain the original
// rotation driver for revision 1--3 tests and complete abandonment on shutdown.
uint32_t long_yield_rotation(bool abandon = false, bool oldest = false) {
    if (abandon) held_admit_all(r7::BarrierAdmissions);
    if (!long_yield_pending_) return 0;
    if (long_yield_pending_->empty()) {
        if (abandon) { delete long_yield_pending_; long_yield_pending_ = nullptr; }
        return 0;
    }
    Server::ClientWorkScope work(*srv_, self_->id());
    uint32_t n = 0;
    for (auto it = long_yield_pending_->begin(); it != long_yield_pending_->end();) {
        auto& p = *it;
        auto& stats = p.scan ? srv_->long_yield_scan_stats(self_->id())
                             : srv_->long_yield_stats(self_->id());
        if (!abandon && !oldest && p.rotation == long_yield_rotation_id_) { ++it; continue; }
        // BITCOUNT owns immutable bytes; SCAN must wait through a snapshot's
        // task freeze before consulting the live table again.
        if (!abandon && snapshot_blocks_tasks() && (oldest || p.scan)) {
            if (oldest) {
                long_yield_freeze(long_yield_service_end_, long_yield_was_frozen_,
                                  now_ns(), true);
                return n;
            }
            ++it; continue;
        }
        if (!abandon) {
            const uint64_t stamp = now_ns();
            auto& d = long_yield_diagnostics;
            const uint64_t gap = stamp - p.last_slice_ns;
            if (p.resumed) {
            d.gap_max_ns = std::max(d.gap_max_ns, gap);
            d.gap_max_rotations = std::max(d.gap_max_rotations,
                                          long_yield_rotation_id_ - p.last_slice_rotation);
            unsigned bucket = 0;
            for (uint64_t limit = 1000; bucket < 5 && gap > limit; limit *= 10) ++bucket;
            ++d.gap_hist[bucket];
            }
            p.resumed = true;
            p.last_slice_ns = stamp;
            p.last_slice_rotation = long_yield_rotation_id_;
        }
        p.rotation = long_yield_rotation_id_;
        ++n;
        // ExDrain cannot hand off a store until this sidecar is empty.
        if (srv_->worker_of_shard(p.task.shard) != self_->id()) std::abort();
        const uint64_t started = p.arm.latency_tracking ? latency_tracking_start() : 0;
        bool finished = abandon;
        auto wb_slow = wb_slow_scope(!abandon);
        if (!abandon) {
            stats.resumptions.fetch_add(1, std::memory_order_relaxed);
            stats.slices.fetch_add(1, std::memory_order_relaxed);
#ifndef TOMO_LONG_YIELD_NO_PROGRESS
            if (p.scan) {
#ifndef TOMO_SCAN_YIELD_NO_PROGRESS
                Shard& sh = srv_->shard(p.task.shard);
                sh.set_cached_now_ms(cached_now_ms_, cached_lru_clock_);
                finished = long_yield_scan_step(sh,
                    p.task.client->rob().at(p.task.op_id), p.scan_state);
                sh.publish_size();
#endif
            } else finished = long_yield_step(p);
#endif
        }
        if (p.arm.latency_tracking && !abandon)
            latency_tracking_part(self_->id(), p.task.client->rob().at(p.task.op_id), started);
        if (!finished) {
            if (oldest) return n;
            ++it; continue;
        }
        Op& op = p.task.client->rob().at(p.task.op_id);
        if (abandon) reply_err(op.sink(), "ERR server shutting down");
        else if (p.scan) long_yield_scan_reply(op, p.scan_state);
        else reply_int(op.sink(), p.count);
        if (p.pin) {
            p.store->unborrow(p.pin);
            stats.pins.fetch_sub(1, std::memory_order_relaxed);
        }
        if (p.arm.armed())
            slowlog_record(self_->id(), p.task.client->id(), op, now_ns() - p.started,
                           p.now_ms, p.arm, true, p.started);
        if (p.arm.latency_tracking) {
            if (abandon) latency_tracking_forget(op);
            else latency_tracking_retire(self_->id(), op);
        }
        Client* client = p.task.client;
        const bool scan = p.scan;
        // Erase all borrowed state before Done permits the IO owner to retire.
        it = long_yield_pending_->erase(it);
        long_yield_diagnostics.pending = long_yield_pending_->size();
        if (scan && !abandon && aof_manager_ && aof_manager_->defer_completion(self_->id(), op, client)) {
            if (oldest) return n;
            continue;
        }
        op.state.store(OpState::Done, std::memory_order_release);
        notify_sender(client);
        if (oldest) return n;
    }
    if (abandon) { delete long_yield_pending_; long_yield_pending_ = nullptr; }
    return n;
}
private:
