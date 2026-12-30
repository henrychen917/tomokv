// One reply group per frozen arrival gate. It is sent whole; a late member releases what is ready.
// IO owns group metadata and prefix cursors. Only the exceptional room path
// subscribes and reads a clock. Owners publish on private lines.
#pragma once
#include "../base/geometry.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include "../base/wide_counter.h"
#include <string>
#include <vector>
#include <unordered_map>
#include "../net/conn.h"
#include "../cmd/command.h"
#include "idle_policy.h"
#include "reorder_learn.h"
#include "pass_requests.h"
#include "reply_group.h"

namespace tomo::wblat {
enum Class : uint8_t { Read, Write, Multi, Heavy, Unit, Classes };
// Registry metadata describes routes and semantic flushes only.
inline uint8_t classify(const CommandSpec& spec) {
    if (cost::unit(spec)) return Unit;
    // These routes can require a prefix flush for progress, regardless of cost.
    if (cost::mandatory(spec)) return Heavy;
    if (spec.flags & CmdFlags::MultiShard) return Multi;
    return spec.flags & CmdFlags::Write ? Write : Read;
}

enum Counter : unsigned {
    Groups, Requests, Sends, PartialSends, Slow, OwnerBusy, Bytes, Holds,
    Visits, HeldVisits, Scanned, HeldRepliesPasses, Passes, HeldReplyNs, ElapsedNs,
    CompletionNews, InputNews, OwnerNews, OtherNews, OwnerChecks, OwnerChanges,
    DormantVisits, DormantStarts, RoomReleases, DeadlineLateNs, EarlySubmits, Count
};
inline constexpr const char* counter_names[] = {
    "groups_formed", "group_requests", "sends", "partial_sends", "partial_slow_command",
    "partial_owner_busy", "partial_byte_escape", "holds_started", "visits", "held_visits",
    "prefix_ops_scanned", "replies_held_pass_sum", "passes", "held_reply_ns", "elapsed_ns",
    "completion_news", "input_news", "owner_news", "other_news", "owner_checks", "owner_changes",
    "dormant_visits", "dormant_starts", "room_releases", "deadline_late_ns", "early_submits"
};
struct alignas(64) SlowWord {
    std::atomic<uint64_t> running{0};
    // Single writer. Retain an edge even if both level transitions occur
    // between the IO subscriber's final check and its next pass.
    std::atomic<uint64_t> starts{0};
    ShortVisit visit;
};
static_assert(sizeof(SlowWord) == 64);
struct alignas(64) Published {
    uint64_t counters[Count]{};
    uint64_t held_high = 0;
};
struct alignas(64) RouteVersion {
    std::atomic<uint64_t> value{0};
    // Exceptional channel-overflow notice loss; occupies existing line padding.
    std::atomic<bool> missed_notice{false};
    // Row zero publishes slow-command edges; ordinary requests never write it.
    std::atomic<uint64_t> slow_epoch{0};
    // Park-time subscriptions in the remaining line padding. Row zero lists
    // the IOs to check. Each IO publishes only its own watched owner mask.
    std::atomic<uint64_t> waiting_ios[2]{};
    std::atomic<uint64_t> waiting_on[2]{};
};
static_assert(sizeof(RouteVersion) == 64);
inline constexpr uint16_t kNoShard = 0x7fff, kScatter = 0x8000;
struct Thread {
    SlowWord slow;  // owner publishes slow transitions and subscribed short visits
    RouteVersion routes; // row zero: cold migration publication, separate from the slow word
    uint64_t seen_routes = UINT64_MAX;
    cost::Hints* hints = nullptr; // IO-private cached owner predictions
    unsigned slow_depth = 0;  // owner-private, supports nested script/MULTI/reentry
    uint64_t counters[Count]{};
    uint64_t held_replies = 0, previous_ns = 0, published_ns = 0;
    uint64_t busy[2]{};
    Thread* threads = nullptr;
    unsigned nthreads = 0;
    bool (*scatter_queued)(const Op&, uint64_t, uint64_t) = nullptr;
    // Keep the private high word and publication guard in the padding
    // before the aligned row. INFO copies under the guard, formats outside.
    uint64_t held_high = 0;
    mutable std::mutex publication;
    Published published;
    // IO-private subscription table. Ready-mask slots index directly; only the
    // existing channel-only overflow clients need a cold map. Storage grows on
    // accept/adoption, never while holding, completing or evaluating a group.
    struct Waiting {
        Client* client = nullptr;
        uint64_t owners[2]{};
        uint64_t hole = 0;    // the first member without a reply
        uint64_t target = 0;  // the last one: before it no completion makes the batch whole
        // The first unsent command when finished batches began to wait for the ones behind them,
        // and the end of what was under way then.
        uint64_t join_head = 0, join_end = 0;
        unsigned replies = 0;
        bool had_news = false;
    };
    std::vector<Waiting> waiting;
    std::vector<uint64_t> watchers[kMaxThreads];
    std::unordered_map<Client*, uint32_t> overflow;
    std::vector<uint32_t> free_overflow;
    uint32_t overflow_next = 0;
    unsigned owner_refs[kMaxThreads]{};
    uint64_t seen_starts[kMaxThreads]{};
    uint64_t watched[2]{}, sampled[2]{};
    unsigned dormant = 0, visit_replies = 0;
    void* notify_context = nullptr;
    void (*notify)(void*, Client*) = nullptr;
    // Uses former tail padding: existing owner/IO fields retain their offsets.
    uint64_t seen_slow_epoch = UINT64_MAX;
    unsigned hold_count = 0;  // decide() to hold(), within a visit: replies that wait at the head
    // Passes since this worker last slept. As many as a gather has members, and it is loaded.
    unsigned awake = 0;
    bool loaded() const { return awake >= rounds::width; }
    RoomWaits room;

