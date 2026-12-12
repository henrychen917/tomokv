// Isolated R7 service learner. Command-path writes belong to one physical owner;
// the one-second mailbox and scalar table are the only cross-thread publications.
#pragma once
#include <array>
#include <atomic>
#include <algorithm>
#include <memory>
#include <string>
#include <limits>
#include "../cmd/command.h"
#include "../exec/op.h"

namespace tomo::r7 {
inline constexpr unsigned kLearnCommands = 512, kLearnShapes = 8;
inline constexpr unsigned kLearnCells = kLearnCommands * kLearnShapes;
#ifdef TOMO_REORDER_LEARN_TEST
inline unsigned learn_test_control = 0;
inline unsigned learn_shape_calls = 0;
#endif
inline constexpr uint32_t kLearnValid = 4, kLearnUncertain = 8;
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(std::atomic<uint64_t>::is_always_lock_free);

enum class LearnShape : uint8_t { Point, Keys, Pairs, Range, Bytes, ReverseRange };
struct LearnDescriptor {
    const char* name = nullptr;
    LearnShape shape = LearnShape::Point;
    uint8_t length = 0;
    bool holdable = false, ordinary = false;
};
inline LearnDescriptor learn_descriptor(const CommandSpec& spec) {
    LearnDescriptor d{spec.name, LearnShape::Point, spec.length_class()};
    d.holdable = (spec.flags & CmdFlags::Readonly) &&
        !(spec.flags & (CmdFlags::Write | CmdFlags::SnapshotWrite));
    constexpr uint32_t special = CmdFlags::Admin | CmdFlags::ConnLocal | CmdFlags::AllShards |
        CmdFlags::RandomShard | CmdFlags::CursorShard | CmdFlags::ConfigRoute | CmdFlags::ScriptRoute |
        CmdFlags::PubSub | CmdFlags::Blocking | CmdFlags::Transaction | CmdFlags::StreamRoute |
        CmdFlags::SubcmdRoute | CmdFlags::FlipAsync;
    d.ordinary = !(spec.flags & special);
    const std::string name(spec.name); // cold only, never extraction
    if (name == "MGET" || name == "DEL" || name == "UNLINK") d.shape = LearnShape::Keys;
    else if (name == "MSET" || name == "MSETNX") d.shape = LearnShape::Pairs;
    else if (name == "LRANGE" || name == "ZRANGE") d.shape = LearnShape::Range;
    else if (name == "ZREVRANGE") d.shape = LearnShape::ReverseRange;
    else if (name == "GETRANGE" || name == "SUBSTR") d.shape = LearnShape::Bytes;
    return d;
}
inline unsigned learn_bucket(uint64_t size) {
    if (!size) return 7;
    unsigned bucket = 0;
    for (uint64_t bound = 1; size > bound && bucket < 6; bound *= 2) ++bucket;
    return bucket;
}
inline bool learn_nonnegative(Slice arg, uint64_t& out) {
    if (!arg.n || arg.n > 19) return false;
    out = 0;
    for (uint32_t i = 0; i < arg.n; ++i) {
        const unsigned digit = unsigned(arg.p[i] - '0');
        if (digit > 9 || out > (uint64_t(INT64_MAX) - digit) / 10) return false;
        out = out * 10 + digit;
    }
    return true;
}
inline unsigned learn_shape(const LearnDescriptor& d, const Op& op) {
#ifdef TOMO_REORDER_LEARN_TEST
    ++learn_shape_calls;
#endif
    switch (d.shape) {
    case LearnShape::Point: return 0; // SET payload is constructed by IO
    case LearnShape::Keys: return learn_bucket(op.argc() > 1 ? op.argc() - 1 : 0);
    case LearnShape::Pairs:
        return op.argc() > 1 && (op.argc() & 1) ? learn_bucket((op.argc() - 1) / 2) : 7;
    default: break;
    }
    if (op.argc() != 4) return 7; // options, negative and invalid bounds are unknown
    uint64_t first, last;
    if (!learn_nonnegative(op.arg(2), first) || !learn_nonnegative(op.arg(3), last) ||
        first > last) return 7;
    const uint64_t width = last - first + 1;
    return learn_bucket(d.shape == LearnShape::Bytes ? (width + 63) / 64 : width);
}
inline constexpr unsigned kLearnBins = 12, kLearnMinSamples = 24;
// Mixed pipelines, floors 1/8/16 us: 2.6 us BITCOUNT rate -18.6/-3.0/-1.8%;
// 10 us LRANGE GET p99 -20/-21/-10%; 23 us BITPOS -37/-36/-34%: use 8 us.
// Static-Long still holds until the table has an opinion (the first second).
inline constexpr uint64_t kLearnFloorNs = 8000;
inline unsigned learn_time_bucket(uint64_t ns) {
    unsigned b = 0;
    while (b + 1 < kLearnBins && ns >= (128ull << b)) ++b;
    return b;
}
inline uint64_t learn_bucket_upper(unsigned b) { return 128ull << b; }
struct LearnAccum {
    std::array<uint32_t, kLearnBins> bins{};
    uint64_t sampled_second = 0;
    void observe(uint64_t ns) {
        auto& n = bins[learn_time_bucket(ns)];
        if (n != UINT32_MAX) ++n;
    }
};
struct LearnSnapshot { LearnAccum value{}; unsigned cell = 0; };
// Single-slot SPSC mailbox: payload is plain and accessed exclusively between
// the release/acquire ready handshakes. Overflow retains cells for the next beat.
inline constexpr unsigned kLearnTouched = 128;
struct alignas(64) LearnWorker {
    std::array<LearnAccum, kLearnCells> cells{};
    std::array<bool, kLearnCells> touched{};
    std::array<unsigned, kLearnCells> pending{};
    unsigned pending_size = 0, mailbox_size = 0;
    std::array<LearnSnapshot, kLearnTouched> mailbox{};
    std::atomic<bool> ready{false};
    uint64_t last_beat = 0, countdown = 0, phase = 0;
    uint64_t samples = 0, discarded = 0, overridden = 0, missed = 0, touches = 0, overflows = 0;
    std::atomic<uint64_t> published_samples{0}, published_discarded{0},
        published_overridden{0}, published_missed{0}, published_overflows{0};
    bool select() {
#ifdef TOMO_REORDER_LEARN_TEST
        if (learn_test_control == 2) ++touches;
#endif
        if (countdown) { --countdown; return false; }
        countdown = 255 + ((++phase) & 15); return true;
    }
    void observe(unsigned cell, uint64_t ns) {
        ++touches;
        if (!touched[cell]) { touched[cell] = true; pending[pending_size++] = cell; }
        cells[cell].observe(ns); cells[cell].sampled_second = last_beat;
    }
    void publish(uint64_t seconds) {
        if (seconds == last_beat) return;
        last_beat = seconds;
        if (ready.load(std::memory_order_acquire)) { ++missed; return; }
        mailbox_size = std::min(pending_size, kLearnTouched);
        if (pending_size > kLearnTouched) ++overflows;
        for (unsigned j = 0; j < mailbox_size; ++j) {
            unsigned i = pending[j]; mailbox[j] = {cells[i], i};
            cells[i] = {}; touched[i] = false;
        }
        pending_size -= mailbox_size;
        for (unsigned j = 0; j < pending_size; ++j) pending[j] = pending[j + mailbox_size];
        published_samples.store(samples, std::memory_order_relaxed);
        published_discarded.store(discarded, std::memory_order_relaxed);
        published_overridden.store(overridden, std::memory_order_relaxed);
        published_missed.store(missed, std::memory_order_relaxed);
        published_overflows.store(overflows, std::memory_order_relaxed);
        ready.store(true, std::memory_order_release);
    }
};
// Captures all metadata before execute may publish Done. Fake-clock units use
// precisely this sample path; no Op/Client pointer is retained by the ticket.
struct LearnTicket {
    LearnWorker* worker = nullptr;
    unsigned cell = 0;
    bool selected = false, overridden = false;
    uint64_t started = 0;
    template <class Clock> void start(LearnWorker& w, unsigned c, Clock clock) {
        worker = &w; cell = c; selected = true;
        if (selected) started = clock();
    }
    template <class Clock> void finish(bool accepted, Clock clock) {
        if (!selected) return;
        const uint64_t elapsed = clock() - started;
        if (accepted) { worker->observe(cell, elapsed); ++worker->samples; }
        else ++worker->discarded;
        selected = false;
    }
};

// Both the production learning specialization and the fake-clock task stream
// use this boundary. Learning is always part of the armed runtime.
template <class Execute, class Clock>
bool learn_invoke(LearnTicket ticket, Execute execute, Clock clock) {
    if (ticket.worker && ticket.worker->select()) ticket.start(*ticket.worker, ticket.cell, clock);
    const bool okay = execute();
    ticket.finish(okay, clock);
    if (okay && ticket.worker && ticket.overridden) ++ticket.worker->overridden;
    return okay;
}

static_assert(sizeof(LearnWorker) <= 256 * 1024);

struct LearnFold {
    std::array<uint32_t, kLearnBins> bins{};
    uint64_t samples = 0, last_seen = 0;
};
struct LearnReadout {
    std::atomic<uint64_t> samples{0}, share{0}, median{0};
};
class ReorderLearn {
public:
    std::array<LearnDescriptor, kLearnCommands> descriptors{};
    std::array<std::atomic<uint32_t>, kLearnCells> table{};
    // 0 special/unregistered, 1 short for all shapes, 2 long for all, 3 shapes differ.
    // Static fallback and holdability are resolved on cold publication.
    std::array<std::atomic<uint8_t>, kLearnCommands> rank_by_command{};
    std::array<LearnReadout, kLearnCells> readout{};
    std::array<LearnFold, kLearnCells> history{};
    std::unique_ptr<LearnWorker[]> workers;
    const unsigned nworkers;
    uint64_t fold_second = 0;
    std::atomic<uint64_t> publications{0}, changes{0}, value_demotions{0};
    std::atomic<uint64_t> reference{128}, threshold{8192}, longs{0}, shorts{0}, undecided{kLearnCells};
    explicit ReorderLearn(unsigned n) : workers(new LearnWorker[n]), nworkers(n) {}
    void register_command(const CommandSpec& spec) {
        if (spec.id < kLearnCommands) {
            auto& d = descriptors[spec.id];
            d = learn_descriptor(spec);
            rank_by_command[spec.id].store(!d.ordinary ? 0 :
                d.holdable && d.length == 2 ? 2 : 1, std::memory_order_relaxed);
        }
    }
    unsigned cell(const Op& op) const {
        if (!op.spec || op.spec->id >= kLearnCommands) return kLearnCells;
        return op.spec->id * kLearnShapes + learn_shape(descriptors[op.spec->id], op);
    }
    uint8_t rank(unsigned cell, uint8_t fallback) const {
        if (cell >= kLearnCells) return fallback;
        const auto word = table[cell].load(std::memory_order_relaxed);
        return word & kLearnValid ? word & 3 : fallback;
    }
    uint8_t parser_rank(const Op& op) const {
        if (op.spec->id >= kLearnCommands) return op.spec->length_class();
        const auto byte = rank_by_command[op.spec->id].load(std::memory_order_relaxed);
        return byte == 0 ? op.spec->length_class() : byte == 1 ? 0 : byte == 2 ? 2 : rank(cell(op), op.spec->length_class());
    }
    static uint64_t total(const LearnAccum& a) {
        uint64_t n = 0; for (auto v : a.bins) n += v; return n;
    }
    static unsigned median(const std::array<uint64_t, kLearnBins>& bins) {
        uint64_t n = 0; for (auto v : bins) n += v;
        uint64_t seen = 0;
        for (unsigned b = 0; b < kLearnBins; ++b) { seen += bins[b]; if (seen >= (n+1)/2) return b; }
        return 0;
    }
    void fold(uint64_t second) {
        if (second == fold_second) return;
        const uint64_t elapsed = fold_second ? second - fold_second : 1;
        fold_second = second;
        // Half-life eight beats. Keep integer evidence between decay boundaries.
        if (second / 8 != (second - elapsed) / 8)
            for (auto& h : history) for (auto& n : h.bins) n >>= std::min<uint64_t>(31, (elapsed+7)/8);
        for (unsigned w = 0; w < nworkers; ++w) {
            auto& worker = workers[w];
            if (!worker.ready.load(std::memory_order_acquire)) continue;
            for (unsigned j = 0; j < worker.mailbox_size; ++j) {
                const auto& s = worker.mailbox[j]; auto& h = history[s.cell];
                if (total(s.value)) h.last_seen = std::max(h.last_seen, s.value.sampled_second);
                for (unsigned b = 0; b < kLearnBins; ++b)
                    h.bins[b] = std::min<uint64_t>(UINT32_MAX, uint64_t(h.bins[b]) + s.value.bins[b]);
            }
            worker.ready.store(false, std::memory_order_release);
        }
        std::array<uint64_t, kLearnBins> points{};
        for (unsigned i = 0; i < kLearnCells; ++i) {
            auto& h = history[i];
            if (second > h.last_seen + 30) h = {};
            h.samples = 0; for (auto n : h.bins) h.samples += n;
            if (descriptors[i / 8].length == 0)
                for (unsigned b = 0; b < kLearnBins; ++b) points[b] += h.bins[b];
        }
        const uint64_t ref = learn_bucket_upper(median(points));
        const uint64_t raw = std::max(8 * ref,
#ifdef TOMO_REORDER_LEARN_TEST
            learn_test_control == 3 ? uint64_t(1000) :
#endif
            kLearnFloorNs
        );
        unsigned cut = 0; while (cut + 1 < kLearnBins && learn_bucket_upper(cut) < raw) ++cut;
        uint64_t t = learn_bucket_upper(cut);
        while (t < raw) t *= 2;
        reference.store(ref); threshold.store(t);
        uint64_t nl = 0, ns = 0, nu = 0;
        for (unsigned i = 0; i < kLearnCells; ++i) {
            auto& h = history[i]; const auto old = table[i].load(std::memory_order_relaxed);
            uint64_t tail = 0; std::array<uint64_t, kLearnBins> bins{};
            for (unsigned b = 0; b < kLearnBins; ++b) {
                bins[b] = h.bins[b];
                if (b > cut) tail += h.bins[b];
            }
            uint32_t word = old;
            if (h.samples < kLearnMinSamples || cut == kLearnBins - 1) word = 0;
            else if (tail * 4 >= h.samples) word = kLearnValid | 2;
            else if (tail * 16 <= h.samples) word = kLearnValid;
#ifdef TOMO_REORDER_LEARN_TEST
            if (learn_test_control == 1 && h.samples >= kLearnMinSamples) {
                uint64_t sum = 0; for (unsigned b = 0; b < kLearnBins; ++b) sum += bins[b] * learn_bucket_upper(b);
                word = kLearnValid | (sum / h.samples >= t ? 2 : 0);
            }
#endif
#ifdef TOMO_REORDER_LEARN_NO_FOLD
            word = 0;
#endif
            if (word != old) {
                ++changes;
                if (descriptors[i/8].length == 2 && (old & kLearnValid) && !(old & 3) && (word & 3) == 2) ++value_demotions;
                table[i].store(word, std::memory_order_relaxed);
            }
            if (!(word & kLearnValid)) ++nu; else if (word & 3) ++nl; else ++ns;
            readout[i].samples.store(h.samples);
            readout[i].share.store(h.samples ? tail * 1000000 / h.samples : 0);
            readout[i].median.store(median(bins));
        }
        for (unsigned c = 0; c < kLearnCommands; ++c) {
            const auto& d = descriptors[c];
            const unsigned fallback = d.length == 2 ? 2 : 1;
            unsigned byte = 0;
            for (unsigned shape = 0; shape < kLearnShapes; ++shape) {
                const auto word = table[c*8+shape].load(std::memory_order_relaxed);
                const unsigned current = word & kLearnValid ? ((word & 3) == 2 ? 2 : 1) : fallback;
                if (!shape) byte = current; else if (byte != current) { byte = 3; break; }
            }
            // Shape-independent commands have only cell zero.
            if (descriptors[c].shape == LearnShape::Point) {
                const auto word = table[c*8].load(std::memory_order_relaxed);
                byte = word & kLearnValid ? ((word & 3) == 2 ? 2 : 1) : fallback;
            }
            if (!d.ordinary) byte = 0;
            else if (!d.holdable) byte = 1;
            rank_by_command[c].store(byte, std::memory_order_relaxed);
        }
        longs.store(nl); shorts.store(ns); undecided.store(nu); ++publications;
    }
    std::string debug(bool cells) const {
        std::string out;
        if (cells) {
            for (unsigned i = 0; i < kLearnCells; ++i) {
                const auto word = table[i].load(std::memory_order_relaxed); const auto& d = descriptors[i/8];
                if (!(word & kLearnValid) || !d.name) continue;
                out += std::string(d.name) + " " + std::to_string(i%8) + " " + std::to_string(d.length) + " " +
                    std::to_string(word&3) + " " + std::to_string(readout[i].samples.load()) + " " +
                    std::to_string(readout[i].share.load()) + " " + std::to_string(readout[i].median.load()) + "\n";
            }
        } else {
            uint64_t samples=0, discarded=0, missed=0, overflow=0;
            for (unsigned w=0; w<nworkers; ++w) {
                samples += workers[w].published_samples.load(); discarded += workers[w].published_discarded.load();
                missed += workers[w].published_missed.load(); overflow += workers[w].published_overflows.load();
            }
            out = "samples " + std::to_string(samples) + " discarded " + std::to_string(discarded) +
                " missed_beats " + std::to_string(missed) + " touched_overflows " + std::to_string(overflow) +
                " publications " + std::to_string(publications.load()) + " rank_changes " + std::to_string(changes.load()) +
                " value_demotions " + std::to_string(value_demotions.load()) + " T " + std::to_string(threshold.load()) +
                " reference " + std::to_string(reference.load()) + " Long " + std::to_string(longs.load()) +
                " Short " + std::to_string(shorts.load()) + " undecided " + std::to_string(undecided.load()) + "\n";
        }
        return out;
    }
};
} // namespace tomo::r7
