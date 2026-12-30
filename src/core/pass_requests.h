// A worker's private IO pass. CQ and output work never spend parser credit.
#pragma once
#include "../base/accounting.h"
#include "../base/geometry.h"
#include "../base/pointer_map.h"
#include "../cmd/command.h"
#include "atomic_admission.h"
#include "round.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tomo {
struct PassRequests {
    int reserved = 0;  // preserve counter alignment
    // What a pass may post. The rings are sized for the allowance, and an even flow of it keeps
    // them and the pools within bounds. It is the same however long the passes of a worker are. So
    // one that has fallen behind takes in less and catches up. A share that grew with the length of
    // the passes kept the rate of its connections up, but its queues and its caches never recovered,
    // and all others waited for it (MGET and MSET of 8 keys: 10 to 14% less). What lasts is for the
    // balancer, which shares out the shards.
    uint32_t allowance = 0;
    // How much dearer a gather is here on average than within one cache slice (handover_price). A command with
    // one key waits for one owner, and what bounds such commands is that every owner gets enough of them at a
    // time: `price` times as many may be under way. A command over several owners keeps its state until the last
    // one has answered. What bounds these is the cache of this worker, wherever the owners are: here everything
    // that they name counts `price` times.
    uint32_t price = 1;
    // What the connections of this worker have under way, in keys and values: from the visit that
    // dispatched a command until its reply is taken over. This is bounded as well, and not only what one
    // pass adds to it: by the allowance, or by `bound` where that is more (under_way_allowance), times the
    // price. What is taken in while so much is under way waits for the owners in any case, and what a
    // command has touched has left the caches when they get there. While it is reached nobody gets a turn,
    // until answers make room (docs/design/worker-scheduling.md).
    uint32_t bound = 0;
    uint64_t under_way = 0;
    // A standstill: turns are wanted, and there has been no answer for twice as long as a pass takes.
    // An answer that waits only for passes would have come, behind the one that ran and the next. So
    // what is under way waits for something else, such as a long command, and has left the caches by
    // now. It does not count any longer. A connection's part is worth nothing if it was counted before
    // the last of these, so nobody has to go through them all.
    uint32_t standstills = 0;
    uint64_t most_under_way = UINT64_MAX;  // that bound times the price, or none (at)
    uint64_t pass_ns = 0, awake_ns = 0;    // when this pass began, and the same without all sleep
    uint64_t wanted_ns = 0;                // since when turns are wanted and no answer has come, or 0
    rounds::Peak pace;                     // how long passes take that bring answers
    bool answers = false;
    bool capped = false, fresh = false;
    bool retrying = false, deferred_move = false;
    // Connections that were refused a turn and went into the line, and all that were looked at.
    uint64_t arena_bytes = 0, skipped = 0, looks = 0;
    uint64_t used = 0, published = 0;
    uint64_t cursor = 0, busy_cursor = 0;  // of the round inside a busy script
    uint64_t wait_visits = 0, fresh_visits = 0;
    // A waiter released by this walk cannot enter the fresh set again until
    // the next pass. Membership never outlives the deferred free fence.
    PointerSet retried;