    uint32_t index(const Client& c) const {
        const auto slot = c.wb_slot();
        if (slot != Client::kNoWbSlot) return slot;
        auto it = overflow.find(const_cast<Client*>(&c));
        return it == overflow.end() ? UINT32_MAX : it->second;
    }
    void attach(Client& c, unsigned slot_limit) {
        auto slot = c.wb_slot();
        if (slot == Client::kNoWbSlot) {
            overflow_next = std::max(overflow_next, slot_limit);
            if (free_overflow.empty()) slot = overflow_next++;
            else { slot = free_overflow.back(); free_overflow.pop_back(); }
            overflow.emplace(&c, slot);
        }
        if (slot >= waiting.size()) {
            const size_t size = std::max<size_t>(slot + 1, std::max<size_t>(64, waiting.size() * 2));
            waiting.resize(size);
            for (auto& row : watchers) row.resize((size + 63) / 64);
        }
        waiting[slot] = {}; waiting[slot].client = &c;
    }
    void unlink(Client& c) {
        if (!c.wb_dormant()) return;
        const auto slot = index(c);
        auto& entry = waiting[slot];
        for (unsigned word = 0; word != 2; ++word) {
            auto bits = entry.owners[word];
            while (bits) {
                const auto bit = unsigned(__builtin_ctzll(bits)), owner = word * 64 + bit;
                bits &= bits - 1;
                watchers[owner][slot >> 6] &= ~(uint64_t{1} << (slot & 63));
                if (!--owner_refs[owner]) watched[word] &= ~(uint64_t{1} << bit);
            }
            entry.owners[word] = 0;
        }
        c.set_serve_pending(true); // retain the pin, now owned by the ready FIFO
        --dormant;
    }
    void wake(Client& c) {
        auto& entry = waiting[index(c)];
        if (!entry.had_news) { entry.had_news = true; ++counters[OtherNews]; }
        unlink(c);
    }
    void detach(Client& c) {
        if (!room.empty()) room.cancel(c);
        const auto slot = index(c);
        if (slot >= waiting.size() || waiting[slot].client != &c) return;
        unlink(c);
        held_replies -= waiting[slot].replies;
        waiting[slot] = {};
        if (c.wb_slot() == Client::kNoWbSlot) {
            overflow.erase(&c); free_overflow.push_back(slot);
        }
    }
    // Notifications coalesce while ready. Blocking/scatter/script notices can
    // request IO continuation BEFORE Done; they must wake a dormant connection.
    // Only ordinary independently completing work can ignore a younger notice.
    bool news(Client& c, Counter why) {
        ++counters[why];
        if (!c.wb_dormant()) return true;
        auto& entry = waiting[index(c)];
        // A paused read that owns its data tells its connection so, long before Done: the
        // connection then gives its read point back (IoLoop, the hook of bind_plain_hold).
        if (why == CompletionNews && !c.blocked() && !c.scatter_barrier() &&
            !c.parse_backpressure() && c.rob().at(entry.target).wb_class < Heavy &&
            !c.paused_reads().load(std::memory_order_relaxed)) {
            const auto state = c.rob().at(entry.target).state.load(std::memory_order_acquire);
            if (state != OpState::Done && state != OpState::Waits) return false;
        }
        entry.had_news = true;
        if (notify) notify(notify_context, &c);
        return true;
    }
    void begin_visit(Client& c) {
        auto& entry = waiting[index(c)];
        held_replies -= entry.replies; entry.replies = 0;
        visit_replies = 0;
        if (entry.had_news) { ++counters[DormantVisits]; entry.had_news = false; }
    }
    void end_visit(Client& c) { waiting[index(c)].replies = visit_replies; }
    void hold(Client& c) {
        auto& rob = c.rob();
        const auto head = rob.flush_id();
        auto& entry = waiting[index(c)];
        entry.hole = entry.target = visit_replies ? head + hold_count : head;
        uint64_t owners[2]{};
        if (visit_replies) {
            const auto& op = rob.at(entry.hole);
            const auto end = entry.hole + uint16_t(op.wb_group_end - uint16_t(entry.hole));
            const auto& group = rob.at(end - 1).wb_group;
            owners[0] = group.owners[0]; owners[1] = group.owners[1];
            for (entry.target = end - 1; entry.target != entry.hole; --entry.target)
                if (rob.at(entry.target).state.load(std::memory_order_acquire) != OpState::Done) break;
        }
        const auto slot = index(c);
        for (unsigned word = 0; word != 2; ++word) {
            entry.owners[word] = owners[word];
            auto bits = owners[word];
            while (bits) {
                const auto bit = unsigned(__builtin_ctzll(bits)), owner = word * 64 + bit;
                bits &= bits - 1;
                watchers[owner][slot >> 6] |= uint64_t{1} << (slot & 63);
                if (!owner_refs[owner]++) watched[word] |= uint64_t{1} << bit;
            }
        }
        c.set_wb_dormant(); ++dormant; ++counters[DormantStarts];
    }
    bool queued_on(const Waiting& entry, unsigned word, uint64_t bit) const {
        const auto& rob = entry.client->rob();
        const auto& first = rob.at(entry.hole);
        const auto end = entry.hole + uint16_t(first.wb_group_end - uint16_t(entry.hole));
        for (auto id = entry.hole; id != end; ++id) {
            const auto& op = rob.at(id);
            if (!((word ? op.wb_owners_hi : op.wb_owners_lo) & bit)) continue;
            const auto state = op.state.load(std::memory_order_acquire);
            if (state == OpState::Done || state == OpState::AofWait) continue;
            if ((op.wb_route_shard & kScatter) && scatter_queued &&
                !scatter_queued(op, word ? 0 : bit, word ? bit : 0)) continue;
            return true;
        }
        return false;
    }
    void sample(unsigned owner) {
        const auto word = owner >> 6;
        const auto bit = uint64_t{1} << (owner & 63);
        const bool running = threads[owner].slow.running.load(std::memory_order_acquire);
        ++counters[OwnerChecks];
        const auto starts = threads[owner].slow.starts.load(std::memory_order_acquire);
        const bool entered = starts != seen_starts[owner];
        seen_starts[owner] = starts;
        const bool changed = entered || running != bool(busy[word] & bit);
        busy[word] = running ? busy[word] | bit : busy[word] & ~bit;
        sampled[word] |= bit;
        if (!changed) return;
        ++counters[OwnerChanges];
        // Only a changed owner walks its subscribers. unlink clears every
        // subscription, so two changing owners cannot enqueue a client twice.
        const auto& row = watchers[owner];
        for (size_t w = 0; w < row.size(); ++w) {
            auto clients = row[w];
            while (clients) {
                const auto slot = w * 64 + __builtin_ctzll(clients);
                clients &= clients - 1;
                auto& entry = waiting[slot];
                // The group mask is an inexpensive candidate set. Prune
                // completed owners/fragments on this cold edge, without a
                // policy visit or any scan on unchanged passes.
                if (!queued_on(entry, word, bit)) {
                    watchers[owner][w] &= ~(uint64_t{1} << (slot & 63));
                    entry.owners[word] &= ~bit;
                    if (!--owner_refs[owner]) watched[word] &= ~bit;
                    continue;
                }
                if (entered) {
                    // Latch only on the IO owner of a still queued group.
                    // A late prefix must survive another transition before WB.
                    auto& rob = entry.client->rob();
                    const auto end = entry.hole + uint16_t(
                        rob.at(entry.hole).wb_group_end - uint16_t(entry.hole));
                    rob.at(end-1).wb_group.slow |= uint64_t{1} << (entry.hole & 63);
                }
                news(*entry.client, OwnerNews);
            }
        }
    }
    void refresh_slow_epoch() {
        if (!threads) return;
        const auto epoch = threads[0].routes.slow_epoch.load(std::memory_order_acquire);
        if (epoch == seen_slow_epoch) return;
        sampled[0] = sampled[1] = 0;
        seen_slow_epoch = epoch;
    }
    void ensure_busy(uint64_t lo, uint64_t hi) {
        const uint64_t masks[] = {lo, hi};
        for (unsigned word = 0; word != 2; ++word) {
            auto bits = masks[word] & ~sampled[word];
            while (bits) {
                const auto bit = unsigned(__builtin_ctzll(bits)); bits &= bits - 1;
                if (word * 64 + bit < nthreads) sample(word * 64 + bit);
            }
        }
    }
    void poll() {
        if (routes.missed_notice.load(std::memory_order_relaxed) &&
            routes.missed_notice.exchange(false, std::memory_order_acquire)) {
            std::atomic_thread_fence(std::memory_order_seq_cst);  // before the probes in news()
            // Only a failed retry allocation scans channel-only clients. Normal
            // passes never walk this map, and no new allocation is needed here.
            for (const auto& [client, slot] : overflow) {
                (void)slot;
                if (!client->dead() && news(*client, CompletionNews) && notify)
                    notify(notify_context, client);
            }
        }
        refresh_slow_epoch();
        ensure_busy(watched[0], watched[1]);
    }
    void snapshot_busy() {
        busy[0] = busy[1] = 0;
        for (unsigned i = 0; i < nthreads; ++i)
            if (threads[i].slow.running.load(std::memory_order_acquire))
                busy[i >> 6] |= uint64_t{1} << (i & 63);
    }
    bool busy_changed() const {
        if (!room.empty() && room.changed()) return true;
        if (notify) {
            if (routes.missed_notice.load(std::memory_order_acquire)) return true;
            if (threads && threads[0].routes.slow_epoch.load(std::memory_order_seq_cst) ==
                               seen_slow_epoch) return false;
            for (unsigned word = 0; word != 2; ++word) {
                auto bits = watched[word];
                while (bits) {
                    const auto bit = unsigned(__builtin_ctzll(bits)); bits &= bits - 1;
                    const auto owner = word * 64 + bit;
                    const auto& slow = threads[owner].slow;
                    if (slow.starts.load(std::memory_order_acquire) != seen_starts[owner] ||
                        bool(slow.running.load(std::memory_order_acquire)) !=
                            bool(busy[word] & (uint64_t{1} << bit))) return true;
                }
            }
            return false;
        }
        uint64_t current[2]{};
        for (unsigned i = 0; i < nthreads; ++i)
            if (threads[i].slow.running.load(std::memory_order_acquire))
                current[i >> 6] |= uint64_t{1} << (i & 63);
        return current[0] != busy[0] || current[1] != busy[1];
    }
    void pass(uint64_t ns) {
        refresh_slow_epoch();
        if (!loaded()) ++awake;
        if (previous_ns) {
            const auto elapsed = ns - previous_ns;
            counters[ElapsedNs] += elapsed;
            const WideCount weighted = WideCount(elapsed) * held_replies + counters[HeldReplyNs];
            counters[HeldReplyNs] = uint64_t(weighted);
            held_high += uint64_t(weighted >> 64);
            counters[HeldRepliesPasses] += held_replies;
            ++counters[Passes];
        }
        previous_ns = ns;
        if (ns - published_ns >= 100'000) { publish(); published_ns = ns; }
    }
    void held(unsigned n) { held_replies += n; visit_replies += n; ++counters[HeldVisits]; }
    void publish() {
        // Publication runs on the existing sampling beat. An INFO reader
        // cannot park this owner. A missed beat rolls into the next sample.
        std::unique_lock lock(publication, std::try_to_lock);
        if (!lock) return;
        std::copy_n(counters, Count, published.counters);
        published.held_high = held_high;
    }
};
inline thread_local Thread* local = nullptr;
struct Binding {
    Thread* saved = local;
    explicit Binding(Thread* p) { local = p; }
    ~Binding() { if (local) local->publish(); local = saved; }
};
// Arm after ThreadCtx::arm_blocked and before busy_changed. Only a held
// nonempty prefix needs an owner wake. The empty-prefix case already gets
// the ordinary completion edge, including continuations before Done.
// It ends with the pass, or with the check that a timer return starts (IdleStats::slow_line).
struct SlowWait {
    Thread* row;
    IdleStats& idle;
    unsigned io;

