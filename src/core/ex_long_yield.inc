// Included inside ExLoop. TLS is owned exclusively by this physical executor;
// it allocates nothing while off and adds no bytes to any locked layout.
struct LongYieldPending {
    Task task;
    cost::Ticket ticket;
    LongWork work;
    uint64_t sequence = 0;
    uint8_t weight = 0;  // log2 of the time that it will take, as far as that is known when it pauses
    bool emitting = false;
    bool gather = false;  // one owner's part of a scatter: at its end the part is over, not the reply
    uint64_t scan_cut = UINT64_MAX, scan_origin = 0;
    bool scan = false;
    bool resumed = false;
    bool failed = false;
    ScanYieldState scan_state;
    FlatStore* store = nullptr;
    const char* pin = nullptr;
    uint64_t pinned = 0;  // bytes at `pin`
    std::shared_ptr<TextVersions::Version> version;
    std::string integer;
    uint64_t pos = 0, end = 0, first = 0, count = 0;
    uint32_t limit = 0;
    uint8_t first_mask = 255, last_mask = 255;
    uint64_t started = 0, rotation = 0;
    uint64_t last_slice_ns = 0, last_slice_rotation = 0;
    SlowlogArm arm;
    int64_t now_ms = 0;
    // A plain command that reads nothing any more but what it owns.
    bool past_read_point() const { return !scan && !task.scatter; }
};
// The paused commands of this worker by their size (`weight`: within a factor of two), and of one size in
// the order of their arrival. The turns go round the sizes, and of a size to the first. So a small command
// waits for those of its own size and never for a large one, no number of small ones keeps a large one
// waiting, and of many alike one is finished after the other. Were they all to go on together, all their
// replies would lie in memory half done, and the first be ready as late as the last; like this there is
// one in the making per size, and between a slice and an hour there are thirty.
struct LongYieldQueue : std::list<LongYieldPending> {
    static constexpr unsigned kWeights = 64;
    uint64_t weights = 0;                   // which there are, ...
    std::array<iterator, kWeights> last{};  // ... and the last command of each
    LongYieldPending* newest = nullptr;
    iterator holder{};               // whose turn it is, once it is `taken`
    bool taken = false;
    unsigned weight = kWeights - 1;  // of the last turn
    uint64_t through = 0;   // the commands that were here when the present service began, ...
    size_t captured = 0;    // ... and how many of them are left

