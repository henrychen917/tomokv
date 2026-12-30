// One physical owner's U3 history. No entry belongs to a shard or a client.
// A scheduling observation can never grant access to a key or bypass a barrier.
#pragma once
#include "round.h"
#include "../cmd/command.h"
#include "../base/accounting.h"
#include "../exec/op.h"
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <type_traits>
#include <random>

namespace tomo::cost {
inline constexpr unsigned B = rounds::width;
static_assert(std::has_single_bit(B));

// Both argc and Slice::n are uint32_t. Even their product fits in a uint64_t.
// The verb has a separate ordinal. Include every other argument, even options.
inline constexpr unsigned widths = std::numeric_limits<uint64_t>::digits + 1;
inline constexpr unsigned invalid = UINT32_MAX;
inline unsigned argument_width(const Op& op) {
    uint64_t bytes = 0;
    for (uint32_t i = 1; i < op.argc(); ++i) bytes += op.arg(i).n;
    return std::bit_width(bytes);
}
// The parser already knows argc and has just written the slices. Avoid a
// second walk for point shapes. The sum must widen before adding a value.
[[gnu::always_inline]] inline unsigned parsed_width(const Op& op) {
    if (op.argc() == 2) return std::bit_width(op.arg(1).n);
    if (op.argc() == 3) return std::bit_width(uint64_t(op.arg(1).n) + op.arg(2).n);
    return argument_width(op);
}
// A frame is shorter than 2^32 bytes, so six bits hold every length that arrives.
[[gnu::always_inline]] inline uint8_t stamped(unsigned width) {
    return static_cast<uint8_t>(std::min(width, 62u) + 1);
}
[[gnu::always_inline]] inline unsigned shape(const Op& op) {
    if (!op.spec || op.spec->id == kReservedCommandId) return invalid;
    return op.spec->id * widths + (op.cost_width ? op.cost_width-1 : argument_width(op));
}

inline bool mandatory(const CommandSpec& spec) {
    constexpr uint32_t barriers = CmdFlags::ScriptRoute | CmdFlags::Blocking |
        CmdFlags::Transaction | CmdFlags::AllShards | CmdFlags::CursorShard |
        CmdFlags::StreamRoute | CmdFlags::SubcmdRoute | CmdFlags::OrderedLocal |
        CmdFlags::DeferredLocal | CmdFlags::DebugSleep | CmdFlags::ConfigRoute |
        CmdFlags::Climon | CmdFlags::PubSub;
    return spec.flags & barriers;
}
// A transaction or a script takes any time. What its kind took so far tells how long it will take,
// as with every other command.
inline bool unit(const CommandSpec& spec) {
    return spec.flags & (CmdFlags::ScriptRoute | CmdFlags::Transaction);
}

// The length of an examination. When two services in B are dear on average, the probability that none of
// its blocks of B contains two of them is below 1/B^2.
inline constexpr unsigned recovery = [] {
    constexpr double q = 2.0 / B;
    double p = 1;
    for (unsigned i = 1; i < B; ++i) p *= 1-q;
    const double sparse = p * (1-q + B*q);
    unsigned observations = 0;
    for (double tail = 1; tail * B * B > 1; tail *= sparse) observations += B;
    return observations;
}();
static_assert(recovery <= UINT16_MAX && B <= UINT8_MAX);

enum class State : uint8_t { Cold, Ordinary, Protected };
struct History {
    uint32_t dear = 0;
    uint8_t seen = 0, run = 0, bin = 0;
    // Two dear services close together make a shape suspect. No more than that: an interrupt makes
    // any short command look dear, and that hits two of them often enough. So the next services are
    // all timed, wherever they run, and the shape is long if the dear ones among them take most of the
    // time, or as soon as the others cannot outweigh them any more. The longest of them does not count:
    // it may be one more interrupt. If the first B are all cheap and alike, the suspicion ends there. Not
    // so after a dear one: with one expensive member in thirty, which takes nearly all of the time of
    // its shape, a run of B cheap ones is the rule, not a proof. Nobody hears of a mere suspicion. If
    // it counted, commands that take 0.1 us would run one by one for milliseconds, several times a
    // second, and the connections of this worker would fall behind.
    // A long shape is examined in the same way for as long as it is one: its members run alone, between
    // clock readings that are taken anyway. An examination that does not confirm it makes it ordinary.
    // So a mistake lasts two examinations at most, and a shape with one expensive member in thirty stays
    // long while those come.
    // `check` and `state` are read together, once per plain command.
    uint16_t check = 0;  // services still to come
    State state = State::Cold;
    uint8_t zero = 0;
    // Of the last two dear services: the last, and the shorter one, as the bit length of the
    // number of thresholds they took (1: less than two, 2: less than four).
    uint8_t last = 0, span = 0;
    float surplus = 0;  // the time of the dear ones so far, less that of the others
    float longest = 0;  // of the dear ones
    bool open() const { return state == State::Cold || check; }
    // An ordinary shape that nobody examines. Everything else is timed or runs alone.
    bool plain() const {
        static_assert(offsetof(History, check) % 4 == 0 && offsetof(History, state) == offsetof(History, check) + 2);
        uint32_t both;
        std::memcpy(&both, &check, sizeof both);
        return both == uint32_t(State::Ordinary) << 16;
    }

