// Policy 2: IF/ID groups, with slow-command/owner and byte escapes.
// IO owns group metadata and prefix cursors. No allocation, clock read, timeout,
// estimator or reader retry occurs on a visit. Slow owners publish on private lines.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include <unordered_map>
#include "../net/conn.h"
#include "../cmd/command.h"

namespace tomo::wblat {
enum Class : uint8_t { Read, Write, Multi, Heavy, Classes };
inline constexpr const char* class_names[] = {"read", "write", "multi", "heavy"};
// Registry-time classification uses the UNPROMOTED scheduler class: read-local
// promotion must not turn an ordinary SET/MSET into an intrinsically slow verb.
inline uint8_t classify(const CommandSpec& spec, CommandLengthClass unpromoted) {
    constexpr uint32_t heavy = CmdFlags::ScriptRoute | CmdFlags::Blocking |
        CmdFlags::Transaction | CmdFlags::AllShards | CmdFlags::CursorShard |
        CmdFlags::StreamRoute | CmdFlags::SubcmdRoute | CmdFlags::OrderedLocal |
        CmdFlags::DeferredLocal | CmdFlags::DebugSleep | CmdFlags::ConfigRoute |
        CmdFlags::FlipAsync | CmdFlags::Climon | CmdFlags::PubSub;
    if ((spec.flags & heavy) || unpromoted == CommandLengthClass::Long) return Heavy;
    if (unpromoted == CommandLengthClass::SmallMulti) return Multi;
    return spec.flags & CmdFlags::Write ? Write : Read;
}

enum Counter : unsigned {
    Groups, Requests, Sends, PartialSends, Slow, OwnerBusy, Bytes, Holds,
    Visits, HeldVisits, Scanned, HeldRepliesPasses, Passes, HeldReplyNs, ElapsedNs,
    CompletionNews, InputNews, OwnerNews, OtherNews, OwnerChecks, OwnerChanges,
    DormantVisits, DormantStarts, Count
};
inline constexpr const char* counter_names[] = {
    "groups_formed", "group_requests", "sends", "partial_sends", "partial_slow_command",
    "partial_owner_busy", "partial_byte_escape", "holds_started", "visits", "held_visits",
    "prefix_ops_scanned", "replies_held_pass_sum", "passes", "held_reply_ns", "elapsed_ns",
    "completion_news", "input_news", "owner_news", "other_news", "owner_checks", "owner_changes",
    "dormant_visits", "dormant_starts"
};
struct alignas(64) SlowWord { std::atomic<uint64_t> running{0}; };
static_assert(sizeof(SlowWord) == 64);
struct alignas(64) Published { std::atomic<uint64_t> counters[Count]{}; };
struct alignas(64) RouteVersion {
    std::atomic<uint64_t> value{0};
    // Exceptional channel-overflow notice loss; occupies existing line padding.
    std::atomic<bool> missed_notice{false};
    // Row zero publishes slow-command edges; ordinary requests never write it.
    std::atomic<uint64_t> slow_epoch{0};
};
inline constexpr uint16_t kNoShard = 0x7fff, kScatter = 0x8000;
struct Thread {
    SlowWord slow;  // written ONLY on entry/exit of an outer slow command
    RouteVersion routes; // row zero: cold migration publication, separate from the slow word
    uint64_t seen_routes = UINT64_MAX;
    unsigned slow_depth = 0;  // owner-private, supports nested script/MULTI/reentry
    uint64_t counters[Count]{};
    uint64_t held_replies = 0, previous_ns = 0, published_ns = 0;
    uint64_t busy[2]{};
    Thread* threads = nullptr;
    unsigned nthreads = 0;
    bool (*scatter_queued)(const Op&, uint64_t, uint64_t) = nullptr;
    Published published;
    // IO-private subscription table. Ready-mask slots index directly; only the
    // existing channel-only overflow clients need a cold map. Storage grows on
    // accept/adoption, never while holding, completing or evaluating a group.
    struct Waiting {
        Client* client = nullptr;
        uint64_t owners[2]{};
        uint64_t hole = 0;
        unsigned replies = 0;
        bool had_news = false;
    };
    std::vector<Waiting> waiting;
    std::vector<uint64_t> watchers[128];
    std::unordered_map<Client*, uint32_t> overflow;
    std::vector<uint32_t> free_overflow;
    uint32_t overflow_next = 0;
    unsigned owner_refs[128]{};
    uint64_t watched[2]{}, sampled[2]{};
    unsigned dormant = 0, visit_replies = 0;
    void* notify_context = nullptr;
    void (*notify)(void*, Client*) = nullptr;
    // Uses former tail padding: existing owner/IO fields retain their offsets.
    uint64_t seen_slow_epoch = UINT64_MAX;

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
        if (why == CompletionNews && !c.blocked() && !c.scatter_barrier() &&
            !c.parse_backpressure() && c.rob().at(entry.hole).wb_class != Heavy &&
            c.rob().at(entry.hole).state.load(std::memory_order_acquire) != OpState::Done)
            return false;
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
        const auto& prefix = rob.at(head).wb_prefix;
        entry.hole = visit_replies ? head + prefix.count : head;
        uint64_t owners[2]{};
        if (visit_replies) {
            const auto& op = rob.at(entry.hole);
            const auto end = entry.hole + uint16_t(op.wb_group_end - uint16_t(entry.hole));
            const auto& group = rob.at(end - 1).wb_group;
            owners[0] = group.owners[0]; owners[1] = group.owners[1];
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
        const bool changed = running != bool(busy[word] & bit);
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
        if (notify) {
            if (routes.missed_notice.load(std::memory_order_acquire)) return true;
            if (threads && threads[0].routes.slow_epoch.load(std::memory_order_acquire) ==
                               seen_slow_epoch) return false;
            for (unsigned word = 0; word != 2; ++word) {
                auto bits = watched[word];
                while (bits) {
                    const auto bit = unsigned(__builtin_ctzll(bits)); bits &= bits - 1;
                    if (bool(threads[word * 64 + bit].slow.running.load(std::memory_order_acquire)) !=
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
        if (previous_ns) {
            const auto elapsed = ns - previous_ns;
            counters[ElapsedNs] += elapsed;
            counters[HeldReplyNs] += elapsed * held_replies;
            counters[HeldRepliesPasses] += held_replies;
            ++counters[Passes];
        }
        previous_ns = ns;
        if (ns - published_ns >= 100'000) { publish(); published_ns = ns; }
    }
    void held(unsigned n) { held_replies += n; visit_replies += n; ++counters[HeldVisits]; }
    void publish() {
        for (unsigned i = 0; i < Count; ++i)
            published.counters[i].store(counters[i], std::memory_order_relaxed);
    }
};
inline thread_local Thread* local = nullptr;
struct Binding {
    Thread* saved = local;
    explicit Binding(Thread* p) { local = p; }
    ~Binding() { if (local) local->publish(); local = saved; }
};
// Caller supplies the owner-start wake: publish before the parked check, flush
// old completion notifications, then submit wakes before entering a slow handler.
struct SlowScope {
    Thread* thread = nullptr;
    template<class Wake> SlowScope(Thread* t, bool heavy, Wake wake) : thread(heavy ? t : nullptr) {
        if (thread && thread->slow_depth++ == 0) {
            thread->slow.running.store(1, std::memory_order_seq_cst);
            if (thread->threads)
                thread->threads[0].routes.slow_epoch.fetch_add(1, std::memory_order_seq_cst);
            wake();
        }
    }
    ~SlowScope() {
        if (thread && --thread->slow_depth == 0) {
            thread->slow.running.store(0, std::memory_order_release);
            if (thread->threads)
                thread->threads[0].routes.slow_epoch.fetch_add(1, std::memory_order_release);
        }
    }
};
inline void prepare(Op& op) {
    op.wb_owners_lo = op.wb_owners_hi = 0;
    op.wb_latency_sample = false;
    op.wb_class = Heavy;
    op.wb_group_valid = false;
    op.wb_key_range = 0;
    op.wb_route_shard = kNoShard;
}
inline void command(Op& op, const CommandSpec& spec) {
    op.wb_class = spec.wb_class();
    if (spec.wb_class() == Multi && spec.first_key > 0 && spec.first_key < 4 &&
        spec.key_step > 0 && spec.key_step < 4 && spec.last_key < 16)
        op.wb_key_range = spec.first_key | (spec.key_step << 2) |
                          (std::max<int>(spec.last_key, 0) << 4);
}
inline uint64_t group_end(const Op& op, uint64_t id) {
    return id + uint16_t(op.wb_group_end - uint16_t(id));
}
// First ordinary publication of a freshly prepared, unformed Op. Scatter and
// demotion/retry paths retain route(), which merges owners and updates groups.
inline void route_first(Op& op, unsigned owner) {
    const uint64_t bit = uint64_t{1} << (owner & 63);
    op.wb_owners_lo = owner < 64 ? bit : 0;
    op.wb_owners_hi = owner < 64 ? 0 : bit;
    op.wb_route_shard = op.shard < 0 ? kNoShard : static_cast<uint16_t>(op.shard);
}
inline void route(Client& c, Op& op, uint64_t id, unsigned owner, bool scatter = false) {
    const uint64_t bit = uint64_t{1} << (owner & 63);
    if (scatter) op.wb_route_shard |= kScatter;
    if (!(op.wb_owners_lo | op.wb_owners_hi) && op.shard >= 0)
        op.wb_route_shard = (op.wb_route_shard & kScatter) | static_cast<uint16_t>(op.shard);
    if (owner < 64) op.wb_owners_lo |= bit; else op.wb_owners_hi |= bit;
    // Read-local demotion can move an already formed group's work to owners.
    if (op.wb_group_valid) {
        c.rob().at(group_end(op, id) - 1).wb_group.owners[owner >> 6] |= bit;
        if (local && local->notify) local->news(c, OtherNews);
    }
}
inline void form(Client& c, uint64_t begin) {
    auto& rob = c.rob();
    const uint64_t end = rob.dispatch_id();
    if (end == begin) return;
    Op::WbGroup group{};
    for (auto id = begin; id != end; ++id) {
        auto& op = rob.at(id);
        op.wb_group_end = uint16_t(end);
        op.wb_group_valid = true;
        group.owners[0] |= op.wb_owners_lo;
        group.owners[1] |= op.wb_owners_hi;
        if (op.wb_class == Heavy) group.slow |= uint64_t{1} << (id & 63);
    }
    rob.at(end - 1).wb_group = group;
    if (local) { ++local->counters[Groups]; local->counters[Requests] += end - begin; }
    if (local && local->notify) local->news(c, InputNews);
}
// Called only after a cold owner-map publication. Reconstruct from immutable
// IO metadata, never owner-mutated spec/retire state. Preserve group boundaries,
// acquired-prefix bytes and hold tenure across the ownership handoff.
template<class ShardOf, class OwnerOf>
inline void remap(Client& c, unsigned io, ShardOf shard_of, OwnerOf owner_of) {
    auto& rob = c.rob();
    for (auto begin = rob.flush_id(); begin != rob.dispatch_id();) {
        if (!rob.at(begin).wb_group_valid) { ++begin; continue; }
        const auto end = group_end(rob.at(begin), begin);
        uint64_t owners[2]{};
        for (auto id = begin; id != end; ++id) {
            auto& op = rob.at(id);
            if (op.wb_class == Heavy) continue; // R2a handles every unfinished heavy request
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
    uint64_t begin;
    GroupScope(Client& c, bool enabled) : client(enabled ? &c : nullptr), begin(enabled ? c.rob().dispatch_id() : 0) {}
    ~GroupScope() { if (client) form(*client, begin); }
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
enum class Decision { Complete, Single, Bytes, Slow, OwnerBusy, Hold, Empty };
template <class ReplyBytes>
inline Decision decide(Client& c, size_t staged, ReplyBytes reply_bytes) {
    auto& rob = c.rob();
    const uint64_t head = rob.flush_id(), end = rob.dispatch_id();
    send_end = head; partial_reason = 0;
    if (local) ++local->counters[Visits];
    if (head == end) return Decision::Single;
    auto& first = rob.at(head);
    // All production dispatch paths form a group before WB. Unmarked synthetic
    // or shutdown slots are single groups, never allowed to widen a live group.
    auto end_of = [&](uint64_t id) {
        const auto& op = rob.at(id);
        return op.wb_group_valid ? group_end(op, id) : id + 1;
    };
    Op::WbPrefix scratch;
    const auto first_end = end_of(head);
    auto& prefix = first_end == head + 1 ? scratch : first.wb_prefix;
    if (prefix.head != head) { prefix = {}; prefix.head = head; prefix.boundary = head; }
    uint64_t group_limit = head + prefix.count == end ? end : end_of(head + prefix.count);
    while (head + prefix.count != end) {
        const uint64_t id = head + prefix.count;
        auto& op = rob.at(id);
        if (op.state.load(std::memory_order_acquire) != OpState::Done) break;
        if (local) ++local->counters[Scanned];
        // Opaque scatter output is materialized at retirement, never inspected
        // before Done. Its known prefix bytes still obey the same group rule.
        prefix.bytes += std::min<size_t>(reply_bytes(op), 16384);
        ++prefix.count;
        if (head + prefix.count == group_limit) {
            prefix.boundary = group_limit;
            if (group_limit != end) group_limit = end_of(group_limit);
        }
    }
    const uint64_t hole = head + prefix.count;
    auto send = [&](Decision why, uint64_t cut, uint8_t reason = 0) {
        send_end = cut; partial_reason = reason;
        if (cut > head) prefix.holding = false;
        return why;
    };
    if (hole == end) return send(Decision::Complete, end);
    // Test the incomplete group's exceptions even when complete groups precede
    // it: R4 includes its ready prefix too when R2 permits it.
    const bool ready_partial = hole > prefix.boundary;
    if (ready_partial) {
        auto& tail = rob.at(group_limit - 1);
        // A continuation/admission barrier can need retirement of this prefix
        // before it can run. These are IO-owned facts, safe before Done; never
        // inspect an owner's mutable reply or scatter state to decide this.
        if (c.blocked() || c.scatter_barrier() || c.parse_backpressure())
            return send(Decision::Slow, hole, 1);
        if (staged >= kWbufInline || prefix.bytes >= 16384)
            return send(Decision::Bytes, hole, 4);
        if (tail.wb_group_valid && unfinished_slow(c, tail.wb_group, hole, group_limit))
            return send(Decision::Slow, hole, 1);
        if (tail.wb_group_valid && busy_owner(c, tail.wb_group, hole, group_limit))
            return send(Decision::OwnerBusy, hole, 2);
    }
    if (prefix.boundary != head && ready_partial) {
        // R1 can send earlier groups while this group's ready prefix stays held.
        // Account it in this pass, including the elapsed interval before its
        // first visit as ROB head. Do not cache bytes without a fresh head walk.
        auto& waiting = rob.at(prefix.boundary).wb_prefix;
        if (waiting.head != prefix.boundary) {
            waiting = {}; waiting.head = waiting.boundary = prefix.boundary;
        }
        if (!waiting.holding) {
            waiting.holding = true;
            if (local) ++local->counters[Holds];
        }
        if (local) local->held(hole - prefix.boundary);
    }
    if (prefix.boundary != head) return send(Decision::Complete, prefix.boundary);
    // Previously staged transport output and pubsub must never get trapped by
    // an empty ROB prefix. It predates this group and has already been admitted.
    if (!prefix.count) return staged ? send(Decision::Single, head) : Decision::Empty;
    if (!prefix.holding) {
        prefix.holding = true;
        if (local) ++local->counters[Holds];
    }
    if (local) local->held(prefix.count);
    c.wb_wait_set(true);
    return staged ? send(Decision::Single, head) : Decision::Hold;
}
inline void info(std::string& body, const Thread* threads, unsigned nthreads) {
    if (!threads) return;
    body += "wb_rule:ifid_groups\r\n";
    uint64_t totals[Count]{};
    auto ratios = [&](const std::string& stem, const uint64_t* row) {
        auto ratio = [&](const char* name, uint64_t a, uint64_t b) {
            char number[64]; std::snprintf(number, sizeof number, "%.6f", b ? double(a) / b : 0.0);
            body += stem + name + ":" + number + "\r\n";
        };
        ratio("mean_group_size", row[Requests], row[Groups]);
        ratio("sends_per_group", row[Sends], row[Groups]);
        ratio("replies_held_per_pass", row[HeldRepliesPasses], row[Passes]);
        ratio("replies_held_time_weighted", row[HeldReplyNs], row[ElapsedNs]);
    };
    for (unsigned t = 0; t < nthreads; ++t) {
        uint64_t values[Count];
        const auto stem = "wb_thread_" + std::to_string(t) + "_";
        for (unsigned i = 0; i < Count; ++i) {
            values[i] = threads[t].published.counters[i].load(std::memory_order_relaxed);
            totals[i] += values[i];
            body += stem + counter_names[i] + ":" + std::to_string(values[i]) + "\r\n";
        }
        body += stem + "running_slow:" + std::to_string(threads[t].slow.running.load(std::memory_order_acquire)) + "\r\n";
        ratios(stem, values);
    }
    for (unsigned i = 0; i < Count; ++i)
        body += std::string("wb_") + counter_names[i] + ":" + std::to_string(totals[i]) + "\r\n";
    ratios("wb_", totals);
}
}  // namespace tomo::wblat