    LongYieldPending& add(LongYieldPending&& p) {
        const unsigned w = p.weight;
        const uint64_t before = weights & (UINT64_MAX >> (kWeights - 1 - w));  // as light, or lighter
        last[w] = insert(before ? std::next(last[std::bit_width(before) - 1]) : begin(), std::move(p));
        weights |= uint64_t{1} << w;
        newest = &*last[w];
        return *newest;
    }
    iterator remove(iterator it) {
        const unsigned w = it->weight;
        if (last[w] == it) {
            if (it != begin() && std::prev(it)->weight == w) last[w] = std::prev(it);
            else weights &= ~(uint64_t{1} << w);
        }
        if (taken && holder == it) taken = false;
        if (captured && it->sequence <= through) --captured;
        return erase(it);
    }
    iterator turn() {
        if (std::exchange(taken, true)) return holder;
        const uint64_t heavier = weight + 1 < kWeights ? weights & (UINT64_MAX << (weight + 1)) : 0;
        weight = std::countr_zero(heavier ? heavier : weights);
        const uint64_t lighter = weights & ((uint64_t{1} << weight) - 1);
        return holder = lighter ? std::next(last[std::bit_width(lighter) - 1]) : begin();
    }
};
// Serverless fixtures override primitive budgets to exercise boundaries with small data.
#ifdef TOMO_LONG_YIELD_TEST_BUDGETS
inline static thread_local uint32_t long_yield_limit_ = 262144;
inline static thread_local uint32_t long_yield_scan_limit_ = 128;
#else
// The cold issue unit is one native vector, including masked edge bytes.
#if defined(__AVX512F__)
static constexpr uint32_t long_yield_limit_ = sizeof(uint64_t) * 8;
#elif defined(__AVX2__)
static constexpr uint32_t long_yield_limit_ = sizeof(uint64_t) * 4;
#else
static constexpr uint32_t long_yield_limit_ = sizeof(uint64_t);
#endif
static constexpr uint32_t long_yield_scan_limit_ = 1;
#endif
inline static constinit thread_local uint64_t long_yield_rotation_id_ = 0;
inline static constinit thread_local uint64_t long_yield_service_end_ = 0;
inline static constinit thread_local bool long_yield_was_frozen_ = false;
inline static constinit thread_local LongYieldAccount long_yield_account_{};
inline static constinit thread_local bool long_yield_idle_ = true;  // held_owner_service: nothing was waiting
inline static constinit thread_local LongYieldQuiet long_yield_quiet_{};
// Time in which the kernel did not run this worker (the quota of a container, a busy host, a stopped
// machine) is nobody's turn. The two clocks are compared only after a pass that was longer than a quiet
// service: a shorter one cannot hide a stop that matters, and the comparison is a call into the kernel.
inline static constinit thread_local uint64_t long_yield_wall_ = 0, long_yield_cpu_ = 0;
static uint64_t long_yield_stopped(uint64_t now) {
#if defined(TOMO_HELD_UNIT) || defined(TOMO_LONG_YIELD_TEST_BUDGETS)
    return (void)now, 0;  // fixtures bring a clock of their own
#endif
    timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) return 0;
    const uint64_t cpu = uint64_t(ts.tv_sec) * 1'000'000'000 + uint64_t(ts.tv_nsec);
    const uint64_t wall = now - long_yield_wall_, ran = cpu - long_yield_cpu_;
    const bool first = !long_yield_wall_;
    long_yield_wall_ = now;
    long_yield_cpu_ = cpu;
    return first || wall <= ran ? 0 : wall - ran;
}
// The first paused command after a quiet time: nobody is owed anything, and a worker that slept
// because it had nothing to do was not stopped.
static void long_yield_even() {
    long_yield_account_ = {};
    long_yield_wall_ = 0;
}
// Explicit owner teardown avoids registering a nontrivial TLS destructor while off.
inline static constinit thread_local LongYieldQueue* long_yield_pending_ = nullptr;
// A turn goes to one paused command, as long as it lasts: to change the command means to fetch its state,
// its version and its reply buffer, and once per slice that would cost more than the slice.
static void long_yield_turn_over() {
    if (long_yield_pending_) long_yield_pending_->taken = false;
}
// How long `units` of this kind will take here, at the best rate seen. Not at the last one: after a slice
// that was interrupted a small command would count as a large one. Commands that are alike count alike.
static uint8_t long_yield_weight(slices::Kind kind, uint64_t units) {
    const auto& target = slices::targets[kind];
    const auto ns = target.best_units ? slices::Wide(units) * target.best_ns / target.best_units : slices::Wide(units);
    return uint8_t(std::min<int>(std::bit_width(uint64_t(std::min<slices::Wide>(ns, UINT64_MAX))),
                                 LongYieldQueue::kWeights - 1));
}
// The turn of paused work that begins now, after the others were served since `end`. Both services take
// it from here, this one and held_owner_service of the reordering engine.
struct LongYieldTurn {
    uint64_t length;  // guaranteed
    uint64_t quiet;   // and as long as nothing else is visible
    bool now;         // false: carried over, the others go on
};
// What this worker has done for others so far: commands parsed, run or answered, bytes of its connections.
// A pass that leaves the sum as it was has found nothing.
inline static constinit thread_local uint64_t long_yield_done_ = 0;
template <class Competing>
LongYieldTurn long_yield_turn(uint64_t now, uint64_t end, Competing&& competing) {
    const auto& sig = self_->sig();
    const uint64_t done = uint64_t(sig.ops) + sig.net_input_bytes.load(std::memory_order_relaxed) +
                          sig.net_output_bytes.load(std::memory_order_relaxed);
    const bool found = std::exchange(long_yield_done_, done) != done;
    uint64_t passed = now - end;
    const uint64_t quiet = long_yield_quiet_.span(passed, found, slices::piece, slices::tick);
    slices::aside.pass = long_yield_quiet_.look();
    // A stop that is no longer than what paused work may take anyway does not matter.
    if (passed > std::max(quiet, slices::threshold)) passed -= std::min(passed, long_yield_stopped(now));
#ifdef TOMO_HELD_UNIT
    const uint64_t slice = 0;  // a fixture with a clock of its own: any time is worth one
#else
    const uint64_t slice = slices::piece;
#endif
    const bool both = competing();
    float part = 1;
    if (auto* share = srv_->time_share()) {
        share->passed(share->owner(self_->id()), long_yield_busy(now), passed, both);
        part = share->part.load(std::memory_order_relaxed);
    }
    const uint64_t length = long_yield_account_.turn(passed, slice, both, part);
    return {length, quiet, length || !competing()};
}
// The turn is over. With --reorder 1 the whole server learns from it how to share the time (time_share.h).
// For DEBUG LONG-YIELD-DIAGNOSTICS: the times that this worker goes by.
static void long_yield_note() {
    auto& d = long_yield_diagnostics;
    d.gather_ns = slices::threshold;
    d.piece_ns = std::max(slices::piece, long_yield_quiet_.look());
    d.look_ns = long_yield_quiet_.look();
}
void long_yield_settle(uint64_t served, bool both) {
    long_yield_account_.settle(served, both);
    auto* share = srv_->time_share();
    if (!share) return;
    auto& mine = share->owner(self_->id());
    if (share->served(mine, served, both)) srv_->time_share_turn(mine, now_ns());
}
// A clock that stands still while this worker sleeps.
uint64_t long_yield_busy(uint64_t now) const { return now - std::min<uint64_t>(now, self_->sig().idle_ns); }
// While medium reads run with the others, a gather that had some is a turn of theirs.
[[gnu::noinline]] void long_yield_mixed(TimeShare& share, uint32_t n) {
    auto& mine = share.owner(self_->id());
    if (!share.mixed(mine, n)) return;
    const uint64_t now = now_ns();
    if (share.gathered(mine, long_yield_busy(now), srv_->fused_drain_budget(self_->id()).sweep->generation))
        srv_->time_share_turn(mine, now);
}
// How far one slice of a turn goes. While others wait: as far as what is left of the guarantee. When nobody
// does, piece by piece with only a look between (slices::Stretch), for the rest of the quiet service. Both
// services take their slices from here.
struct LongYieldSlice {
    const bool others;
    const uint64_t piece;
    slices::Grant grant;
    template <class Competing>
    LongYieldSlice(Competing& competing, uint64_t left, uint64_t rest)
        // Behind the guarantee nothing was waiting a moment ago, or there would be no further slice.
        : others(left && competing()),
          // No shorter than a look: who comes waits for a pass anyway.
          piece(std::max({slices::piece, long_yield_quiet_.look(), uint64_t{1}})),
          grant(others ? left : slices::threshold ? piece : UINT64_MAX) {
        // One piece more than there is room for: a stretch that was a little faster than the last one would
        // leave a short rest, and that is a slice again.
        if (!others && slices::threshold)
            slices::stretch = {[](void* raw) { return (*static_cast<Competing*>(raw))(); }, &competing, rest / piece};
    }
    ~LongYieldSlice() { slices::stretch = {}; }
};
inline static constinit thread_local uint64_t long_yield_sequence_ = 0;
inline static constinit thread_local uint64_t long_yield_slice_start_ = 0;  // where the service has just read the clock
inline static constinit thread_local bool servicing_slices_ = false;
struct ServiceSet {
    uint64_t through = long_yield_sequence_;
    ServiceSet() {
        servicing_slices_ = true;
        if (!long_yield_pending_) return;
        long_yield_pending_->through = through;
        long_yield_pending_->captured = long_yield_pending_->size();
    }
    ~ServiceSet() { servicing_slices_ = false; }
    bool pending() const { return long_yield_pending_ && long_yield_pending_->captured; }
    bool arrivals() const { return through != long_yield_sequence_; }
};
struct LongYieldContext {
    ExLoop* loop;
    const Task& task;
    bool suspended = false;
    uint64_t started = 0;
    slices::Measurement measure{};
};
bool long_yield_suspended() const {
    return static_cast<LongYieldContext*>(long_yield_hook.context)->suspended;
}
// Counts from p.pos up to `stop`; those bytes lie together at `bytes`.
static void long_yield_count(LongYieldPending& p, const uint8_t* bytes, uint64_t stop) {
    while (p.pos < stop && (p.pos == p.first || p.pos == p.end)) {
        unsigned mask = 255;
        if (p.pos == p.first) mask &= p.first_mask;
        if (p.pos == p.end) mask &= p.last_mask;
        p.count += __builtin_popcount(*bytes++ & mask);
        ++p.pos;
    }
    const uint64_t middle_end = std::min(stop, p.end);
    if (p.pos < middle_end) {
        p.count += count_bits(bytes, middle_end - p.pos);
        bytes += middle_end - p.pos;
        p.pos = middle_end;
    }
    if (p.pos < stop) {
        p.count += __builtin_popcount(*bytes & p.last_mask);
        ++p.pos;
    }
}
// A single step touches at most limit bytes, including masked edge bytes.
static bool long_yield_step(LongYieldPending& p) {
    const char* bytes = p.pin ? p.pin : p.integer.data();
    const uint64_t stop = std::min(p.end + 1, p.pos + p.limit);
    while (p.pos < stop) {
        const auto run = text_run(p.version.get(), bytes, p.pos, stop - p.pos);
        long_yield_count(p, reinterpret_cast<const uint8_t*>(run.p), p.pos + run.n);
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
    p.weight = long_yield_weight(slices::Bits,(p.end - p.pos) / long_yield_limit_ + 1);
    if (bits) {
        p.first_mask = uint8_t(255u >> (start & 7));
        p.last_mask = uint8_t(255u << (7 - (end & 7)));
    }
    if (integer) p.integer.assign(bytes, length);
    else p.pin = bytes, p.pinned = length;
    if (!is_long(slices::Bits,(p.end - p.pos) / long_yield_limit_ + 1)) {
        auto& stats = srv_->long_yield_stats(self_->id());
        if (length > long_yield_limit_) stats.slices.fetch_add(1, std::memory_order_relaxed);
        if (bit_slice(p,context.measure)) { reply_int(op.sink(), p.count); return; }
    }
    queue_slice(context,op,std::move(p));
}
// A command that is long only takes its place among the paused ones, and begins when it has the turn. To begin
// it in the gather that it came with would keep the others there waiting without a look, and mean to leave the
// one that has the turn, and its lines, twice for nothing.
static bool is_long(slices::Kind kind, uint64_t units) {
#ifdef TOMO_LONG_YIELD_TEST_BUDGETS
    return (void)kind, (void)units, false;
#else
    return units > slices::targets[kind].units;
#endif
}
static bool bit_slice(LongYieldPending& p, slices::Measurement& measure) {
#ifndef TOMO_LONG_YIELD_TEST_BUDGETS
    const auto unit = long_yield_limit_;
    const auto vectors = std::min(UINT32_MAX/unit,
        slices::targets[slices::Bits].issue((p.end-p.pos+unit)/unit,slices::grant));
    p.limit = vectors*unit;
    const uint64_t begin = p.pos;
    bool over;
    do over = long_yield_step(p);
    while (!over && slices::stretch.go_on());
    if (p.pos-begin >= p.limit) measure = {slices::Bits,(p.pos-begin)/unit};
    return over;
#else
    (void)measure;
    return long_yield_step(p);
#endif
}
static bool scan_slice(Shard& sh, Op& op, LongYieldPending& p, slices::Measurement& measure) {
    auto& state = p.scan_state;
#ifdef TOMO_LONG_YIELD_TEST_BUDGETS
    (void)measure;
    if (!long_yield_scan_step(sh,op,state)) return false;
    long_yield_scan_reply(op,state);
    return true;
#else
    if (!p.emitting) {
        const auto before = state.progress[0];
        bool done;
        do {
            // The homes of one piece. The call ends by the keys it has examined, not by its homes.
            state.limit = slices::targets[slices::Scan].issue(UINT32_MAX,slices::grant);
            done = long_yield_scan_step(sh,op,state);
        } while (!done && slices::stretch.go_on());
        measure = {slices::Scan, state.progress[0]-before};
        if (!done) return false;
        // Cursor and cardinality are known. Copy only a measured number of
        // owned strings into the reply on each subsequent turn.
        char buf[24];
        const auto length = u64_to_dec(buf,state.cursor);
        reply_array_header(op.sink(),2);
        reply_bulk(op.sink(),Slice(buf,length));
        reply_array_header(op.sink(),state.keys.size());
        p.emitting = true;
        return state.keys.empty();
    }
    const uint64_t begin = p.pos;
    bool over;
    do {
        for (auto left = slices::targets[slices::ScanReply].issue(state.keys.size()-p.pos,slices::grant); left; --left) {
            auto& key = state.keys[p.pos++];
            reply_bulk(op.sink(),Slice(key));
            std::string{}.swap(key);
        }
        over = p.pos == state.keys.size() || op.reply.failed();
    } while (!over && slices::stretch.go_on());
    measure = {slices::ScanReply,p.pos-begin};
    return over;
#endif
}
static bool work_slice(Op& op, LongYieldPending& p, slices::Measurement& measure) {
    const auto kind = p.work.kind();
    const auto units = slices::targets[kind].issue(UINT64_MAX,slices::grant);
    uint64_t used = 0;
    bool done = false;
    try {
        done = p.work.run(units,used);
    } catch (const std::bad_alloc&) {
        op.clear_reply();
        reply_err(op.sink(),"ERR out of memory");
        return true;
    }
    measure = {kind,used};
    return done || op.reply.failed();
}
// Allocate the node before borrowing. No ownership transfer on a failed push.
[[gnu::noinline]] void queue_slice(LongYieldContext& context, Op& op, LongYieldPending&& p) {
    cost_gap();
    p.task = context.task;
    if (p.task.shard < 0) p.task.shard = op.shard;
    p.rotation = long_yield_rotation_id_;
    p.arm = slowlog_arm_;
    p.started = context.started;
    p.now_ms = cached_now_ms_;
    if (!long_yield_pending_) long_yield_pending_ = new LongYieldQueue;
    p.sequence = ++long_yield_sequence_;
    p.last_slice_ns = now_ns();
    if (long_yield_pending_->empty()) {
        long_yield_restart(long_yield_service_end_, p.last_slice_ns);
        long_yield_was_frozen_ = false;
        long_yield_even();
    }
    p.last_slice_rotation = long_yield_rotation_id_;
    auto& pending = long_yield_pending_->add(std::move(p));
    try {
        if (pending.pin) pending.version = pending.store->pin_text(pending.pin, pending.pinned);
    } catch (...) {
        long_yield_pending_->remove(long_yield_pending_->last[pending.weight]);
        throw;
    }
    ++long_yield_diagnostics.admissions;
    long_yield_diagnostics.owner = self_->id();
    long_yield_diagnostics.pending = long_yield_pending_->size();
    long_yield_diagnostics.pending_max = std::max(long_yield_diagnostics.pending_max,
                                                long_yield_diagnostics.pending);
    auto& stats = pending.scan ? srv_->long_yield_scan_stats(self_->id())
                               : srv_->long_yield_stats(self_->id());
    stats.commands.fetch_add(1, std::memory_order_relaxed);
    if (pending.pin || pending.work) stats.pins.fetch_add(1, std::memory_order_relaxed);
    context.suspended = true;
    // From here on this command reads only what it owns: pinned bytes, a copied integer, the rows
    // of a collection. Its connection may give the read point back that it holds for it
    // (Client::paused_reads; the IO thread looks when it is told). A SCAN goes on reading keys at
    // its cut and says nothing. Nor does a part of a scatter: that has a cut of its own, and the IO
    // thread does not count it among the reads at the connection's point.
    if (pending.past_read_point()) {
        pending.task.client->paused_reads().fetch_add(1);
        notify_sender(pending.task.client);
    }
    if (pending.arm.latency_tracking) latency_tracking_part(self_->id(), op, context.started);
}
[[gnu::cold]] [[gnu::noinline]] void long_yield_scan_start(LongYieldContext& context, Shard& sh, Op& op, ScanYieldState&& state) {
    srv_->long_yield_scan_stats(self_->id()).slices.fetch_add(1,std::memory_order_relaxed);
    LongYieldPending p;
    p.scan = true;
    // The plain execution scope is gone on resumption. Preserve the view
    // selected at the first resolving access, even on a table with no
    // records yet. A lean strict operation has no publication stamp.
    p.scan_origin = context.task.client->id();
    p.scan_cut = sh.store().atomic_read_epoch();
    if (p.scan_cut == UINT64_MAX && op.has_read_cut())
        p.scan_cut = op.read_cut(srv_->atomic_snapshot());
    p.scan_state = std::move(state);
    p.weight = long_yield_weight(slices::Scan,p.scan_state.remaining);
    if (!scan_slice(sh,op,p,context.measure)) queue_slice(context,op,std::move(p));
}
[[gnu::noinline]] void work_start(LongYieldContext& context,Op& op,LongRequest&& request) {
    LongYieldPending p;
    p.weight = long_yield_weight(request.first,request.units);
    p.work = std::move(request.work);
    p.work.begin(request.first);
    if (!is_long(request.first,request.units)) {
        srv_->long_yield_stats(self_->id()).slices.fetch_add(1,std::memory_order_relaxed);
        if (work_slice(op,p,context.measure)) return;
    }
    queue_slice(context,op,std::move(p));
}
// A reader on a plain row left a request in long_yield_hook.request (cmd/long_yield.h). Run its
// first slice and capture the rest, as for a row under the hook. True: the
// reply and Done now belong to the list of continuations. False: the first slice finished it.
[[gnu::cold]] [[gnu::noinline]] bool plain_capture(const Task& t, Op& op) {
    std::unique_ptr<LongRequest> request(std::exchange(long_yield_hook.request, nullptr));
    const uint64_t start = now_ns();
    LongYieldContext context{this, t, false, slowlog_arm_.armed() ? start : 0};
    work_start(context,op,std::move(*request));
    context.measure.finish(start,now_ns());
    return context.suspended;
}
// The same for a scatter: its part here (`gather`), or, on the last owner, the answer.
[[gnu::cold]] [[gnu::noinline]] bool scatter_capture(const Task& t, Op& op, bool gather) {
    if (!plain_capture(t,op)) return false;
    long_yield_pending_->newest->gather = gather;
    return true;
}
// A part that went on in slices is over: what execute() does after xshard_execute.
[[gnu::cold]] [[gnu::noinline]] void scatter_part_done(const Task& t) {
    Op& op = t.client->rob().at(t.op_id);
#if TOMO_STRICT_BUILD
    order::ExecutionScope ord_scope(self_->id(), &op);
#endif
    const auto finished = xshard_complete(*srv_, *self_, ring_, t, op);
    if (finished == ScatterFinish::Waiting) return;
    if (finished == ScatterFinish::Paused) {
        if (scatter_capture(t,op,false)) return;
    } else if (finished != ScatterFinish::Final) std::abort();  // a read has no commit and no retry
    if (aof_manager_ && aof_manager_->defer_completion(self_->id(), op, t.client, nullptr)) {
        if (t.client->wants_executed()) notify_sender(t.client);
        return;
    }
    op.state.store(OpState::Done, std::memory_order_release);
    notify_sender(t.client);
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
            long_yield_hook = {long_yield_limit_ ? public_op : nullptr,
                              long_yield_scan_limit_ ? public_op : nullptr,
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
                              },
                              [](void* ctx, Op& op, LongRequest&& request) {
                                  auto& context = *static_cast<LongYieldContext*>(ctx);
                                  context.loop->work_start(context,op,std::move(request));
                              }};
        }
        ~HookScope() { long_yield_hook = previous; }
    } hook_scope(yield_context);
    SlowlogTiming timing(t.client && slowlog_arm_.armed() ? &t.client->rob().at(t.op_id) : nullptr,
                         t.client ? t.client->id() : 0, self_->id(),
                         yield_context.started, cached_now_ms_, slowlog_arm_);
    constexpr bool Timed = true;
    constexpr bool LatencyTracking = Track;
    constexpr bool Yielding = true;
    constexpr Parts* others = nullptr;
