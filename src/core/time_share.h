// How the time of the owners is shared between long work and everything else (--reorder 1). One share for the
// whole server, searched by measuring it.
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <utility>
#include "round.h"
namespace tomo {
// Long work and everything else take turns (LongYieldAccount). Turns of equal length are fair, but not always a
// good bargain: a client waits for the slowest of the owners that its commands name, so a little more time for
// the others can bring many more answers. The others get `part` times the time of long work, and part goes to where
//
//     log(commands of the others per second) + log(time of long work per second)
//
// is largest. So more time goes to the others as long as they gain more by it, in percent, than long work loses.
// Where time is worth the same at every share, this is one half for each. The others never get less than that, and
// long work never less than one part in B + 1 (B: the width of a gather).
//
// The server tries two shares in turn and goes toward the better one, as the window of open groups does
// (atomic_admission.h). A phase with one share lasts until some owner has had B turns of long work while others
// waited, so its length follows from the machine and the load. After a change nothing is measured for a phase, and for
// as long as medium reads (see below) had to wait before they began: those that were set aside before the change still
// wait then, and their clients send nothing new, so the others look faster than they are. Where both kinds wait at the
// same time for less than half of a phase there is nothing to compare, and the turns are equal again.
//
// MEDIUM READS. A read that takes longer than four cheap commands but less than a gather (32) holds up the others, and
// setting it aside has a price: more passes, with fewer commands and shorter replies in each. Which of the two is
// more depends on the size of its reply, on the caches and on the clients. So that is tried as well: medium reads are
// set aside in some phases and run with the others in some. Reads are set aside for the sake of the others, so medium
// ones run with them only where the others get more commands done that way. What long work loses is not asked here: how
// much time it has is the first question. The answer holds for B times as long as this question took, so trying the
// worse way costs one part in B of the time at most.
class TimeShare {
public:
    static constexpr uint32_t turns = rounds::width;
    static constexpr double most = rounds::width;

    // What one owner did, written by its thread alone.
    struct alignas(64) Owner {
        std::atomic<uint64_t> longs{0};    // commands that count as long and began here, set aside or not
        std::atomic<uint64_t> medium{0};   // those of them that are medium reads
        std::atomic<uint64_t> long_ns{0};  // time that long work had in turns of its own
        std::atomic<uint64_t> both_ns{0};  // time in which both kinds waited
        uint32_t phase = 0, had = 0;       // the phase that it saw last, and its turns in it
        // For gathers with both kinds: the end of the last turn, by a clock that stands still while the owner sleeps,
        // its pass, the medium reads until then, and all commands since then.
        uint64_t mark = 0, pass = 0, noted = 0, ran = 0;
        uint64_t waited = 0;               // the longest time that a medium read waited which began in this phase
    };
    struct Totals {
        uint64_t others = 0, long_ns = 0, both_ns = 0, medium = 0;
    };

    explicit TimeShare(uint32_t owners) : owners_(new Owner[owners]) {}
    Owner& owner(uint32_t tid) { return owners_[tid]; }
    const Owner& owner(uint32_t tid) const { return owners_[tid]; }

    // Read by every owner in each of its turns, written when a phase ends.
    std::atomic<float> part{1};
    std::atomic<bool> apart{true};  // medium reads are set aside. If not, they run with the others
    std::atomic<uint32_t> phase{1};
    // For INFO: the share that the search has reached, how many steps it took, and the answer about medium reads.
    std::atomic<float> found{1};
    std::atomic<uint64_t> steps{0};
    std::atomic<bool> answer{true};

