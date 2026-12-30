// Physical worker state. Nothing here follows a shard or a client to a different owner.
#pragma once
#include "genthread_pipeline.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <utility>

namespace tomo::rounds {

// The gather, and the two precisions that follow it: one part in so many is the most that a fixed cost
// may take of the work it serves, and so many observations make an average (docs/design/worker-scheduling.md).
constexpr uint32_t width = kTaskGather;
constexpr uint32_t share = kTaskGather;
constexpr uint32_t samples = kTaskGather;

// Saturating sum and product. The operation's own overflow flag tells; the product needs no
// division for the test (several of these run in every pass of a worker).
template<class T = uint64_t>
constexpr T add(T a, T b) {
    T sum{};
    return __builtin_add_overflow(a, b, &sum) ? std::numeric_limits<T>::max() : sum;
}
template<class T = uint64_t>
constexpr T multiply(T a, T b) {
    T product{};
    return __builtin_mul_overflow(a, b, &product) ? std::numeric_limits<T>::max() : product;
}

// The most that was seen of late: more at once, less when so many in a row as make an average were less.
struct Peak {
    uint64_t highest = 0, before = 0;
    uint32_t seen = 0;
    uint64_t most() const { return std::max(highest, before); }
    void learn(uint64_t value) {
        highest = std::max(highest, value);
        if (++seen < samples) return;
        seen = 0;
        before = std::exchange(highest, 0);
    }
};

// A cohort includes the whole closing unit. Incomplete cohorts survive every
// interruption. A single cheap observation can lower later visits in this sweep,
// but a rise requires a new sampled sweep, even with many completed cohorts.
struct Cost {
    using Wide = unsigned __int128;
    uint64_t tick = 0, current = 0, reference = 0;
    uint64_t alone = std::numeric_limits<uint64_t>::max();  // what a cheap command costs by itself
    uint64_t start = 0, minimum = 0, eligible = 0, cohorts = 0;
    uint32_t count = 0, until_refresh = width;
    Wide elapsed = 0, fresh_sum = 0;
    std::array<uint64_t, width> fresh{};
    uint32_t next = 0, filled = 0;

    void seed(uint64_t resolution, uint64_t aggregate) {
        if (!resolution) std::abort();
        tick = resolution;
        current = reference = std::max(tick, aggregate / width);
    }
    uint64_t threshold() const { return multiply<uint64_t>(width, std::min(current, reference)); }
    // A gather of cheap commands that nothing disturbs. Behind long reads the caches are cold and a cheap command
    // is dear, from 1 to 40 microseconds a gather beside BITCOUNTs of a megabyte. That is right for what counts
    // as long there. It is wrong for how soon the owner of long work looks whether somebody waits.
    uint64_t piece() const { return multiply<uint64_t>(width, std::min({current, reference, alone})); }
    // The private sample taken again at once: its lines are there now. An interrupted one counts twice at most.
    void again(uint64_t duration) { alone = std::min(std::max(tick, duration), add(alone, alone)); }
    void begin() { start = current; minimum = 0; }