    // Only interrupted visits need storage. Byte counts survive a quiescent
    // buffer rebase. Dispatch and connection identities reject stale entries.
    // Only a final, ordinary point whose physical lane is full can
    // identify every remaining dependency of an interrupted gate.
    struct Room {
        unsigned owner = kMaxThreads, shard = 0, cell = 0;
        uint64_t starts = 0, route = 0, controls = 0;
    };
    struct Gate {
        uint64_t client_id, dispatch, end;
        uint32_t bytes;
        // Capture in the same units as Client::last_interaction_s. A later
        // receive can update that clock while the original gate is sealed.
        uint32_t arrival_s = 0;
        // The same gate can outlive both a parser visit and its first replies.
        uint64_t group_begin = UINT64_MAX;
        Room room{};
        bool window_open = false;  // its batch has opened a group
    };
    PointerMap<Gate> paused;
    std::atomic<uint64_t> passes{0}, requests{0}, tasks{0}, caps{0}, deferred{0}, looked{0};
    std::atomic<uint64_t> waiters{0}, visits{0}, peak{0}, copies{0}, copied_bytes{0}, owned_bytes{0};
    std::atomic<uint64_t> under_way_now{0}, standstills_now{0};  // for INFO, as of the end of the last pass
    // Keys combine the request's group bit with its 24-bit FIFO slice index.
    std::unordered_map<uint32_t, std::vector<char>> parked;
    std::unordered_map<const void*, uint64_t> held;
    static void bump(std::atomic<uint64_t>& n, uint64_t by = 1) {
        n.store(n.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);
    }
    bool full() {
        if (!allowance || used < allowance) return false;
        capped = true;
        return true;
    }
    bool offer_fresh() {
        if (room()) wanted_ns = 0;
        else if (!stands_still()) {
            capped = true;
            return false;
        }
        // The last waiter's indivisible visit can consume all of Q. The
        // first ready fresh connection still gets its own whole turn.
        return !fresh || !full();
    }
    // Is there room for another turn, now or in the next pass?
    bool room() const { return under_way < most_under_way; }
    // There is not. At this time there will be, if no answer comes before.
    uint64_t standstill_ns() const {
        return rounds::add(wanted_ns, rounds::multiply<uint64_t>(2, pace.most()));
    }
    [[gnu::noinline]] bool stands_still() {
        if (!wanted_ns) wanted_ns = pass_ns;
        if (pass_ns < standstill_ns()) return false;
        ++standstills;
        under_way = wanted_ns = 0;
        return true;
    }
    // A pass begins at this time, on a worker that has slept so long in all. If the last one brought
    // answers, it says how long a pass takes. One that is long for a reason of its own (a command that
    // takes a second) counts twice what is known, no more. If every answer waits for the disk, what is
    // done before its next write begins is answered with it: then as much as possible is right.
    void at(uint64_t now, uint64_t slept, bool disk_answers) {
        most_under_way = allowance && !disk_answers ? uint64_t{std::max(allowance, bound)} * price : UINT64_MAX;
        const uint64_t awake = now - slept;
        if (std::exchange(answers, false)) {
            const uint64_t took = awake - awake_ns, most = pace.most();
            pace.learn(most ? std::min(took, rounds::add(most, most)) : took);
            wanted_ns = 0;
        }
        awake_ns = awake;
        pass_ns = now;
    }
    // What is counted for the connection.
    template <class Client> uint32_t& part(Client& c) {
        if (c.under_way_since() != standstills) {
            c.under_way_since() = standstills;
            c.under_way() = 0;
        }
        return c.under_way();
    }
    // A visit has dispatched the commands `begin` to `end`. One that waits for an event, however long,
    // holds nothing in the caches: its connection does not count until the next command.
    template <class Client> void dispatched(Client& c, uint64_t begin, uint64_t end) {
        if (c.blocked()) return forget(c);
        uint32_t named = 0;
        for (auto id = begin; id != end; ++id) {
            const auto& op = c.rob().at(id);
            const uint32_t names = std::max(2u, op.argc()) - 1;
            named += price == 1 || one_owner(op) ? names : names * price;
        }
        part(c) += named;
        under_way += named;
    }
    template <class Op> static bool one_owner(const Op& op) {
        return op.spec && op.spec->first_key == 1 && op.spec->last_key == 1 &&
               !(op.spec->flags & (CmdFlags::ScriptRoute | CmdFlags::Transaction));
    }
    // `n` commands of the connection have been answered, and take their part with them: as much as a
    // command of it has on average. Once none is left, all of it goes, so no error can stay behind.
    template <class Client> void answered(Client& c, uint32_t n) {
        uint32_t& its = part(c);
        const uint32_t left = c.rob().in_flight();
        const uint32_t theirs = left ? uint32_t(uint64_t{its} * n / (uint64_t{left} + n)) : its;
        its -= theirs;
        under_way -= theirs;
        answers = true;
    }
    // The connection closes, moves to another worker, or waits for an event.
    template <class Client> void forget(Client& c) { under_way -= std::exchange(part(c), 0); }
    void begin() {
        used = published = wait_visits = fresh_visits = skipped = looks = 0;
        capped = fresh = false;
        if (!retried.empty()) retried.clear();
    }
    void finish() {
        bump(passes);
        bump(requests, published);
        bump(tasks, used);
        if (wait_visits) bump(waiters, wait_visits);
        if (fresh_visits) bump(visits, fresh_visits);
        if (capped) bump(caps);
        if (skipped) bump(deferred, skipped);
        if (looks) bump(looked, looks);
        if (used > peak.load(std::memory_order_relaxed)) peak.store(used, std::memory_order_relaxed);
        under_way_now.store(under_way, std::memory_order_relaxed);
        standstills_now.store(standstills, std::memory_order_relaxed);
    }
    [[gnu::always_inline]] uint64_t queued(const void* client) const {
        return held.empty() ? 0 : queued_held(client);
    }
    [[gnu::noinline]] uint64_t queued_held(const void* client) const {
        auto it = held.find(client);
        return it == held.end() ? 0 : it->second;
    }
    // False: the connection had less in line than it gives back. It closes.
    [[nodiscard]] bool consume(const void* client, uint64_t n) {
        if (!n) return true;
        const auto it = held.find(client);
        uint64_t none = 0;
        const bool right = tomokv_accounting::take_off(it == held.end() ? none : it->second, n,
                                                       "input bytes in line of a client");
        if (it != held.end() && !it->second) held.erase(it);
        const auto owned = owned_bytes.load(std::memory_order_relaxed);
        owned_bytes.store(owned - std::min(owned, n), std::memory_order_relaxed);
        return right;
    }
};
inline std::array<std::unique_ptr<PassRequests>, kMaxThreads> pass_request_states;
inline thread_local PassRequests* pass_requests_local = nullptr;
struct PassRequestWindow {
    PassRequests* state = pass_requests_local;
    explicit PassRequestWindow() { if (state) state->begin(); }
    ~PassRequestWindow() { if (state) state->finish(); }
};
// For the retirement of replies, which also runs on the thread that stops the server.
template <class Client> inline void pass_answered(Client& c, uint32_t n) {
    if (n && pass_requests_local) pass_requests_local->answered(c, n);
}

