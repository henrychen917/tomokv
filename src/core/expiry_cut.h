// EXEC, a cross-owner script and every other cross-owner command compare all their
// deadlines with one instant. The IO reads it once, before the first fragment is posted.
// An owner's clock moves on while a fragment waits. Removing a lapsed key by that newer
// clock could take it from a fragment whose instant still sees it, so two keys with one
// deadline, or two reads of one key, could disagree inside one transaction.
//
// Each IO therefore publishes a lower bound of the instants its unfinished units use, and
// an owner physically removes only what lapsed before every bound. Lookups keep their own
// clock: a reader with a later one answers that the key is gone while it is still stored.
//
// Publication is a hazard-pointer handshake with a clock in place of the pointer. The IO
// announces, then reads its clock. The owner read its clock before it scans the bounds. A
// scan that misses the announcement ran before the IO's clock read, so the new instant is
// no earlier than the owner's clock and cannot see anything the owner removes by it.
//
// The bound moves on when units complete, not when their replies retire. A client that
// stops reading its socket cannot hold expiry back.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <utility>

#include "command_clock.h"

#define TOMO_EXPIRY_CUTS 1  // fixtures: this image registers its instants

namespace tomo {

class ExpiryCuts;

// One IO's instants. Three lines: what owners scan, what completing owners count, and what
// only the IO uses.
struct alignas(64) ExpiryCutLane {
private:
    friend class ExpiryCuts;
    static constexpr int64_t kNone = std::numeric_limits<int64_t>::max();

    std::atomic<int64_t> bound{kNone};
    alignas(64) std::atomic<uint32_t> left[2] = {};
    alignas(64) int64_t published = kNone;  // the value in `bound`
    int64_t start[2] = {};
    uint32_t entered[2] = {};
    uint32_t seen[2] = {};  // `left` at the last settle. A stale value only keeps a group longer.
    uint32_t newer = 0;

    uint32_t live(uint32_t group) const { return entered[group] - seen[group]; }
};

class ExpiryCuts {
    using Lane = ExpiryCutLane;

public:
    static constexpr uint32_t kLanes = 128;  // kMaxThreads (asserted where units enter)

    // On IO `io`, before the unit's first fragment can run. Returns the unit's instant.
    template <class Clock>
    static int64_t enter(uint32_t io, uint16_t& ticket, Clock&& clock) {
        Lane& lane = lanes_[io];
        int64_t now;
        if (lane.published == kNone) {
            uint32_t used = used_.load(std::memory_order_relaxed);
            while (io >= used && !used_.compare_exchange_weak(used, io + 1)) {}
            now = announce(lane, clock);
        } else {
            now = clock();
            if (__builtin_expect(now < lane.published, false)) {
                // The wall clock was set back below the units already running here.
                now = announce(lane, clock);
                for (int64_t& start : lane.start) start = std::min(start, now);
            }
        }
        // A new instant joins the newer of two groups. Once the older group is empty the
        // newer one becomes the older, so the bound trails by at most two unit lifetimes
        // and no list of instants is kept.
        uint32_t group = lane.newer;
        if (lane.live(group) && !lane.live(group ^ 1)) lane.newer = group ^= 1;
        if (!lane.live(group)) lane.start[group] = now;
        ++lane.entered[group];
        ticket = static_cast<uint16_t>(1 + 2 * io + group);
        return now;
    }

    // On any thread, once no fragment of the unit can look anything up. Idempotent. The
    // completing owner calls it; the IO repeats it for units that never completed.
    static void leave(uint16_t& ticket) {
        if (!ticket) return;
        const uint32_t at = ticket - 1u;
        ticket = 0;
        lanes_[at >> 1].left[at & 1].fetch_add(1, std::memory_order_release);
    }

    // On IO `io`, once per pass: move its bound past completed units.
    static bool settle(uint32_t io) {
        Lane& lane = lanes_[io];
        if (lane.published == kNone) return false;
        for (uint32_t group = 0; group < 2; ++group)
            lane.seen[group] = lane.left[group].load(std::memory_order_acquire);
        const uint32_t older = lane.newer ^ 1;
        const int64_t bound = lane.live(older)        ? lane.start[older]
                              : lane.live(lane.newer) ? lane.start[lane.newer]
                                                      : kNone;
        if (bound == lane.published) return false;
        lane.published = bound;
        lane.bound.store(bound, std::memory_order_release);
        return true;
    }