    // True requests a separate private GET outside user service.
    bool complete(uint32_t n, uint64_t ns) {
        if (!n) return false;
        if (n > width) std::abort();
        eligible = add<uint64_t>(eligible, n);
        count += n;
        elapsed += ns;
        if (count < width) return false;
        const auto sample = std::max(tick, uint64_t(elapsed / count));
        count = 0;
        elapsed = 0;
        cohorts = add<uint64_t>(cohorts, 1);
        minimum = minimum ? std::min(minimum, sample) : sample;
        current = std::min(current, minimum);
        if (--until_refresh) return false;
        until_refresh = width;
        return true;
    }
    void refresh(uint64_t duration) {
        fresh_sum -= fresh[next];
        fresh[next] = std::max(tick, duration);
        fresh_sum += fresh[next];
        next = (next + 1) % width;
        filled = std::min(width, filled + 1);
        reference = uint64_t(fresh_sum / filled);
    }
    void finish() {
        if (minimum) current = std::max(tick, std::min(add(start, start), minimum));
    }
};

// One saved grant. Take the debit and advance the cursor BEFORE invoking the
// class, so nested work uses the same remaining grant and cannot restart at zero.
template<size_t Classes>
struct Actions {
    std::array<uint32_t, Classes> due{};
    uint32_t remaining = 0, cursor = 0;
    void begin(const std::array<uint32_t, Classes>& fronts, uint32_t previous) {
        due = fronts;
        uint32_t total = 0;
        for (auto n : due) total = add(total, n);
        remaining = std::min(total, std::max(width, previous));
    }
    // begin() with no front at all: nothing due and nothing granted, without taking the sum.
    void none() {
        due = {};
        remaining = 0;
    }
    template<class Runnable, class Step>
    bool one(Runnable runnable, Step step) {
        if (!remaining) return false;
        for (size_t i = 0; i < Classes; ++i) {
            const auto index = cursor;
            cursor = (cursor + 1) % Classes;
            if (!due[index] || !runnable(index)) continue;
            --due[index];
            --remaining;
            step(index);
            return true;
        }
        return false;
    }
    // Beside the unit just granted: this class's even part of the rest. For a class that pays a
    // fixed price per step, so that it pays it once.
    uint32_t share(size_t own) {
        uint32_t others = 0;
        for (size_t i = 0; i < Classes; ++i) others += i != own && due[i];
        const auto n = std::min(due[own], remaining / (others + 1));
        due[own] -= n;
        remaining -= n;
        return n;
    }
    // Reserve the whole share before entering a batch. Reentry must
    // neither see its tail nor borrow its allowance until settlement.
    uint32_t batch(size_t own) {
        const auto grant = 1 + share(own);
        due[own] = 0;
        return grant;
    }
    void refund(uint32_t grant, uint32_t used) {
        if (grant > used) remaining += grant - used;
    }
};

// Saved on the physical owner across a cut or nested pass. No shard
// pointer survives a control tail. The cursor names the next owed class.
struct Maintenance {
    enum Class : unsigned { Keyless, Blocking, Expire, Evict, Reclaim, Atomic, Destroy, Dirty, Classes };
    Actions<Classes> actions;
    uint64_t last_completed = 0, last_excluded = 0, spent = 0;
    uint32_t depth = 0, keyless_cursor = 0, eviction_cursor = 0;
    uint32_t prior = 0, limit = 0;
    bool capture = false;
    bool saved = false, flush_grace_turn = false;
    uint16_t destroy_cursor = 0;
    bool commits_due = false;     // this turn has yet to look after the commit watermark
    uint64_t commits_target = 0;  // which should have got here by now (look_after_commits)
    // Versions here after the last sweep. The next one owes those made since, whatever its grant:
    // one command can leave a version on every shard, so a grant counted in commands falls behind
    // under load, and every read then walks the backlog. The limit is what this turn's commands
    // can have made; it holds when a shard arrives with a backlog of its own.
    uint64_t versions_left = 0, versions_limit = 0;
    uint64_t versions_ask = 0;  // with that many, ask what memory is left (ExLoop::version_room)
    uint64_t left_ns = 0;  // when the last turn ended, on a clock that stands still in sleep
    // The memory budget (docs/design/memory-and-eviction.md), since this owner's last turn: the smallest write that
    // the whole server had no room for, the smallest shortfall that nothing else of this owner's
    // could cover, the data that its stores held then, and whether others have to hear of a debt.
    uint64_t full_write = UINT64_MAX, short_by = UINT64_MAX, full_data = 0;
    uint64_t memory_asks = 0;  // Server::memory_asks at the last look at the budget
    bool memory_wake = false;
    // This owner has told the sleeping ones that the server is full.
    bool full_told = false;
    bool slept = false;  // or was about to: others may have counted on what its stores left unused
};

// Per-producer ordinals belong to the consumer. No modulo-ring equality test
// decides whether an old prefix is still eligible. Rebase only between sweeps.
struct Visit {
    uint64_t head = 0, end = 0, charged = 0, allowance = 0;
    uint32_t length = 0;
    void capture(uint32_t depth) {
        if (head > UINT64_MAX - depth) head = 0;
        end = head + depth;
        length = depth;
        charged = allowance = 0;
    }
    void start(uint64_t cost) {
        if (!allowance) allowance = multiply<uint64_t>(cost, uint64_t(width) * length);
    }
    bool pending() const { return head < end; }
};

// A unit may span many lanes. Only its last contributing lane can have a
// continuing suffix. Distribute rounding residues in FIFO order, conserving ns.
struct Shares {
    struct Part { uint32_t lane, count; };
    std::array<Part, width> parts;
    uint32_t used = 0, total = 0;
    void append(uint32_t lane, uint32_t count) {
        parts[used++] = {lane, count};
        total += count;
    }
    template<class Visits>
    void charge(Visits& visits, uint64_t ns) const {
        if (!used) return;
        uint64_t left = ns;
        const auto give = [&](uint32_t i, uint64_t share) {
            auto& charge = visits[parts[i].lane].charged;
            charge = add(charge, share);
            left -= share;
        };
        // Only nonempty parts are appended. With one task from each contributor
        // every division is identical. The last still gets the whole remainder.
        if (used > 1) {
            if (used == total) {
                const auto each = ns / total;
                for (uint32_t i = 0; i + 1 < used; ++i) give(i, each);
            } else if (ns <= UINT32_MAX / width && total <= width) {
                // Each count is at most total. One test proves every product
                // fits before any division, including uneven contributions.
                const auto elapsed = static_cast<uint32_t>(ns);
                for (uint32_t i = 0; i + 1 < used; ++i)
                    give(i, elapsed * parts[i].count / total);
            } else {
                for (uint32_t i = 0; i + 1 < used; ++i)
                    give(i, uint64_t(Cost::Wide(ns) * parts[i].count / total));
            }
        }
        auto& last = visits[parts[used - 1].lane].charged;
        last = add(last, left);
    }
};
} // namespace tomo::rounds