    // A command that counts as long begins.
    static void began(Owner& mine, bool medium) {
        add(mine.longs, 1);
        if (medium) add(mine.medium, 1);
    }
    // A medium read that was set aside begins, after `ns`.
    void waited(Owner& mine, uint64_t ns) const {
        look(mine);
        mine.waited = std::max(mine.waited, ns);
    }
    // The others had `ns` since the last turn of long work. `busy`: now, by the clock of Owner::mark.
    void passed(Owner& mine, uint64_t busy, uint64_t ns, bool both) const {
        look(mine);
        if (both) add(mine.both_ns, std::min(ns, busy - std::min(busy, mine.mark)));
        mine.mark = busy;
    }
    // Long work had a turn of `ns`. True: the phase is over, and this owner ends it.
    bool served(Owner& mine, uint64_t ns, bool both) const {
        add(mine.long_ns, ns);
        mine.mark += ns;
        if (!both) return false;
        add(mine.both_ns, ns);
        return ++mine.had >= turns && mine.phase == phase.load(std::memory_order_relaxed);
    }
    // While medium reads run with the others, a gather that had some of them is a turn as well. First: `n` commands
    // ran in a gather. Were medium reads among those since the last such turn?
    static bool mixed(Owner& mine, uint32_t n) {
        mine.ran += n;
        return mine.medium.load(std::memory_order_relaxed) != mine.noted;
    }
    // If so, the turn. Both kinds waited all the time if the last one was in this pass or the one before.
    bool gathered(Owner& mine, uint64_t busy, uint64_t pass) const {
        const uint64_t medium = mine.medium.load(std::memory_order_relaxed);
        const bool both = std::exchange(mine.ran, 0) > medium - std::exchange(mine.noted, medium) &&
                          pass - std::exchange(mine.pass, pass) <= 1;
        const uint64_t ns = busy - std::min(busy, std::exchange(mine.mark, busy));
        look(mine);
        if (!both) return false;
        add(mine.both_ns, ns);
        return ++mine.had >= turns;
    }
    bool try_lock() { return !busy_.test_and_set(std::memory_order_acquire); }
    void unlock() { busy_.clear(std::memory_order_release); }

