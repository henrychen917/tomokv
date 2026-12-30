// The clock of commands: they judge lifetimes by it, and those that they set count from it.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <ctime>
#include <iterator>
#include <limits>
#include <thread>
#include <utility>

namespace tomo {

// Wall clock in milliseconds. Key deadlines are absolute CLOCK_REALTIME milliseconds, so ANYTHING
// that will be compared against a deadline must come from here and never from now_ns() (signal.h) --
// that one is CLOCK_MONOTONIC, so its "milliseconds" are milliseconds since boot and sit roughly
// five orders of magnitude below any real deadline. A monotonic value used as an expiry cut does
// not skew the answer, it disables expiry outright.
[[gnu::always_inline]] inline int64_t now_realtime_ms() {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

#if !TOMO_STRICT_BUILD
// Default order: the machine's clock. A worker reads it once per batch.
class CommandClock {
public:
    static int64_t now() { return now_realtime_ms(); }
    // The machine's time, for what has no place in the order: how long a client waits. `now`: of this pass.
    static int64_t machine(int64_t now) { return now; }
    static int64_t enter(int64_t time) { return time; }
    static bool settled() { return true; }
    static void settle() {}
    // Around the decision of a unit, see below.
    struct Deciding {
        // Is every key alive that the unit has found alive? `until`: the earliest of their deadlines (LiveUntil).
        bool still(int64_t until, uint32_t) const {
            return until == std::numeric_limits<int64_t>::max() || until >= now_realtime_ms();
        }
        void done() {}
    };
};
#else
// Strict order: time is part of the order.
//
// A command over several keys is decided at one moment and can be seen at a later one: the prefix M must pass its
// ticket first. What it has found alive was alive when it was decided. Suppose the lifetime of such a key ends in
// between. Whoever is told so then reads what the command has not changed yet, and afterwards the command comes and
// has found the key alive. No order explains that.
//
// So the server has one clock for all commands, and that goes on only when everything can be seen that has been decided
// by an earlier time. Whoever finds it behind the machine's clock moves it on and waits for that: for a few instructions
// of other threads, as M does. So nobody ever gets a time from before he asked. The clock never goes back: if
// somebody sets the machine's back, ours stands until that has caught up, and lifetimes are longer by at most as much.
//
// 1. Who moves the clock on says first where to: he raises `next_`. Then he waits until no announcement has an earlier
//    time, reads the last ticket drawn, waits until M has reached that ticket, and sets the clock.
// 2. A unit announces its decision and then reads `next_`. It starts over if a key that it found alive has ended by
//    then. Otherwise it writes that time into its announcement, draws its ticket, publishes its decision and takes the
//    announcement back (Deciding).
// 3. What runs on one worker in one step decides without an announcement. Before a worker goes on to a later time, or
//    lets another worker choose the moment at which its keys are read, it waits until everything that it has decided
//    can be seen (`enter`, `settle`).
// 4. A reader takes the time first and then the cut that it reads at.
//
// Why nobody is told that a key has ended before he can see a unit that found it alive: let the clock have gone on to
// T, past the end of the key. In 1 and in 2 each side writes before it reads, all in one order (seq_cst), so at least
// one of them has seen what the other wrote. If the unit has seen `next_`, it has read T or later and found the key
// over. Otherwise the other has found the announcement with its earlier time, or found it taken back already. In both
// cases the unit's ticket was drawn when he read the last one, and M had passed it when he set the clock. By 4 every
// reader who goes by T sees the unit. A unit that ran in one step ran on the worker that judges all its keys, and 3
// speaks for that. Nothing here depends on what the machine's clock does.
//
// Why nobody waits for ever: after `next_` is raised no announcement gets an earlier time, and the last ticket is read
// once. Whoever has an announcement or a ticket that is not published yet is waited for, and waits for nobody: if he
// asks for the time all the same, the clock stands for him (`wait`). tests/strict_clock_model.py tries every order of
// these steps.
struct alignas(64) CommandClockLane {
    static constexpr int64_t kNone = std::numeric_limits<int64_t>::max();
    static constexpr int64_t kAnnounced = std::numeric_limits<int64_t>::min();
    std::atomic<int64_t> time{kNone};  // by which this worker has judged the lifetimes of what it decides
};
class CommandClock {
    using Lane = CommandClockLane;
    using Ticket = std::atomic<uint64_t>;
    static constexpr int64_t kNone = Lane::kNone;

public:
    static constexpr uint32_t kLanes = 128;  // kMaxThreads (asserted where units are decided)

    // `held`: while DEBUG STRICT-M-HOLD keeps M where it is, nobody waits for it, and the clock stands.
    static void bind(const Ticket& drawn, const Ticket& seen, const Ticket& held) {
        drawn_ = &drawn, seen_ = &seen, held_ = &held;
        next_.store(now_realtime_ms(), std::memory_order_seq_cst);
        time_.store(next_, std::memory_order_seq_cst);
    }
    static void unbind(const Ticket& drawn) {
        if (drawn_ != &drawn) return;
        drawn_ = seen_ = held_ = nullptr;
        mine_ = {};  // the next server of this thread counts from the start
    }

    static int64_t now() {
        const int64_t time = time_.load(std::memory_order_acquire);
        const int64_t wanted = std::max(now_realtime_ms(), next_.load(std::memory_order_relaxed));
        return __builtin_expect(wanted <= time, true) ? time : go_on(wanted);
    }
    static int64_t machine(int64_t) { return now_realtime_ms(); }

    // This worker goes by `time` from here on: the next batch, a unit with an instant of its own, or back from one.
    // Returns the time that it may go by.
    static int64_t enter(int64_t time) {
        if (time > mine_.time) {
            settle();
            if (mine_.ticket) return mine_.time;  // held
        }
        return mine_.time = time;
    }
    // Can everything be seen that this worker has decided?
    static bool settled() {
        if (mine_.ticket && (!seen_ || seen_->load(std::memory_order_seq_cst) >= mine_.ticket))
            mine_.ticket = 0;
        return !mine_.ticket;
    }
    static void settle() { (void)wait(settled); }
    // This worker has drawn so many tickets, and later: it has published so many, up to this one.
    static void drew(uint64_t tickets) { mine_.open += tickets; }
    static void decided(uint64_t ticket, uint64_t tickets) {
        mine_.open -= std::min(mine_.open, tickets);
        mine_.ticket = std::max(mine_.ticket, ticket);
    }

    // Around the decision of a unit: from the look at its lifetimes until its ticket is published.
    class Deciding {
        std::atomic<int64_t>* lane_ = nullptr;

    public:
        Deciding() = default;
        ~Deciding() { done(); }
        Deciding(const Deciding&) = delete;
        Deciding& operator=(const Deciding&) = delete;

        // Is every key alive that the unit has found alive? `until`: the earliest of their deadlines (LiveUntil).
        bool still(int64_t until, uint32_t worker) {
            if (until == kNone) return true;
            auto& lane = lanes_[worker].time;
            // This worker has announced an earlier time already, for the unit before in a batch or for one around
            // this. It stands until both are published.
            if (mine_.deciding) return until >= wanted();
            mine_.deciding = true;
            lane_ = &lane;
            lane.exchange(Lane::kAnnounced, std::memory_order_seq_cst);
            const int64_t time = wanted();
            if (until < time) {
                done();
                return false;
            }
            lane.store(time, std::memory_order_release);
            return true;
        }
        void done() {
            if (!lane_) return;
            std::exchange(lane_, nullptr)->store(kNone, std::memory_order_release);
            mine_.deciding = false;
        }
    };

private:
    static int64_t wanted() {
        return drawn_ ? next_.load(std::memory_order_seq_cst) : now_realtime_ms();
    }
    template <typename Ready>
    static bool wait(Ready&& ready) {
        while (!ready()) {
            if (mine_.deciding || mine_.open || held_->load(std::memory_order_relaxed)) return false;
            std::this_thread::yield();
        }
        return true;
    }
    static void raise(std::atomic<int64_t>& clock, int64_t to) {
        int64_t at = clock.load(std::memory_order_seq_cst);
        while (at < to && !clock.compare_exchange_weak(at, to, std::memory_order_seq_cst)) {}
    }
    [[gnu::noinline]] static int64_t go_on(int64_t wanted) {
        if (!drawn_) return wanted;  // a fixture without a server
        raise(next_, wanted);
        const auto no_earlier = [&] {
            return std::all_of(std::begin(lanes_), std::end(lanes_), [&](const Lane& lane) {
                return wait([&] { return lane.time.load(std::memory_order_seq_cst) >= wanted; });
            });
        };
        const auto all_seen = [&] {
            const uint64_t drawn = drawn_->load(std::memory_order_seq_cst);
            return wait([&] { return seen_->load(std::memory_order_seq_cst) >= drawn; });
        };
        if (no_earlier() && all_seen()) raise(time_, wanted);
        return time_.load(std::memory_order_acquire);
    }

    struct Worker {
        int64_t time;
        uint64_t ticket;  // the last one that it has published, or 0 if that can be seen
        uint64_t open;    // tickets that it has drawn and not published yet
        bool deciding;    // its lane has an announcement
    };
    alignas(64) static inline std::atomic<int64_t> time_{0};  // of all commands
    static inline std::atomic<int64_t> next_{0};              // somebody moves on to this one
    alignas(64) static inline constinit const Ticket* drawn_ = nullptr;
    static inline constinit const Ticket* seen_ = nullptr;
    static inline constinit const Ticket* held_ = nullptr;
    static inline Lane lanes_[kLanes];
    static inline constinit thread_local Worker mine_{0, 0, 0, false};
};
#endif

}  // namespace tomo