    SlowWait(Thread* t, IdleStats& stats, unsigned id) : row(t), idle(stats), io(id) {
        if (!t || (!(t->watched[0] | t->watched[1]) && t->room.empty())) return;
        idle.slow_line = true;
        publish(row, io, true);
    }
    SlowWait(const SlowWait&) = delete;
    SlowWait& operator=(const SlowWait&) = delete;
    ~SlowWait() { if (idle.audit_state() == IdleStats::Off) leave(row, idle, io); }
    // Clear even on an aborted park. Epoll callbacks can change watched
    // before we return, so the registration says whether there is one.
    static void leave(Thread* row, IdleStats& idle, unsigned io) {
        if (!idle.slow_line) return;
        idle.slow_line = false;
        publish(row, io, false);
    }

private:
    [[gnu::noinline]] static void publish(Thread* row, unsigned io, bool arm) {
        auto& word = row->threads[0].routes.waiting_ios[io >> 6];
        const uint64_t bit = uint64_t{1} << (io & 63);
        if (arm) {
            row->routes.waiting_on[0].store(row->watched[0] | row->room.mask(0), std::memory_order_relaxed);
            row->routes.waiting_on[1].store(row->watched[1] | row->room.mask(1), std::memory_order_relaxed);
            word.fetch_or(bit, std::memory_order_seq_cst);
        } else {
            word.fetch_and(~bit, std::memory_order_seq_cst);
        }
    }
};

// SlowScope publishes the running word and bumps the epoch before this
// scan. In SC order either the IO sees that epoch at its final recheck,
// or we see its registration. All updates of waiting_ios are RMWs, so
// other subscribers preserve the release sequence for the mask and park
// flag. A concurrent resume may give us a stale hint, never a Client*.
template<class Server, class Worker, class Ring>
[[gnu::noinline]] void wake_slow_waiters(Server& server, Worker& self, Ring& ring) {
    const unsigned owner = self.id();
    const uint64_t bit = uint64_t{1} << (owner & 63);
    auto* rows = server.wb_group_thread(0);
    for (unsigned w = 0; w != 2; ++w) {
        auto ios = rows[0].routes.waiting_ios[w].load(std::memory_order_seq_cst);
        while (ios) {
            const unsigned io = w * 64 + unsigned(__builtin_ctzll(ios));
            ios &= ios - 1;
            if (io != owner &&
                (rows[io].routes.waiting_on[owner >> 6].load(std::memory_order_relaxed) & bit))
                server.thread(io).tell(self, ring);
        }
    }
}

// Caller supplies the owner-start wake: publish before the parked check, flush
// old completion notifications, then submit wakes before entering a slow handler.
struct SlowScope {
    Thread* thread = nullptr;
    template<class Wake> SlowScope(Thread* t, bool heavy, Wake wake) : thread(heavy ? t : nullptr) {
        if (thread && thread->slow_depth++ == 0) {
            thread->slow.visit.end();
            thread->slow.running.store(1, std::memory_order_seq_cst);
            const auto starts = thread->slow.starts.load(std::memory_order_relaxed);
            thread->slow.starts.store(starts + 1, std::memory_order_release);
            if (thread->threads)
                thread->threads[0].routes.slow_epoch.fetch_add(1, std::memory_order_seq_cst);
            wake();
        }
    }
    [[gnu::always_inline]] ~SlowScope() {
        if (thread && --thread->slow_depth == 0) {
            thread->slow.running.store(0, std::memory_order_release);
            if (thread->threads)
                thread->threads[0].routes.slow_epoch.fetch_add(1, std::memory_order_release);
        }
    }
};
inline void prepare(Op& op) {
    op.wb_owners_lo = op.wb_owners_hi = 0;
    op.wb_class = Heavy;
    op.wb_group_valid = false;
    op.wb_key_range = 0;
    op.wb_route_shard = kNoShard;
}
inline void command(Op& op, const CommandSpec& spec) {
    op.wb_class = spec.wb_class();
    // The actual owner(s) are known only at route/route_first.
    if (!op.cost_width) op.cost_width = cost::stamped(cost::argument_width(op));
    if (spec.wb_class() == Multi && spec.first_key > 0 && spec.first_key < 4 &&
        spec.key_step > 0 && spec.key_step < 4 && spec.last_key < 16)
        op.wb_key_range = spec.first_key | (spec.key_step << 2) |
                          (std::max<int>(spec.last_key, 0) << 4);
}
// Consult only this IO's cache. Latch the prediction through every
// subsequent fragment and retry. No WB field is written by an owner.
[[gnu::always_inline]] inline void predict(Op& op, unsigned owner) {
    if (op.wb_class != Heavy &&
        (!local || !local->hints || !local->hints->brief(owner,cost::shape(op))))
        op.wb_class = Heavy;
}
inline uint64_t group_end(const Op& op, uint64_t id) {
    return id + uint16_t(op.wb_group_end - uint16_t(id));
}
// First ordinary publication of a freshly prepared, unformed Op. Scatter and
// demotion/retry paths retain route(), which merges owners and updates groups.
[[gnu::always_inline]] inline void route_first(Op& op, unsigned owner) {
    predict(op,owner);
    const uint64_t bit = uint64_t{1} << (owner & 63);
    op.wb_owners_lo = owner < 64 ? bit : 0;
    op.wb_owners_hi = owner < 64 ? 0 : bit;
    op.wb_route_shard = op.shard < 0 ? kNoShard : static_cast<uint16_t>(op.shard);
}
inline void route(Client& c, Op& op, uint64_t id, unsigned owner, bool scatter = false) {
    const uint64_t bit = uint64_t{1} << (owner & 63);
    if (!op.wb_group_valid) predict(op,owner);
    if (scatter) op.wb_route_shard |= kScatter;
    if (!(op.wb_owners_lo | op.wb_owners_hi) && op.shard >= 0)
        op.wb_route_shard = (op.wb_route_shard & kScatter) | static_cast<uint16_t>(op.shard);
    if (owner < 64) op.wb_owners_lo |= bit; else op.wb_owners_hi |= bit;
    // Read-local demotion can move an already formed group's work to owners.
    if (op.wb_group_valid) {
        auto& tail = c.rob().at(group_end(op, id) - 1).wb_group;
        tail.owners[owner >> 6] |= bit;
        // A demotion or re-post changes a formed group's prediction. Avoid
        // reading any mutable Op metadata after the first publication.
        tail.slow |= uint64_t{1} << (id & 63);
        if (local && local->notify) local->news(c, OtherNews);
    }
}
inline void form_range(Rob<kRobWindow>& rob, uint64_t live, uint64_t begin, uint64_t end) {
    Op::WbGroup group{};
    if (live < begin) group = rob.at(begin - 1).wb_group;
    for (auto id = live; id != end; ++id) {
        auto& op = rob.at(id);
        op.wb_group_end = uint16_t(end);
        op.wb_group_valid = true;
        group.owners[0] |= op.wb_owners_lo;
        group.owners[1] |= op.wb_owners_hi;
        if (op.wb_class == Heavy) group.slow |= uint64_t{1} << (id & 63);
    }
    rob.at(end - 1).wb_group = group;
}

[[gnu::always_inline]] inline void form(Client& c, uint64_t begin, uint64_t group_begin = UINT64_MAX) {
    auto& rob = c.rob();
    const uint64_t end = rob.dispatch_id();
    if (end == begin) return;
    // Extend only the surviving portion. A resumed gate cannot reach
    // already retired slots or absorb bytes appended after its capture.
    group_begin = std::min(group_begin, begin);
    const auto live = std::max(group_begin, rob.flush_id());
    if (end - live == 1) {
        // The only live slot is also the tail. Keep the complete snapshot
        // for a continuation, read-local demotion or ownership change.
        auto& op = rob.at(live);
        op.wb_group_end = uint16_t(end);
        op.wb_group_valid = true;
        op.wb_group = {{op.wb_owners_lo, op.wb_owners_hi},
                       op.wb_class == Heavy ? uint64_t{1} << (live & 63) : 0};
    } else {
        form_range(rob, live, begin, end);
    }
    if (local) {
        local->counters[Groups] += begin == group_begin;
        local->counters[Requests] += end - begin;
    }
    if (local && local->notify) local->news(c, InputNews);
}
// Called only after a cold owner-map publication. Reconstruct from immutable
// IO metadata, never owner-mutated spec/retire state. Preserve group boundaries,
// acquired-prefix counts and hold tenure across the ownership handoff.
template<class ShardOf, class OwnerOf>
inline void remap(Client& c, unsigned io, ShardOf shard_of, OwnerOf owner_of) {
    auto& rob = c.rob();
    for (auto begin = rob.flush_id(); begin != rob.dispatch_id();) {
        if (!rob.at(begin).wb_group_valid) { ++begin; continue; }
        const auto end = group_end(rob.at(begin), begin);
        // The old route's early prediction is no longer valid.
        auto& group = rob.at(end - 1).wb_group;
        uint64_t owners[2]{};
        for (auto id = begin; id != end; ++id) {
            auto& op = rob.at(id);
            group.slow |= uint64_t{1} << (id & 63);
            if (op.wb_class == Heavy) continue; // group.slow has every heavy request already
            op.wb_owners_lo = op.wb_owners_hi = 0;
            auto add = [&](unsigned owner) {
                if (owner < 64) op.wb_owners_lo |= uint64_t{1} << owner;
                else op.wb_owners_hi |= uint64_t{1} << (owner - 64);
            };
            if (rob.pending_read_local(id)) add(io);
            else if (op.wb_key_range) {
                const unsigned first = op.wb_key_range & 3, step = (op.wb_key_range >> 2) & 3;
                const unsigned last = op.wb_key_range >> 4 ? op.wb_key_range >> 4 : op.argc() - 1;
                for (unsigned key = first; key <= last && key < op.argc(); key += step)
                    add(owner_of(shard_of(op.arg(key))));
            } else if ((op.wb_route_shard & kNoShard) != kNoShard) add(owner_of(op.wb_route_shard & kNoShard));
            owners[0] |= op.wb_owners_lo; owners[1] |= op.wb_owners_hi;
        }
        rob.at(end - 1).wb_group.owners[0] = owners[0];
        rob.at(end - 1).wb_group.owners[1] = owners[1];
        begin = end;
    }
}
struct GroupScope {
    Client* client;
    uint64_t begin, group;
    PassRequests::Room room;
    // Encloses PassVisit. Read the previous gate before it is consumed
    // and stamp a new continuation only after its destructor has run.
    PassRequests::Gate* gate(uint64_t dispatch) const {
        auto* pass = pass_requests_local;
        if (!pass || pass->paused.empty()) return nullptr;
        auto it = pass->paused.find(client);
        if (it == pass->paused.end() || it->second.client_id != client->id() ||
            it->second.dispatch != dispatch) return nullptr;
        return &it->second;
    }
    GroupScope(Client& c, bool enabled)
        : client(enabled ? &c : nullptr), begin(enabled ? c.rob().dispatch_id() : 0), group(begin) {
        if (client)
            if (auto* g = gate(begin)) group = std::min(begin, g->group_begin);
    }
    ~GroupScope() {
        if (!client) return;
        if (auto* g = gate(client->rob().dispatch_id())) {
            g->group_begin = group;
            g->room = room;
        }
        form(*client, begin, group);
    }
};

// The selected end is consumed only in this IO's service envelope. Each send
// preserves the cut even if owners finish more operations while WB encodes.
inline thread_local uint64_t send_end = 0;
inline thread_local uint8_t partial_reason = 0;
struct SendScope {
    bool enabled;
    RobDrainCut saved;
    SendScope(Client& c, bool armed) : enabled(armed) {
        if (enabled) {
            saved = rob_drain_cut;
            rob_drain_cut = {&c.rob(), send_end};
            if (partial_reason) {
                const auto end = group_end(c.rob().at(send_end - 1), send_end - 1);
                auto& pending = c.wb_partial_send();
                const unsigned reasons = (uint8_t(pending) == uint8_t(end) ? pending >> 8 : 0) | partial_reason;
                pending = uint8_t(end) | (reasons << 8);
            }
        }
    }
    ~SendScope() { if (enabled) rob_drain_cut = saved; }
};
inline void note_send(Client& c) {
    if (!local) return;
    ++local->counters[Sends];
    const unsigned reasons = c.wb_partial_send() >> 8;
    if (reasons) {
        ++local->counters[PartialSends];
        local->counters[Slow] += bool(reasons & 1);
        local->counters[OwnerBusy] += bool(reasons & 2);
        local->counters[Bytes] += bool(reasons & 4);
        c.wb_partial_send() = 0;
    }
}
// If transport backpressure let the rest of this group join the staged output
// before a kernel send, that eventual send is whole, not a partial release.
inline void retired(Client& c) {
    if (!local || !c.wb_partial_send()) return;
    const uint8_t left = uint8_t(c.wb_partial_send()) - uint8_t(c.rob().flush_id());
    if (!left || left > kRobWindow) c.wb_partial_send() = 0;
}
// A group can contain a slow operation AFTER an ordinary hole. Prune acquired
// Done slots once; an unfinished slow slot immediately releases the prefix.
inline bool unfinished_slow(Client& c, Op::WbGroup& group, uint64_t hole, uint64_t end) {
    const unsigned count = end - hole, shift = hole & 63;
    const uint64_t run = count == 64 ? UINT64_MAX : (uint64_t{1} << count) - 1;
    group.slow &= shift ? (run << shift) | (run >> (64 - shift)) : run;
    while (group.slow) {
        const unsigned slot = __builtin_ctzll(group.slow);
        if (c.rob().at(slot).state.load(std::memory_order_acquire) != OpState::Done) return true;
        group.slow &= group.slow - 1;
    }
    return false;
}
inline bool busy_owner(Client& c, Op::WbGroup& group, uint64_t hole, uint64_t end) {
    if (!local) return false;
    if (local->notify) local->ensure_busy(group.owners[0], group.owners[1]);
    for (unsigned word = 0; word < 2; ++word) {
        uint64_t busy = group.owners[word] & local->busy[word];
        if (!busy) continue;
        // Only an actual busy-owner intersection enters this cold walk. If it
        // finds unfinished work, SEND. Otherwise remove the completed owners
        // until a cold retry republishes them: repeated held visits do two word
        // tests, never this walk. A completed scatter fragment is not queued.
        for (auto id = hole; id != end; ++id) {
            const auto& op = c.rob().at(id);
            const uint64_t owners = word ? op.wb_owners_hi : op.wb_owners_lo;
            if (!(owners & busy)) continue;
            const auto state = op.state.load(std::memory_order_acquire);
            if (state == OpState::Done || state == OpState::AofWait) continue;
            if ((op.wb_route_shard & kScatter) && local->scatter_queued &&
                !local->scatter_queued(op, word ? 0 : busy, word ? busy : 0)) continue;
            return true;
        }
        group.owners[word] &= ~busy;
    }
    return false;
}
// Finished batches of a connection wait for the ones behind them that are already under way, if the
// worker is loaded. A send a moment earlier gains nothing then, and it costs: the client answers
// every send with a batch of its own, so what was cut once (by a long command, a full window, an
// unknown shape) would stay cut for good. A worker that sleeps in between sends at once. What
// arrives later does not prolong the wait.
inline bool joins(Client& c, uint64_t head, uint64_t finished, uint64_t end) {
    if (!local || !local->notify || !local->loaded()) return false;
    const auto slot = local->index(c);
    if (slot >= local->waiting.size()) return false;
    auto& entry = local->waiting[slot];
    if (entry.join_head != head || !entry.join_end) {
        entry.join_head = head;
        entry.join_end = end;
    }
    return int64_t(finished - entry.join_end) < 0;
}
// What arrived together goes out together, in one send. A batch with a late member releases all
// that is ready instead: the member is blocked, waits for the replies before it, was set aside as
// long, waits for another unit for longer than waits take at its owner (ExLoop::tell_wait), or runs or
// queues behind a long command; or the window is full, and the next command needs
// a slot. Every other member is on a worker with short work ahead of it. A part that is not
// dispatched yet, because it waits for room or for its turn, is no reason to send reply by reply:
// the dispatched part goes out whole, and joins the rest if that comes in time. Its completion ends the wait, and so does a long command
// that starts there (Thread::hold subscribes to both).
enum class Decision { Complete, Single, Prefix, Slow, OwnerBusy, Hold, Empty };
// The parser's allowance counts unanswered work independently of the multi-key
// window. When the only unfinished command is an EXEC waiting for another unit,
// its connection holds no work for this pass. Forget its share just as for a
// blocking wait. Only the IO changes it. Seeing the same wait twice costs nothing.
inline void waiting_exec(Client& c) {
    if (c.barrier_held_by(BarrierOwner::Exec) && pass_requests_local)
        pass_requests_local->forget(c);
}
inline Decision decide(Client& c, size_t staged) {
    auto& rob = c.rob();
    const uint64_t head = rob.flush_id(), end = rob.dispatch_id();
    send_end = head;
    partial_reason = 0;
    if (local) ++local->counters[Visits];
    if (head == end) return Decision::Single;
    if (end - head == 1) {
        // A singleton can never have a partial prefix. Acquire Done before
        // moving the send cut, including the last slot of an older group.
        const auto state = rob.at(head).state.load(std::memory_order_acquire);
        if (state != OpState::Done) {
            if (state == OpState::Waits) waiting_exec(c);
            return staged ? Decision::Single : Decision::Empty;
        }
        if (local) ++local->counters[Scanned];
        send_end = end;
        return Decision::Complete;
    }
    // [begin, limit) is the batch that the walk over finished replies has reached.
    auto hole = head, begin = head, limit = head;
    OpState state = OpState::Free;
    while (hole != end && (state = rob.at(hole).state.load(std::memory_order_acquire)) == OpState::Done) {
        if (hole == limit) {
            const auto& op = rob.at(hole);
            begin = hole;
            limit = op.wb_group_valid ? group_end(op, hole) : hole + 1;
        }
        rob.at(hole).warm_reply_to_read();  // from its owner's core, all of the batch at once
        ++hole;
    }
    if (local) local->counters[Scanned] += hole - head;
    send_end = hole;
    if (hole == end) return Decision::Complete;
    if (state == OpState::Waits && end - hole == 1) waiting_exec(c);
    if (hole == head) return staged ? Decision::Single : Decision::Empty;
    const bool whole = hole == limit;  // finished up to the start of the next batch
    if (whole) {
        const auto& next = rob.at(hole);
        if (staged || !next.wb_group_valid || !joins(c, head, hole, end)) return Decision::Complete;
        begin = hole;
        limit = group_end(next, hole);
    }
    auto& group = rob.at(limit - 1).wb_group;
    if (c.blocked() || c.barrier_beyond_command() || c.parse_backpressure() ||
        rob.at(hole).state.load(std::memory_order_relaxed) == OpState::Waits ||
        unfinished_slow(c, group, hole, limit)) {
        if (whole) return Decision::Complete;
        partial_reason = 1;
        return Decision::Slow;
    }
    if (busy_owner(c, group, hole, limit)) {
        if (whole) return Decision::Complete;
        partial_reason = 2;
        return Decision::OwnerBusy;
    }
    // A full window cannot admit another member until IO retires
    // something. Release the entire acquired prefix even on a short owner.
    if (end - head >= kRobWindow || c.closing()) {
        if (whole) return Decision::Complete;
        partial_reason = 8;
        return Decision::Prefix;
    }
    if (whole || (begin != head && !staged && joins(c, head, begin, end))) begin = head;
    else {
        auto& prefix = rob.at(begin).wb_prefix;  // counts a batch once
        if (prefix.head != begin) {
            prefix = {};
            prefix.head = begin;
            if (local) ++local->counters[Holds];
        }
    }
    if (local) {
        local->hold_count = unsigned(hole - begin);  // for Thread::hold
        local->held(local->hold_count);
    }
    send_end = begin;
    if (begin != head) return Decision::Complete;  // the whole batches before it
    // Bytes already staged belong to earlier work and never wait for this batch.
    return staged ? Decision::Single : Decision::Hold;
}
inline void info(std::string& body, const Thread* threads, unsigned nthreads) {
    if (!threads) return;
    WideCount totals[Count]{};
    auto ratios = [&](const std::string& stem, const WideCount* row) {
        auto ratio = [&](const char* name, WideCount a, WideCount b) {
            char number[64]; std::snprintf(number, sizeof number, "%.6f", b ? double(a) / b : 0.0);
            body += stem + name + ":" + number + "\r\n";
        };
        ratio("mean_group_size", row[Requests], row[Groups]);
        ratio("sends_per_group", row[Sends], row[Groups]);
        ratio("replies_held_per_pass", row[HeldRepliesPasses], row[Passes]);
        ratio("replies_held_time_weighted", row[HeldReplyNs], row[ElapsedNs]);
    };
    for (unsigned t = 0; t < nthreads; ++t) {
        WideCount values[Count];
        {
            std::lock_guard lock(threads[t].publication);
            const auto& row = threads[t].published;
            std::copy_n(row.counters, Count, values);
            values[HeldReplyNs] |= WideCount(row.held_high) << 64;
        }
        const auto stem = "wb_thread_" + std::to_string(t) + "_";
        for (unsigned i = 0; i < Count; ++i) {
            if (i == Bytes) continue;
            totals[i] += values[i];
            body += stem + counter_names[i] + ":" + count_string(values[i]) + "\r\n";
        }
        body += stem + "running_slow:" + std::to_string(threads[t].slow.running.load(std::memory_order_acquire)) + "\r\n";
        ratios(stem, values);
    }
    for (unsigned i = 0; i < Count; ++i) {
        if (i == Bytes) continue;
        body += std::string("wb_") + counter_names[i] + ":" + count_string(totals[i]) + "\r\n";
    }
    ratios("wb_", totals);
}
}  // namespace tomo::wblat