    // Finished replies wait for a member of their batch as long as that costs less than a send of
    // their own. A send costs a worker about as much as 64 reads, which is two thresholds. Cut for
    // less, a batch comes back in as many pieces, for good.
    bool brief() const { return state == State::Ordinary || (state == State::Protected && span < 2); }

    // Completion order, using the threshold at the original first start.
    void observe(uint64_t ns, uint64_t threshold) {
        if (!threshold) std::abort();
        const bool high = ns >= threshold;
        dear <<= 1;
        const bool pair = high && dear;
        dear |= high;
        if (seen < B) ++seen;
        if (high) {
            run = 0;
            const auto size = uint8_t(std::bit_width(ns / threshold));
            span = std::min(size, std::exchange(last, size));
        } else {
            const auto next = uint8_t(rounds::Cost::Wide(ns) * B / threshold);
            if (next != bin) run = 0;
            bin = next;
            if (run < B) ++run;
        }
        if (check) {
            surplus += high ? float(ns) : -float(ns);
            if (high) longest = std::max(longest, float(ns));
            --check;
            const float others = surplus - longest;
            if (others > 0 && others >= float(check) * float(threshold)) {
                state = State::Protected;
                examine();
            } else if (!check || (state != State::Protected && run == B && !longest)) {
                state = State::Ordinary;
                check = 0;
                dear = 0;
            }
        } else if (pair) examine();
        else if (seen == B || (!dear && ns < threshold-ns)) state = State::Ordinary;
    }
    void examine() {
        check = recovery;
        surplus = longest = 0;
    }
};
static_assert(std::endian::native == std::endian::little && std::is_trivially_copyable_v<History>);

// Draw offsets independently of the workload and of all other workers. The
// distance between successive tickets is the unused suffix plus the next offset.
// No maintenance, idle, park or ownership transition resets this countdown.
class Sampler {
    std::mt19937_64 stream;
    unsigned countdown, suffix;
    [[gnu::noinline]] void draw() {
        const unsigned offset = stream() & (B-1);
        countdown = suffix + offset;
        suffix = B-1-offset;
    }
public:
    explicit Sampler(uint64_t seed) : stream(seed), suffix(0) { draw(); }
    Sampler() : Sampler([] {
        std::random_device random;
        return (uint64_t(random()) << 32) | random();
    }()) {}
    // Consume only an actually executed, uninterrupted prefix. The
    // selection itself must still pass through select() and draw().
    unsigned before_draw() const { return countdown; }
    bool consume_misses(unsigned n) {
        if (n > countdown) [[unlikely]] {
            tomokv_accounting::error("commands before a cost sample", countdown, n);
            countdown = 0;  // draw at the next command
            return false;
        }
        countdown -= n;
        return true;
    }
    [[gnu::always_inline]] bool select() {
        if (countdown) { --countdown; return false; }
        draw();
        return true;
    }
};

// A suspended selection moves into the existing continuation node. All fields
// are values. Done, retry, slot reuse and disconnect may invalidate the Op.
struct Ticket {
    uint64_t threshold = 0, generation = 0, elapsed = 0;
    unsigned cell = invalid, io = invalid;
    int32_t shard = -1;
    bool unit = false;  // a transaction or a script, which runs outside of the batches
    bool both = false;  // judged by both borders. `threshold` is the lower one then
    explicit operator bool() const { return cell != invalid; }
    void add(uint64_t ns) { elapsed = rounds::add(elapsed,ns); }
};

// These aggregates have implicit lifetime and an all-zero initial state.
// calloc can leave untouched pages backed by the allocator's zero pages.
// The full extent and every sample are still reserved at boot.
struct FreeCells {
    void operator()(void* p) const { std::free(p); }
};
template<class T> using Cells = std::unique_ptr<T[], FreeCells>;
template<class T> Cells<T> zero_cells(size_t n) {
    static_assert(std::is_aggregate_v<T> && std::is_trivially_copyable_v<T>);
    auto* p = static_cast<T*>(std::calloc(n, sizeof(T)));
    if (n && !p) throw std::bad_alloc();
    return Cells<T>(p);
}
static_assert(unsigned(State::Cold) == 0);

// With --reorder 1 a read whose work grows with its key counts as long from the time of four cheap commands. If it
// takes less than a gather, it is a medium one. Whether those are set aside or run with the others is decided for the
// whole server and changes while it runs (time_share.h), so they are judged by both borders all the time. Every other
// command counts as long from the time of a gather, as without reordering: when long reads empty the caches, a
// GET can take as long as four cheap commands, and is still a short one.
inline constexpr unsigned medium = B / 4;
inline bool grows(const CommandSpec& spec) {
    return spec.flags & (CmdFlags::YieldEligible | CmdFlags::Pausable);
}
struct Table {
    Cells<History> cells;
    Cells<History> gathers;            // by the time of a gather. Only with --reorder 1
    const History* judge = nullptr;    // the one of them that this owner goes by
    unsigned size = 0;
    void init(unsigned extent, bool both = false) {
        size = extent * widths;
        cells = zero_cells<History>(size);
        if (both) gathers = zero_cells<History>(size);
        apart(true);
    }
    // Medium reads are set aside (true), or run with the others.
    void apart(bool on) { judge = on || !gathers ? cells.get() : gathers.get(); }
    bool late(unsigned cell) const {
        return cell >= size || judge[cell].state != State::Ordinary;
    }
    bool brief(unsigned cell) const { return cell < size && judge[cell].brief(); }
    bool counts_as_long(unsigned cell) const { return cell < size && cells[cell].state == State::Protected; }
    bool longer_than_gather(unsigned cell) const {
        return cell < size && gathers && gathers[cell].state == State::Protected;
    }
    bool cold(unsigned cell) const { return cell < size && cells[cell].state == State::Cold; }
    bool open(unsigned cell) const { return cell < size && cells[cell].open(); }
    // Neither long nor under examination: it can run in a prefix that takes no clock.
    bool plain(unsigned cell) const { return cell < size && cells[cell].plain(); }
    // A medium read that runs with the others for now. It is counted, but only the draw takes its time.
    bool along(unsigned cell) const {
        return cell < size && judge != cells.get() && cells[cell].state == State::Protected && gathers[cell].plain();
    }
    bool complete(const Ticket& ticket, uint64_t generation) {
        if (ticket.cell >= size || ticket.cell / widths == kReservedCommandId ||
            generation != ticket.generation || !ticket.threshold)
            return false;
        cells[ticket.cell].observe(ticket.elapsed,ticket.threshold);
        if (gathers)
            gathers[ticket.cell].observe(ticket.elapsed,
                                         rounds::multiply<uint64_t>(ticket.threshold,ticket.both ? medium : 1));
        return true;
    }
};
} // namespace tomo::cost
