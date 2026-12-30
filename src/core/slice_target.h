// Worker-local service estimates. Only complete, unconstrained observations
// change the next target. A short tail cannot poison the next command.
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <ctime>
#include <cstdlib>
#include "round.h"

namespace tomo::slices {
using Wide = unsigned __int128;
struct Target {
    uint32_t units = 1, previous = 0;
    uint64_t ns = 0;
    // The best rate so far, `best_ns` for `best_units`: what the work takes when nothing interrupts it.
    uint32_t best_units = 0;
    uint64_t best_ns = 0;
    // Without a grant a slice is one threshold of work, so that the owner looks up again soon. A
    // grant is time that belongs to this slice whatever else waits (what is left of the guaranteed
    // service of paused work): the slice is as much as fits into it at the rate last seen, less
    // than a threshold or many of them. Always at least one unit. As long as no rate was seen, as many
    // as count as short: fewer would never tell a rate (observe), and it would stay at those few.
    uint32_t issue(uint64_t left, uint64_t grant = UINT64_MAX) const {
        auto amount = std::min<uint64_t>(left, units);
        if (grant != UINT64_MAX) {
            Wide fit = previous ? Wide(grant) * previous / ns : units;
            amount = std::min<Wide>(std::min<uint64_t>(left, UINT32_MAX), std::max<Wide>(fit,1));
        }
        return uint32_t(amount);
    }
    // A slice with all its units tells the rate, or one that took as long as a piece, or had as many units as
    // fit into a piece at the rate so far. A shorter one is a tail or was cut: it does not. (Were all with fewer
    // units left out, a target that is above every command could never come down, however long they take.)
    // A turn begins with a piece at least (LongYieldAccount), so its first slice tells unless the command ends:
    // a rate that is too low, from a slice that was disturbed, does not outlast the next turn. By their units
    // alone the slices that it gives would be too short to be believed, for ever.
    void observe(uint64_t actual, uint64_t elapsed, uint64_t tick, uint64_t threshold, uint64_t piece = 0) {
        if (!threshold || !actual) return;
        const bool filled = piece && previous && Wide(actual + 1) * ns > Wide(piece) * previous;
        if (actual < units && !filled && (!piece || elapsed < piece)) return;
        ns = std::max(tick,elapsed);
        previous = uint32_t(std::min<uint64_t>(actual, UINT32_MAX));
        // Down at once, up by doubling. A target that is too large costs everybody who waits, one
        // that is too small costs a few short slices: so one slice that took too long is enough to
        // believe it, also when it was only interrupted, and the way back takes log2 slices.
        const auto scaled = Wide(previous) * threshold / ns;
        // As many units as it has just seen are no guess, more than twice as many as before are one.
        units = std::clamp<Wide>(scaled, 1, std::max<uint64_t>(previous, std::min<uint64_t>(UINT32_MAX, uint64_t(units)*2)));
        if (!best_units || Wide(ns) * best_units < Wide(best_ns) * previous) best_ns = ns, best_units = previous;
    }
};
// The time of a row that is copied or hashed depends on its size, and a worker serves rows of 16 bytes
// and of a megabyte. Such a kind learns one target per size, in steps of a factor of four, as the cost
// table keeps one class per size of the arguments: what small rows taught is never applied to large ones.
inline constexpr unsigned kSizes = 16;  // two bits of a 32-bit length each: every length has its class
enum Kind { Bits,      // vectors that BITCOUNT counts
            BitSearch, // lines that BITPOS looks at
            Scan, ScanReply,
            Keys, Census, Hscan, Sscan, Zscan, ExecTouch, ExecInstall, ExecErase,
            ListScan,  // elements that LPOS looks at
            Merge,     // rows moved by a merge of numbers, or passed over
            Collate,   // the same with texts compared by the rules of a language
            LcsCell,
            GeoPoint,  // members whose distance is computed
            Pages,     // pages given back to the system
            // From here on per size, always through sized(): rows of a reply, ...
            Hash, List = Hash + kSizes, Set = List + kSizes, ZRange = Set + kSizes,
            StreamRow = ZRange + kSizes,
            Pick = StreamRow + kSizes,   // ... drawn one by one from anywhere, ...
            ReplyRow = Pick + kSizes,    // ... or already private,
            Gather = ReplyRow + kSizes,  // ... rows copied out of a pinned object, ...
            Dump = Gather + kSizes,      // ... the same with a checksum, ...
            Probe = Dump + kSizes,       // ... rows looked up in a table
            Kinds = Probe + kSizes };
// Bytes without rows are worked on by the cache line, like rows of that size.
inline constexpr uint64_t kLine = 64;
inline uint64_t lines(uint64_t bytes) { return (bytes + kLine - 1) / kLine; }
// The class of `rows` rows that have `bytes` bytes together. Two logarithms, no division: every small
// read asks this.
inline Kind sized(Kind base, uint64_t bytes, uint64_t rows) {
    const int log = std::bit_width(bytes) - std::bit_width(rows);
    return Kind(base + std::min<unsigned>(unsigned(std::max(log, 0)) / 2, kSizes - 1));
}
// Whether a read is long is judged before it begins. A worker that has done nothing of its kind yet takes every
// unit for a cheap command, and of larger rows every line. They cost less than that, so B of them are short on
// any machine, and a small collection is read at once by a worker that has just started, too. What is longer
// goes on in slices and is measured. No read is judged by the kinds from Scan on: those begin with one unit.
constexpr std::array<Target,Kinds> unmeasured() {
    std::array<Target,Kinds> all{};
    for (unsigned kind = 0; kind < Kinds; ++kind) {
        if (kind >= Scan && kind < ListScan) continue;
        // Rows of 4^size to 4^(size+1) bytes, taken for the middle: ten fields of 100 bytes are short.
        const unsigned size = kind < Hash ? 0 : (kind - Hash) % kSizes;
        const uint64_t row = std::max(uint64_t{2} << 2 * size, kLine) / kLine;
        all[kind].units = uint32_t(std::max<uint64_t>(rounds::width / row, 1));
    }
    return all;
}
inline constinit thread_local std::array<Target,Kinds> targets = unmeasured();
// Is it worth while to set a read aside that is longer than a gather of cheap commands? That costs about one pass
// of the owner, and everybody behind the read waits as much longer. It saves the ordinary commands behind it the
// time of the read. With k of them for one such read it pays when k * read > (k + 1) * pass. So where all
// commands are alike they are answered as they come, whatever the cheapest one would cost here, and where many
// are short those go first. A read of B passes is set aside in any case: its price is one part in B then.
struct Aside {
    // So many reads tell k: the count of the ordinary commands is behind by up to a gather.
    static constexpr uint32_t kWindow = rounds::width * rounds::samples;
    uint64_t pass = 0;             // the time of a pass that finds nothing; 0: not known yet
    uint64_t ordinary = 0;         // so many commands of this owner ran as they came, ...
    uint64_t mark = 0;             // ... at the beginning of the window, ...
    uint32_t reads = 0, whole = 0; // ... and in it so many longer reads were judged, and answered as they came
    uint64_t others = UINT32_MAX;  // the ordinary commands beside a window of longer reads: the last one tells
    bool pays(const Target& target, uint64_t count) {
        if (++reads == kWindow) {
            const uint64_t ran = ordinary - mark;
            others = std::min<uint64_t>(ran - std::min<uint64_t>(ran, whole), UINT32_MAX);
            mark = ordinary;
            reads = whole = 0;
        }
        if (!pass || !target.previous) return true;  // the first ones are measured
        const Wide read = Wide(count) * target.ns, cost = Wide(pass) * target.previous;  // in the same unit
        if (read >= cost * rounds::share || read * others > cost * (others + kWindow)) return true;
        ++whole;
        return false;
    }
};
inline constinit thread_local Aside aside{};
// `threshold`: what is longer counts as long. `piece`: how soon the owner of long work looks up.
inline constinit thread_local uint64_t threshold = 0, piece = 0, tick = 1, grant = UINT64_MAX;
struct Grant {
    uint64_t saved = grant;
    explicit Grant(uint64_t remaining) { grant = remaining; }
    ~Grant() { grant = saved; }
};
// To break a slice off and to begin the next one costs two reads of the clock, which wait for every load
// before them, the books, and the stream of lines from memory, which has to start again: together a tenth of
// a short slice and more. That is for others, so that they get their turn. While nobody else waits, the owner
// only has to see whether somebody comes, and that is a few loads of lines that it has. So such a slice goes
// on, piece by piece, and looks after each, until somebody has come or the service is over. Who comes waits
// as long as for a slice that ends there.
struct Stretch {
    bool (*ready)(void*) = nullptr;
    void* context = nullptr;
    uint64_t more = 0;  // pieces that may follow
    bool go_on() {
        if (!more) return false;
        --more;
        return !ready(context);
    }
};
inline constinit thread_local Stretch stretch{};  // of the slice that runs; none outside a quiet service
inline uint64_t clock_ns() {
    timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC,&ts)) std::abort();
    return uint64_t(ts.tv_sec)*1'000'000'000 + ts.tv_nsec;
}
struct Measurement {
    Kind kind = Kinds;
    uint64_t actual = 0;
    void finish(uint64_t start, uint64_t end) const {
        if (kind != Kinds && end >= start) targets[kind].observe(actual,end-start,tick,threshold,piece);
    }
};
// The strict keyspace scan and the random-key search still bound a turn by a page.
// Collection cursors use LongWork and never take their page boundary from a service estimate.
struct Pace {
    static constexpr uint32_t kPage = 64;
    Kind kind;
    uint32_t slices = 0;
    uint64_t since = clock_ns();
    explicit Pace(Kind k) : kind(k) {}
    uint64_t slice(uint64_t left) const { return threshold ? targets[kind].issue(left) : left; }
    // `done` units are over. False: the page is full.
    bool more(uint64_t done) {
        const auto now = clock_ns();
        Measurement{kind, done}.finish(since, now);
        since = now;
        return !threshold || ++slices < kPage;
    }
};
} // namespace tomo::slices