// The framing site debits one. Add the other posts once at the physical
// planning site, before testing room. Published holder waves have no visit.
inline void pass_fanout(uint32_t posts) {
    if (posts > 1 && pass_requests_local) pass_requests_local->used += posts - 1;
}

// Move/remap readiness is known only inside the blocking state machine.
// Cancellation, timeout and checking a sleeping waiter cost no parser turn.
inline bool pass_attempt_move() {
    auto* s = pass_requests_local;
    if (!s) return true;
    if (!s->retrying && !s->offer_fresh()) {
        s->deferred_move = true;
        return false;
    }
    ++s->used;
    return true;
}

// Command ids are compared by distance, as the reorder buffer does: they may wrap.
[[gnu::always_inline]] inline bool id_before(uint64_t a, uint64_t b) { return int64_t(a - b) < 0; }

template <class Client> struct PassVisit {
    Client& client;
    PassRequests* pass = pass_requests_local;
    uint64_t begin, end;
    uint32_t limit;
    bool incomplete = false;
    bool resumed = false;
    bool window_open = false;
    atomic_window::Visit* window = nullptr;  // the worker's, once enter() has named it
    atomic_window::Visit outer{};
    PassVisit(Client& c, uint64_t slots)
        : client(c), begin(c.rob().dispatch_id()), end(begin + slots), limit(c.rlen()) {
        if (!pass) return;
        if (!pass->paused.empty()) {
            auto it = pass->paused.find(&c);
            if (it != pass->paused.end()) {
                auto& g = it->second;
                if (g.client_id == c.id() && g.dispatch == begin) {
                    limit = c.rpos() + std::min(g.bytes, limit - c.rpos());
                    if (id_before(g.end, end)) end = g.end;
                    window_open = g.window_open;
                }
                resumed = true;
            }
        }
    }
    // A visit that goes on with a paused batch goes on opening groups if the batch had begun to.
    void enter(atomic_window::Visit& state) {
        window = &state;
        outer = state;
        state = window_open ? atomic_window::Visit::Open : atomic_window::Visit::Fresh;
    }
    ~PassVisit() {
        if (window) {
            window_open = *window == atomic_window::Visit::Open;
            *window = outer;
        }
        if (!pass) return;
        const auto id = client.rob().dispatch_id();
        pass->published += id - begin;
        if (id != begin) pass->dispatched(client, begin, id);
        if (!incomplete && client.has_input(limit) && id_before(id, end) && !client.closing() && !client.dead()) {
            auto& g = pass->paused[&client];
            const auto arrival = resumed && g.client_id == client.id() && g.dispatch == begin
                                     ? g.arrival_s : client.last_interaction_s();
            g = {client.id(), id, end, limit - client.rpos(), arrival};
            g.window_open = window_open;
        } else if (resumed) {
            pass->paused.erase(&client);
        }
    }
};

// Restricted Lua service is a nested IO pass. It must be able to receive
// SCRIPT/FUNCTION KILL even if the caller has already spent its allowance.
struct PassRequestSuspend {
    PassRequests* saved = pass_requests_local;
    PassRequests nested;
    PassRequestSuspend() {
        if (saved) {
            nested.allowance = saved->allowance;
            nested.price = saved->price;
            nested.bound = saved->bound;
            nested.under_way = saved->under_way;
            nested.most_under_way = saved->most_under_way;
            nested.standstills = saved->standstills;
            nested.cursor = saved->busy_cursor;
            nested.paused.swap(saved->paused);
            pass_requests_local = &nested;
        }
    }
    ~PassRequestSuspend() {
        if (saved) {
            saved->busy_cursor = nested.cursor;
            saved->under_way = nested.under_way;
            saved->standstills = nested.standstills;
            saved->answers |= nested.answers;
            nested.paused.swap(saved->paused);
            PassRequests::bump(saved->passes);
            PassRequests::bump(saved->requests, nested.published);
            PassRequests::bump(saved->tasks, nested.used);
            if (nested.capped) PassRequests::bump(saved->caps);
        }
        pass_requests_local = saved;
    }
};

std::string pass_requests_report(uint32_t tid, bool json = false, uint64_t enters = UINT64_MAX);
}  // namespace tomo