#include "ex_execute.inc"
}
public:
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
// One turn of the paused commands (long_yield_turn), for the one that LongYieldQueue names.
// Existing rotation() remains the single-step primitive for earlier unit cases.
[[gnu::cold]] [[gnu::noinline]] uint32_t long_yield_service_pending(bool (*ready)(void*) = nullptr, void* context = nullptr, Ring* prepared = nullptr
#ifdef TOMO_SIGNALACCT_WITNESS
    , void (*submitted)(void*) = nullptr, void* witness = nullptr
#endif
) {
    auto& d = long_yield_diagnostics;
    if (servicing_slices_) return 1;
    ServiceSet captured;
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
    auto competing = [&] {
        return captured.arrivals() || (ready ? ready(context) : self_->long_yield_inbound_ready());
    };
    const auto turn = long_yield_turn(now, long_yield_service_end_, competing);
    if (!turn.now && !self_->stop_flag().load(std::memory_order_relaxed)) {
        long_yield_service_end_ = now;  // counted in the account, not lost
        return 1;
    }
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
    const uint32_t rule = kLongYieldRule;
    bool ran = false;
    // To the other workers this one is slow for the whole turn. Opened and closed for every slice, that
    // scope wrote twice per slice to a line that all of them use.
    struct Slow {
        ExLoop& loop;
        bool open = false;
        union { wblat::SlowScope scope; };  // built in place: it counts its own nesting and must not be copied
        explicit Slow(ExLoop& l) : loop(l) {}
        ~Slow() { off(); }
        void on() {
            if (!std::exchange(open, true)) new (&scope) wblat::SlowScope(loop.wb_slow_scope(true));
        }
        void off() {
            if (std::exchange(open, false)) scope.~SlowScope();
        }
    } slow(*this);
    const uint64_t budget = std::max(turn.length + early_ns, turn.quiet);
    const auto service = long_yield_service(turn.length + early_ns, turn.quiet,
        [] { return now_ns(); },
        [&](uint64_t left, uint64_t start) {
            if (self_->stop_flag().load(std::memory_order_relaxed) ||
                (ran && srv_->drain_control_pending(live_config_version_))) return false;
            ran = true;
            LongYieldSlice slice(competing, left, budget - std::min(budget, start - now));
            long_yield_slice_start_ = start;
            slow.on();
            const auto before = long_yield_pending_->size();
            const bool went = long_yield_rotation(false,true) != 0;
            long_yield_slice_start_ = 0;  // a rotation that was frozen has not used it
            // A finished reply is announced when the scope opens again, not at the end of the turn.
            if (long_yield_pending_->size() < before) slow.off();
            return went;
        }, [&] { return captured.pending(); }, competing, rule, LongYieldNoReady{}, slices::tick);
    slow.off();
    long_yield_settle(service.elapsed, service.gave_way || competing());
    long_yield_turn_over();
    d.gave_way += service.gave_way;
    if (service.slices) ++d.ran;
    else if (self_->stop_flag().load(std::memory_order_relaxed)) ++d.stopped;
    else ++d.frozen; // freeze may begin between admission and the slice
    long_yield_service_end_ = now_ns();
    long_yield_note();
    auto& stats = srv_->long_yield_service_stats(self_->id());
    stats.rule_slices[rule].fetch_add(service.slices, std::memory_order_relaxed);
    stats.slices.fetch_add(service.slices, std::memory_order_relaxed);
    stats.timed.fetch_add(service.timed, std::memory_order_relaxed);
    stats.drained.fetch_add(service.drained, std::memory_order_relaxed);
    if (service.elapsed > stats.max_ns.load(std::memory_order_relaxed))
        stats.max_ns.store(service.elapsed, std::memory_order_relaxed);
    announce();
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
    pull::OwnerSpan account_owner;
    return long_yield_service_pending(ready, context, prepared
#ifdef TOMO_SIGNALACCT_WITNESS
        , submitted, witness
#endif
    );
}
// One turn as an owner for a worker that waits inside a command (ThreadCtx::progress_fused_executor): what a
// rotation of the IO loop does for the owner, a pass and then the turn of the paused long commands. No rotation
// comes before the wait is over, and what this worker waits for can be one of them: a save waits for the reads
// that are under way. The armed boot has its own (r7_fused_progress_pass).
uint32_t fused_progress_pass() {
    const uint32_t did = fused_baseline_pass();
    return did + long_yield_owner_service();
}
// With `oldest` one slice of the command whose turn it is; otherwise retain the original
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
    for (auto it = oldest ? long_yield_pending_->turn() : long_yield_pending_->begin();
         it != long_yield_pending_->end();) {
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
            const uint64_t given = std::exchange(long_yield_slice_start_, 0);
            const uint64_t stamp = given ? given : now_ns();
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
        pull::Resumption account_slice(p.task.shard, p.last_slice_ns, abandon);
        /* TOMO_TOOL_R7 start */const uint64_t started = p.arm.latency_tracking ? latency_tracking_start() : 0;/* TOMO_TOOL_END start */
        bool finished = abandon;
        auto wb_slow = wb_slow_scope(!abandon);
        // A resumed slice consumes no new draw. Use the mandatory service
        // bracket, excluding time spent on the continuation list.
        const auto slice_start = p.last_slice_ns;
        slices::Measurement measure{};
        if (!abandon) {
            slice_measures(srv_->fused_drain_budget(self_->id()).sweep->cost);
        }
        // No slice is shorter than a piece, however little of the turn is left.
        slices::Grant whole(std::max(slices::grant, slices::piece));
        auto charge = [&](cost::Ticket& ticket) {
            auto& worker = srv_->reorder_learning()->workers[self_->id()];
            if (abandon) {
                if (ticket) worker.censor();
                return;
            }
            const auto end = now_ns();
            account_slice.finish(end);
            measure.finish(slice_start,end);
            const auto service = end-slice_start;
            worker.charge_slice(service);
            if (service > long_yield_diagnostics.slice_max_ns) {
                long_yield_diagnostics.slice_max_ns = service;
                long_yield_diagnostics.slice_max_kind = measure.kind;
            }
            if (ticket) ticket.add(service);
        };
        if (!abandon) {
            stats.resumptions.fetch_add(1, std::memory_order_relaxed);
            stats.slices.fetch_add(1, std::memory_order_relaxed);
#ifndef TOMO_LONG_YIELD_NO_PROGRESS
            if (p.scan) {
#ifndef TOMO_SCAN_YIELD_NO_PROGRESS
                Shard& sh = srv_->shard(p.task.shard);
                auto& store = sh.store();
                struct ReadScope {
                    FlatStore& store;
                    uint64_t cut, origin;
                    ~ReadScope() { store.atomic_set_read_context(cut,origin); }
                } restore{store,store.atomic_read_epoch(),store.atomic_read_origin_conn_id()};
                // Nobody has kept the cut between two slices if the command came alone.
                store.atomic_set_read_context(std::max(p.scan_cut,store.atomic_cleaned()),p.scan_origin);
                sh.set_cached_now_ms(p.now_ms);
                auto& op = p.task.client->rob().at(p.task.op_id);
                try {
                    finished = scan_slice(sh,op,p,measure);
                } catch (const std::bad_alloc&) {
                    op.clear_reply();
                    reply_err(op.sink(),"ERR out of memory");
                    finished = true;
                }
                sh.set_cached_now_ms(cached_now_ms_);
                sh.publish_size();
#endif
            } else if (p.work) {
                finished = work_slice(p.task.client->rob().at(p.task.op_id),p,measure);
            } else {
                try {
                    finished = bit_slice(p,measure);
                } catch (const std::bad_alloc&) {  // a writer had no memory to keep what it changed
                    p.failed = finished = true;
                }
            }
#endif
        }
        /* TOMO_TOOL_R7 finish */if (p.arm.latency_tracking && !abandon)/* TOMO_TOOL_END finish */
            latency_tracking_part(self_->id(), p.task.client->rob().at(p.task.op_id), started);
        if (!finished) {
            charge(p.ticket);
            if (oldest) return n;
            ++it; continue;
        }
        if (p.gather) {
            // Other owners may still be at their parts: the reply belongs to nobody yet. When the
            // server stops, a part that was not finished stays unfinished, like one in a queue.
            const Task part = p.task;
            auto ticket = p.ticket;
            stats.pins.fetch_sub(1,std::memory_order_relaxed);
            it = long_yield_pending_->remove(it);
            long_yield_diagnostics.pending = long_yield_pending_->size();
            if (!abandon) scatter_part_done(part);
            charge(ticket);
            if (!abandon && ticket) complete_sample(ticket);
            if (oldest) return n;
            continue;
        }
        Op& op = p.task.client->rob().at(p.task.op_id);
        if (abandon) {
            op.clear_reply();
            reply_err(op.sink(), "ERR server shutting down");
        } else if (p.failed) reply_err(op.sink(), "ERR out of memory");
        else if (!p.scan && !p.work) reply_int(op.sink(), p.count);
        if (p.work) stats.pins.fetch_sub(1,std::memory_order_relaxed);
        if (p.pin) {
            p.store->unpin_text(p.pin);
            stats.pins.fetch_sub(1, std::memory_order_relaxed);
            // A value that was replaced while this read held it is freed by the line above. No
            // command of this shard is running that would publish its size afterwards.
            srv_->shard(p.task.shard).publish_size();
        }
        if (p.arm.armed())
            slowlog_record(self_->id(), p.task.client->id(), op, now_ns() - p.started,
                           p.now_ms, p.arm, true, p.started);
        if (p.arm.latency_tracking && !p.task.scatter) {  // a scatter's parts are added up when it retires
            if (abandon) latency_tracking_forget(op);
            else latency_tracking_retire(self_->id(), op);
        }
        Client* client = p.task.client;
        const bool scan = p.scan, counted = p.past_read_point();
        auto ticket = p.ticket;
        // Erase all borrowed state before Done permits the IO owner to retire.
        it = long_yield_pending_->remove(it);
        long_yield_diagnostics.pending = long_yield_pending_->size();
        // Before Done: the IO thread must never count a finished command as a paused one.
        if (counted) client->paused_reads().fetch_sub(1);
        if (!(scan && !abandon && aof_manager_ &&
              aof_manager_->defer_completion(self_->id(), op, client))) {
            op.state.store(OpState::Done, std::memory_order_release);
            notify_sender(client);
        } else if (client->wants_executed()) {
            notify_sender(client);
        }
        charge(ticket);
        if (!abandon && ticket) complete_sample(ticket);
        if (oldest) return n;
    }
    if (abandon) { delete long_yield_pending_; long_yield_pending_ = nullptr; }
    return n;
}
private:
