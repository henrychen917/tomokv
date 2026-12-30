// The window of open multi-key work: how much may be admitted and not yet retired.
// Dispatch and retirement use it through server.h. Design and proof: docs/design/multi-key-commands.md#how-much-may-be-open;
// tests/v13_window_model.cc runs this header.
#pragma once
#include "round.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace tomo {

// A group keeps versions of its keys, a scatter read keeps space for the answers. With too little
// open, workers wait for each other. With too much, the open commands push each other out of cache.
// The best limit depends on the machine, the values and the load. Find it by trying.
//
// W1  An empty worker always admits a batch, however wide. Frames waiting for room go in arrival
//     order. A group behind a barrier is out of the running until the barrier goes.
// W2  Try high, low, low, high so both see the drift. Compare even when the high limit held nobody
//     back. If it wins, sleep there. If even the low limit held nobody back, stop at once. After
//     finding enough room, wake only for refusals within one measured round trip of each other.
// W3  While both limits hold frames back, doubling must buy a hundredth more throughput to pay
//     for the memory. Idle time counts in favour of more room. When the high limit lets everyone
//     through, there is no memory discount: less must be measurably faster to win. A non-negative
//     score for high after both orders is enough to stop searching in that case.
// W4  A command can hang behind a long command or an older claim. If frames wait and nothing has
//     come back for twice as long as a command took lately, let one more batch in (Patience).
// W5  Count what runs. An EXEC in line at a key returns its room once. The last placer takes
//     it back unconditionally, even above the limit. Waiting at admission would save no queued
//     commands: the connection has already kept them all, and can have only one such EXEC.
//
// Each worker counts keys it admitted itself. Their completions wake it. Once a parse visit opens
// the window, the rest of that batch goes with it. Splitting a pipeline into single replies teaches
// the client to send single commands from then on.
namespace atomic_window {

// The parse visit under way on a worker: none, one without a receipt, one with a receipt.
enum class Visit : uint8_t { None, Fresh, Open };

// A waiter's requirement survives the active walk clearing a connection's backpressure hint.
// The list supplies the order. These counts let a fresh read and the park path tell in O(1)
// whether anyone can use room even while groups are barred.
enum class Wait : uint8_t { None, Group, Read };
struct Line {
    uint32_t groups = 0, reads = 0;

    explicit operator bool() const { return groups || reads; }
    bool eligible(bool barred) const { return reads || (groups && !barred); }
    static bool eligible(Wait need, bool barred) {
        return need == Wait::Read || (need == Wait::Group && !barred);
    }
    void change(Wait before, Wait after) {
        if (before == after) return;
        if (before == Wait::Read) --reads;
        if (before == Wait::Group) --groups;
        if (after == Wait::Read) ++reads;
        if (after == Wait::Group) ++groups;
    }
};

// How long commands take. One at a time is timed, so that costs two readings of the clock per round
// trip. The receipt records the key count, whether this is a read and whether it is timed.
struct Patience {
    static constexpr uint64_t read = uint64_t{1} << 62;
    static constexpr uint64_t timed = uint64_t{1} << 63;
    uint64_t opened_ns = 0;            // when the command that is timed now was opened, or 0
    std::atomic<uint64_t> took_ns{0};  // how long the last timed one was open. Others read it too
    uint64_t since_ns = 0;             // frames wait and nothing has come back since then
    uint32_t back = 0, back_then = 0;  // commands that have come back, and those by that time
    uint64_t extra = 0;                // keys above the limit, because something hangs
    uint64_t start(uint64_t receipt, uint64_t now) {
        opened_ns = now;
        return receipt | timed;
    }
    // A command that never got to its owners says nothing about the time. One that hung says little about
    // the others, so one measurement at most doubles the time: when commands do take longer, the next
    // few say so, too.
    void stop(bool ran, uint64_t now) {
        if (ran) {
            const uint64_t open = std::max<uint64_t>(1, now - std::min(now, opened_ns));
            const uint64_t before = took_ns.load(std::memory_order_relaxed);
            took_ns.store(before ? std::min(open, rounds::multiply<uint64_t>(2, before)) : open,
                          std::memory_order_relaxed);
        }
        opened_ns = 0;
    }
    // While frames wait: at this time one more batch may open. Twice, because one command in two takes
    // longer than the last, but one that takes twice as long is held up by something.
    uint64_t deadline() const {
        return rounds::add(since_ns,
                           rounds::multiply<uint64_t>(2, took_ns.load(std::memory_order_relaxed)));
    }
    bool over(uint64_t now) {
        if (back != back_then || !since_ns) {
            back_then = back;
            since_ns = now;
        }
        if (now < deadline()) return false;
        since_ns = now;
        return true;
    }
};
inline uint32_t keys_of(uint64_t receipt) { return static_cast<uint32_t>(receipt); }

// Owners return the keys of waiting EXECs here. The admitter owns its gross sum throughout.
// A parser below its limit need not read this line. Only the park recheck needs the SC load.
struct alignas(64) Standing {
    std::atomic<uint64_t> keys{0};
    uint64_t running(uint64_t admitted, std::memory_order order = std::memory_order_relaxed) const {
        return admitted - keys.load(order);
    }
};

// One mark per EXEC. The first refusal races only other refusals. All have finished before
// the last placement (watch_pending), or before the IO can transfer or retire the receipt.
class ReturnedRoom {
    std::atomic<bool> returned_{false};

public:
    bool returned() const { return returned_.load(std::memory_order_relaxed); }
    bool give(Standing& line, uint64_t receipt) {
        if (returned() || returned_.exchange(true, std::memory_order_relaxed)) return false;
        line.keys.fetch_add(keys_of(receipt), std::memory_order_seq_cst);
        return true;
    }
    void take(ReturnedRoom& previous) {
        returned_.store(previous.returned(), std::memory_order_relaxed);
        previous.returned_.store(false, std::memory_order_relaxed);
    }
    void reclaim(Standing& line, uint64_t receipt) {
        if (!returned()) return;
        line.keys.fetch_sub(keys_of(receipt), std::memory_order_relaxed);
        returned_.store(false, std::memory_order_relaxed);
    }
};

// What the workers have done so far. Whoever ends a turn adds it up.
struct Totals {
    uint64_t keys = 0;      // of the commands admitted
    uint64_t commands = 0;  // the same commands
    uint64_t batches = 0;   // visits that opened the window
    uint64_t others = 0;    // all other commands
    uint64_t refused = 0;   // frames that the window held back
    uint64_t idle_ns = 0;
};

// The limit of the whole server. One worker at a time ends a turn, any that comes along when it is
// due. All numbers here are about trying and not about the machine: how sure to be, and how much a
// gain has to be worth.
class Climb {
public:
    static constexpr uint64_t never = UINT64_MAX;
    // Read by all workers, written a few times per hundredth of a second and never while no frame waits.
    std::atomic<uint32_t> limit{1};  // keys that a worker may have open and still open more
    bool looks = true;               // the look ahead (Look). False only in the negative control of the model
    std::atomic<uint64_t> due_ns{never};

    // A first refusal starts the search. After a limit let everybody through, a lone
    // refusal is no evidence that the load has changed. Date joins, never retries.
    void held_back(uint64_t now, uint64_t took) {
        if (due_ns.load(std::memory_order_relaxed) != never) return;
#if !TOMO_STRICT_BUILD
        const uint64_t last = last_wait_.exchange(now, std::memory_order_relaxed);
        if (last != never && took && (!last || now - std::min(now, last) > took)) return;
#else
        (void)took;
#endif
        uint64_t asleep = never;
        due_ns.compare_exchange_strong(asleep, now, std::memory_order_relaxed);
    }
    bool try_lock() { return !busy_.test_and_set(std::memory_order_acquire); }
    void unlock() { busy_.clear(std::memory_order_release); }

    // Ends the turn that is due. `took`: how long a command takes at the moment.
    void turn(uint64_t now, const Totals& all, uint64_t took, uint32_t workers) {
        const uint64_t due = due_ns.load(std::memory_order_relaxed);
        if (due == never || now < due || !took) return;
        if (phase_ == Phase::Asleep) {
#if !TOMO_STRICT_BUILD
            // Without a batch size, both probes would start at one key.
            if (!batch_ && all.batches) batch_ = double(all.keys) / double(all.batches);
#endif
            started_ = now;
            ratio_ = std::max(ratio_, 2.0);  // much can have changed
            score_ = 0, came_ = 0, turn_ = 0;
            look_ = {};
            if (looks) look_ahead(now);
            return begin(now, took);
        }
        if (phase_ == Phase::Settling) return measure(now, all, took);
        const double ns = double(now - start_ns_);
        // The load has stopped in between, or this worker was away.
        if (now - start_ns_ > 2 * (due - start_ns_)) {
            turn_ = 0;
            return begin(now, took);
        }
        const Totals& was = start_;
        const bool free = all.refused == was.refused;
#if TOMO_STRICT_BUILD
        // Strict counts groups alone and keeps its stop at the first unconstrained limit.
        if (all.batches == was.batches || free) {
            open_ = std::max(open_, level(up()));
            batches_now.store(static_cast<float>(open_), std::memory_order_relaxed);
            limit.store(keys(open_), std::memory_order_seq_cst);
            return sleep(now, false);
        }
#else
        if (all.batches == was.batches || (free && !up()))
            return sleep(now, all.batches != was.batches);
        if (up() && free != high_free_) {
            high_free_ = free;
            score_ = 0;  // do not carry a memory discount into a throughput-only comparison
        }
#endif
        const double seen = double(all.keys - was.keys) / double(all.batches - was.batches);
        batch_ = batch_ ? (3 * batch_ + seen) / 4 : seen;
        speed_ = double(all.batches - was.batches) / ns;
        Side& side = sides_[up()];
        // A worker counts a command and its place in the window one after the other, so `others` can fall.
        side = {double(all.keys - was.keys) / ns,
                double(all.others - std::min(all.others, was.others)) / ns,
                double(all.commands - was.commands) / ns,
                double(all.idle_ns - was.idle_ns) / ns / workers};
        const bool pair = turn_ & 1, before = up();
        bool moves = false;
        if (pair) {
            weigh();
            const bool certain = std::abs(score_) >= sure;
            if (look_.on) {
                if (certain || ++look_.pairs == 4) {
                    looked(now, certain && score_ > 0);
                    turn_ = 0;
                    return begin(now, took);
                }
            } else {
                moves = certain || (high_free_ && turn_ == 3 && score_ >= 0);
                if (moves && step() && high_free_) {
                    if (ratio_ <= 2) return sleep(now, true);
                    ratio_ = 2;  // what lies between the last place and this one has not been compared yet
                }
                // Behind a limit that lets everybody through there is nothing to see.
                if (turn_ == 3 && looks && !high_free_ && now >= look_.due) {
                    look_ahead(now);
                    turn_ = 0;
                    return begin(now, took);
                }
            }
        }
        turn_ = (turn_ + 1) & 3;
        if (up() == before && !moves) return measure(now, all, took);
        begin(now, took);
    }

    // For INFO: batches that may be open, and the steps that led there.
    std::atomic<float> batches_now{1};
    std::atomic<uint64_t> raised{0}, lowered{0}, search_ns{0};

private:
    // One side has to be this much ahead in sum, as a logarithm. Turns differ by a few hundredths even
    // with the same limit, and those cancel out before they get there.
    static constexpr double sure = 0.2;
    static constexpr double worth = 0.01;  // W3: the gain that doubling has to bring
    static constexpr double idle_counts =
        0.1;  // W3: a tenth of the idle time counts as such a gain
    static constexpr double near = 1.2, far = 4;  // the two limits in batches: between these ratios
    // A turn answers this many batches, so that a batch more or less by chance is less than a hundredth.
    static constexpr double batches = 256;

    // The search sees no further than its two limits, and the answers can be flat there and rise behind it: what
    // comes back after a pass in any case is answered as fast with one batch open as with two. So it also compares
    // its place with one where `far` times as much is open, when it begins, and again after pauses that grow
    // with every look in vain, until the looks take a hundredth of the time.
    struct Look {
        bool on = false;
        uint8_t pairs = 0;      // comparisons so far
        uint8_t rest = 1;       // the next pause, in units of a look
        uint64_t began = 0, due = 0;
        double score = 0;       // of the search, kept for the time after the look
    };
    enum class Phase : uint8_t { Asleep, Settling, Measuring };
    struct Side {
        double keys = 0, others = 0, commands = 0, idle = 0;
    };
    // Higher, lower, lower, higher: what drifts meanwhile is felt by both alike.
    bool up() const { return turn_ == 0 || turn_ == 3; }
    double level(bool higher) const {
        if (look_.on) return higher ? open_ * far : open_;
        return higher ? open_ * std::sqrt(ratio_) : std::max(1.0, open_ / std::sqrt(ratio_));
    }
    // `n` batches may be open: the next one starts when the keys of n - 1 are left.
    uint32_t keys(double n) const {
        return static_cast<uint32_t>(std::min(1 + (n - 1) * batch_, double(UINT32_MAX / 2)));
    }
    void sleep(uint64_t now, bool enough) {
        phase_ = Phase::Asleep;
        look_.on = false;
        last_wait_.store(enough ? 0 : never, std::memory_order_relaxed);
        search_ns.store(rounds::add(search_ns.load(std::memory_order_relaxed), now - started_),
                        std::memory_order_relaxed);
        // Keep the actual winning limit. Batch size can change during the comparison.
        if (enough) limit.store(std::max(high_keys_, limit.load(std::memory_order_relaxed)),
                                std::memory_order_seq_cst);
        due_ns.store(never, std::memory_order_relaxed);
    }
    void begin(uint64_t now, uint64_t took) {
        const uint32_t probe = keys(level(up()));
        if (up()) high_keys_ = probe;
        limit.store(probe, std::memory_order_seq_cst);
        phase_ = Phase::Settling;  // until the groups of the other limit are back
        due_ns.store(rounds::add(now, rounds::multiply<uint64_t>(2, took)),
                     std::memory_order_relaxed);
    }
    void measure(uint64_t now, const Totals& all, uint64_t took) {
        start_ = all;
        start_ns_ = now;
        phase_ = Phase::Measuring;
        uint64_t ns = rounds::multiply<uint64_t>(speed_ > 0 ? 4 : 32, took);
        if (speed_ > 0) ns = std::max(ns, static_cast<uint64_t>(std::min(batches / speed_, 1e10)));
        due_ns.store(rounds::add(now, ns), std::memory_order_relaxed);
    }
    void look_ahead(uint64_t now) {
        look_.on = true, look_.pairs = 0, look_.began = now;
        look_.score = std::exchange(score_, 0.0);
    }
    // Only what is clearly better there counts, and the search goes on from there. So it cannot jump over a peak
    // to a limit that lets everybody through and is as slow as this one.
    void looked(uint64_t now, bool better) {
        look_.pairs = 0;
        if (better) {
            went(1, far);
            ratio_ = far, look_.rest = 1, look_.score = score_ = 0;
            look_.began = now;  // and once more
            return;
        }
        look_.on = false;
        score_ = look_.score;
        look_.due = rounds::add(now, rounds::multiply<uint64_t>(look_.rest, now - look_.began));
        look_.rest = std::min(2 * look_.rest, 100);
    }
    void went(int way, double by) {
        open_ = std::min(std::max(1.0, way > 0 ? open_ * by : open_ / by), 1e9);
        came_ = way;
        auto& count = way > 0 ? raised : lowered;
        count.store(count.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        batches_now.store(static_cast<float>(open_), std::memory_order_relaxed);
    }
    void weigh() {
        const Side &high = sides_[1], &low = sides_[0];
        // Other commands count too, but never more than the groups. So neither pushes the other out.
        const double others = high.others + low.others, own = high.commands + low.commands;
        const double share = others > 0 ? std::min(0.5, others / (others + own)) : 0;
        const auto gain = [](double a, double b) {
            return a > 0 && b > 0 ? std::clamp(std::log(a / b), -sure / 2, sure / 2) : 0.0;
        };
        const double doublings = std::log2(level(true) / level(false));
        score_ += (1 - share) * gain(high.keys, low.keys) + share * gain(high.others, low.others) +
                  (idle_counts * (high.idle + low.idle) / 2 - (high_free_ ? 0 : worth)) * doublings;
    }
    // Says whether the limit went up.
    bool step() {
        const int way = score_ >= 0 ? 1 : -1;
        const bool stuck = way < 0 && open_ <= 1;
        score_ = 0;
        const double by = std::sqrt(ratio_);
        if (way == came_ && !stuck)
            ratio_ = std::min(ratio_ * by, far);
        else if (came_)
            ratio_ = std::max(by, near);
        went(way, by);
        return way > 0;
    }

    std::atomic<uint64_t> last_wait_{never};
    uint64_t started_ = 0;
    uint32_t high_keys_ = 1;
    bool high_free_ = false;
    std::atomic_flag busy_{};
    Phase phase_ = Phase::Asleep;
    uint8_t turn_ = 0;
    Look look_;
    int came_ = 0;     // the way of the last step
    double open_ = 1;  // batches that may be open
    double ratio_ = far;
    double score_ = 0;
    double batch_ = 0;  // keys that come in one visit
    double speed_ = 0;  // batches per ns
    Totals start_;
    uint64_t start_ns_ = 0;
    Side sides_[2];  // lower, higher
};
}  // namespace atomic_window

}  // namespace tomo