    // Ends the phase that runs. `all`: what the owners did so far. `waited`: Owner::waited of the one that ends it.
    void turn(uint64_t now, const Totals& all, uint64_t waited) {
        if (waited) wait_ = waited;
        const double ns = double(now - std::min(now, began_));
        if (2 * double(all.both_ns - start_.both_ns) < ns) {
            state_ = State::Resting;
            asking_ = false, place_ = 1;
            found.store(1, std::memory_order_relaxed);
            answer.store(true, std::memory_order_relaxed);
            return begin(now, all);
        }
        if (state_ == State::Resting) {
            ratio_ = 2, came_ = 0;
            return ask(now, all);
        }
        if (state_ == State::Settling) {
            if (now - std::min(now, changed_) >= wait_) state_ = State::Measuring;
            return begin(now, all);
        }
        // The counters of an owner are read one after the other, so a sum can fall a little.
        const auto rate = [&](uint64_t is, uint64_t was) { return std::max(0.0, double(int64_t(is - was))) / ns; };
        sides_[up()] = {rate(all.others, start_.others), rate(all.long_ns, start_.long_ns), rate(all.medium, start_.medium)};
        const bool before = up();
        bool moved = false;
        if (turn_ & 1) {
            weigh();
            if (asking_)
                moved = answered(now);
            else if ((moved = std::abs(score_) >= sure))
                step();
        }
        turn_ = (turn_ + 1) & 3;
        if (!asking_ && !turn_ && now >= until_) return ask(now, all);
        if (moved || up() != before) return change(now, all);
        begin(now, all);
    }

private:
    // One side has to be this much ahead in sum, as a logarithm. Two phases with the same share differ by a few
    // hundredths, and those cancel out before they get there. A pair counts for half of it at most.
    static constexpr double sure = 0.2;
    static constexpr double worth = 0.01;          // what doubling the part of the others has to bring
    static constexpr double near = 1.2, far = 4;   // how far apart the two shares are, as a ratio
    // So many pairs of phases for the question about medium reads. After that the two ways are alike: the others got
    // less than a twentieth more in one of them.
    static constexpr unsigned pairs = 4;
    enum class State : uint8_t { Resting, Settling, Measuring };
    struct Side {
        double others = 0, long_ns = 0, medium = 0;
    };
    static void add(std::atomic<uint64_t>& sum, uint64_t n) {
        sum.store(sum.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
    }
    void look(Owner& mine) const {
        const uint32_t current = phase.load(std::memory_order_relaxed);
        if (std::exchange(mine.phase, current) != current) mine.had = 0, mine.waited = 0;
    }
    // Higher, lower, lower, higher: what drifts meanwhile is felt by both alike.
    bool up() const { return turn_ == 0 || turn_ == 3; }
    double level(bool higher) const {
        return higher ? std::min(most, place_ * std::sqrt(ratio_)) : std::max(1.0, place_ / std::sqrt(ratio_));
    }
    void begin(uint64_t now, const Totals& all) {
        if (state_ == State::Resting) {
            part.store(1, std::memory_order_relaxed);
            apart.store(true, std::memory_order_relaxed);
        }
        began_ = now;
        start_ = all;
        phase.store(phase.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    void change(uint64_t now, const Totals& all) {
        state_ = State::Settling, changed_ = now;
        part.store(float(asking_ ? place_ : level(up())), std::memory_order_relaxed);
        apart.store(asking_ ? up() : answer.load(std::memory_order_relaxed), std::memory_order_relaxed);
        begin(now, all);
    }
    // Whether medium reads are set aside: higher is yes, lower is no, both with the share that the search has reached.
    void ask(uint64_t now, const Totals& all) {
        asking_ = true, asked_ = now, pair_ = 0;
        score_ = 0, turn_ = 0;
        change(now, all);
    }
    bool answered(uint64_t now) {
        const bool none = !sides_[0].medium && !sides_[1].medium;
        if (!none && std::abs(score_) < sure && ++pair_ < pairs) return false;
        const bool yes = none || score_ > -sure;
        // With another answer the search starts again.
        if (yes != answer.load(std::memory_order_relaxed)) {
            place_ = 1, ratio_ = 2, came_ = 0;
            found.store(1, std::memory_order_relaxed);
        }
        answer.store(yes, std::memory_order_relaxed);
        asking_ = false, score_ = 0;
        until_ = now + turns * (now - asked_);
        return true;
    }
    void weigh() {
        const Side &high = sides_[1], &low = sides_[0];
        const auto gain = [](double a, double b) { return a == b ? 0.0 : a <= 0 ? -1.0 : b <= 0 ? 1.0 : std::log(a / b); };
        double ahead;
        if (asking_) {
            ahead = gain(high.others, low.others);
        } else {
            // Medium reads that run with the others are others here. Without long work the share changes nothing.
            const bool apart = answer.load(std::memory_order_relaxed);
            const auto others = [&](const Side& side) { return side.others + (apart ? 0 : side.medium); };
            if (!high.long_ns && !low.long_ns) return;
            ahead = gain(others(high), others(low)) + gain(high.long_ns, low.long_ns) -
                    worth * std::log2(level(true) / level(false));
        }
        score_ += std::clamp(ahead, -sure / 2, sure / 2);
    }
    void step() {
        const int way = score_ > 0 ? 1 : -1;
        const double by = std::sqrt(ratio_), next = std::clamp(way > 0 ? place_ * by : place_ / by, 1.0, most);
        // It goes on in the same direction with longer steps, and turns back, or stops at an end, with shorter ones.
        if (way == came_ && next != place_)
            ratio_ = std::min(ratio_ * by, far);
        else if (came_)
            ratio_ = std::max(by, near);
        if (next != place_) steps.fetch_add(1, std::memory_order_relaxed);
        place_ = next, came_ = way, score_ = 0;
        found.store(float(place_), std::memory_order_relaxed);
    }

    std::unique_ptr<Owner[]> owners_;
    alignas(64) std::atomic_flag busy_{};
    State state_ = State::Resting;
    uint8_t turn_ = 0;
    int came_ = 0;
    double place_ = 1, ratio_ = 2, score_ = 0;
    bool asking_ = false;                          // the question about medium reads
    unsigned pair_ = 0;
    uint64_t asked_ = 0, until_ = 0;               // when it was asked, and how long the answer holds
    Side sides_[2]{};
    uint64_t began_ = 0, changed_ = 0, wait_ = 0;  // `wait_`: how long a medium read waited of late
    Totals start_;
};
}  // namespace tomo