    // On an owner. `now` is a clock value read before this call. A key is removable when
    // its deadline is below the result, a hash field when its deadline is not above it.
    //
    // The bounds are read once per clock value. That stays right however long the value is
    // used, because whatever the scan missed is no earlier than it. It is also what makes
    // one lookup's answers agree: the caller first announces a removal and then performs
    // it. A scan that meets an IO between its announcement and its clock read therefore
    // removes nothing until the clock moves on, instead of asking again.
    [[gnu::noinline, gnu::cold]] static int64_t reap_bound(int64_t now) {
        struct Sample {
            int64_t now, bound;
        };
        static constinit thread_local Sample sample{};
        if (sample.now != now) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            const uint32_t used = used_.load(std::memory_order_acquire);
            int64_t bound = kNone;
            for (uint32_t io = 0; io < used; ++io)
                bound = std::min(bound, lanes_[io].bound.load(std::memory_order_acquire));
            sample = {now, bound};
        }
        return std::min(now, sample.bound);
    }

    // Units of `io` that have entered and not left. Quiescent callers only.
    static uint32_t outstanding(uint32_t io) {
        const Lane& lane = lanes_[io];
        uint32_t units = 0;
        for (uint32_t group = 0; group < 2; ++group)
            units += lane.entered[group] - lane.left[group].load(std::memory_order_relaxed);
        return units;
    }

private:
    static constexpr int64_t kNone = Lane::kNone;
    static constexpr int64_t kAnnounced = std::numeric_limits<int64_t>::min();

    template <class Clock>
    static int64_t announce(Lane& lane, Clock& clock) {
        lane.bound.store(kAnnounced, std::memory_order_seq_cst);
        lane.published = clock();
        lane.bound.store(lane.published, std::memory_order_release);
        return lane.published;
    }

    inline static Lane lanes_[kLanes];
    inline static std::atomic<uint32_t> used_{0};
};

// LIFETIMES IN A UNIT WITH CLAIMS. A transaction that writes, a script and a command over several keys that writes
// judge their keys one by one. They take effect later, when all parts have run and the last one decides. Whoever finds
// a key gone until then must not be followed by a unit that found it alive. So what a unit has found alive has to be
// alive at its decision. If a deadline has passed since, the unit starts over and finds that key gone.
//
// What it has found gone stays gone, because its claims keep writers out. So all that it has found is true at one
// moment, the decision, whenever each part has looked. A command and a script need no common instant: each part goes by
// the clock of its step. A transaction reads what it has written itself, and time stands still for it as for a script
// that runs. It takes its instant when it has all its places.
//
// A value that the unit has written itself does not count. Nobody else has seen it.
//
// A deadline passes once, so a unit starts over once for each of its keys at most. If it has and one ends again, then
// others renew that key with a lifetime shorter than the unit takes. Such a unit decides by its instant: it has to end.
//
// What cannot be taken back is not repeated either. A unit that writes in place judges by the clock of the step in
// which it runs to its end; one with a child that acts on the server (CONFIG, FUNCTION) decides by its instant. So
// does a unit that has claimed whole shards (KEYS, a DEL of very many keys): among all keys of a shard a deadline
// passes all the time.
//
// Who looks up a key says so if it has a deadline; keys without one cost nothing. A scope collects the earliest during
// one step of a part and hands it to the unit before the part is counted, so the last part knows them all.
class LiveUntil {
public:
    static constexpr int64_t kNoDeadline = std::numeric_limits<int64_t>::max();

    // `writer`: the connection of the unit. Null: this step judges nothing, or belongs to a unit that has a scope.
    LiveUntil(std::atomic<int64_t>* unit, uint64_t writer) : unit_(unit) {
        if (unit) before_ = std::exchange(step_, Step{kNoDeadline, writer});
    }
    ~LiveUntil() { hand_over(); }
    LiveUntil(const LiveUntil&) = delete;
    LiveUntil& operator=(const LiveUntil&) = delete;

    // Before the part is counted: afterwards the unit can be gone. The scope is over.
    void hand_over() {
        if (!unit_) return;
        const int64_t mine = std::exchange(step_, before_).earliest;
        int64_t known = unit_->load(std::memory_order_relaxed);
        while (mine < known &&
               !unit_->compare_exchange_weak(known, mine, std::memory_order_acq_rel)) {}
        unit_ = nullptr;
    }
    // By the last part, right before the decision. Every clock that has found a key gone was read before this one.
    static bool still(const std::atomic<int64_t>& unit, CommandClock::Deciding& deciding, uint32_t worker) {
        return deciding.still(unit.load(std::memory_order_acquire), worker);
    }

    // By each lookup that compares a deadline with the clock: does the unit on this thread not know of an earlier one?
    // Below zero: the key has none. Without a unit nothing is news.
    static bool news(int64_t deadline) { return deadline < step_.earliest && deadline >= 0; }
    static bool judging() { return step_.earliest >= 0; }  // is there a unit on this thread?
    static void note(int64_t deadline) { step_.earliest = deadline; }
    static uint64_t writer() { return step_.writer; }

private:
    struct Step {
        int64_t earliest;
        uint64_t writer;
    };
    static inline constinit thread_local Step step_{std::numeric_limits<int64_t>::min(), 0};
    std::atomic<int64_t>* unit_;
    Step before_;
};

}  // namespace tomo
