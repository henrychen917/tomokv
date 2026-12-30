// Owner-private costs for both FIFO and reorder. IO consumes advisory hints
// only. The owner never waits for delivery and never consults an IO prediction.
#pragma once
#include "cost_table.h"
#include "../base/lazy_mapping.h"
#include <algorithm>
#include <atomic>
#include <string>

namespace tomo::cost {
// One last-value mailbox per owner -> IO pair. A lost revocation invalidates
// everything known of that owner. A missing prediction stays late until the IO learns it.
// Only a selected completion posts. The receiving worker drains ready bits at
// a pass boundary, never reading another worker's history to classify a frame.
//
// What is known lies by shape: one row of a few words per shape, one bit per owner in it. A worker
// meets a handful of shapes and every owner, so it touches a handful of rows, and commands to all
// owners look into the same line. By owner it was a row of 2 KB each, twice, for every pair of
// workers: 65 MB on 128 of them, cleared at boot and again by every worker after each shard move.
class Hints {
    using Word = std::atomic<uint64_t>;
    // Every ordinary shape is brief. So a lost message that was not ordinary, and marks the next
    // one as dropped, covers both predictions.
    static constexpr uint64_t ordinary = 1ull << 15, dropped = ordinary << 1, brief_flag = dropped << 1;
    static constexpr unsigned shift = std::bit_width(brief_flag);
    static constexpr uint64_t last_generation = UINT64_MAX >> shift;
    static_assert(256*widths < ordinary); // registry ids are limited to one byte
    unsigned cells = 0, owners = 0, words = 0;
    std::unique_ptr<Word[]> inbox, ready;
    // Per shape `words` words for ordinary and as many for brief, and behind them the list of the shapes
    // whose row was ever written. A page takes memory with the first shape on it.
    LazyArray<std::byte> store;
    uint64_t* rows = nullptr;
    uint16_t* used = nullptr;
    unsigned nused = 0;
    uint64_t generation = 0;

    uint64_t* row(unsigned cell) const { return rows + size_t(cell)*2*words; }
    // A row with a bit is on the list. One without is new, or every owner has taken its bit back.
    void list(unsigned cell) {
        const auto* bits = row(cell);
        if (std::any_of(bits,bits+2*words,[](uint64_t w) { return w; }) ||
            std::find(used,used+nused,cell) != used+nused) return;
        used[nused++] = uint16_t(cell);
    }

public:
    void init(unsigned n, unsigned extent) {
        owners = n;
        cells = extent;
        words = (n+63)/64;
        inbox = std::make_unique<Word[]>(n);
        ready = std::make_unique<Word[]>(words);
        const size_t bits = size_t(extent)*2*words*sizeof(uint64_t);
        store = make_lazy_array<std::byte>(bits + extent*sizeof(uint16_t));
        rows = reinterpret_cast<uint64_t*>(store.get());
        used = reinterpret_cast<uint16_t*>(store.get()+bits);
    }
    void publish(unsigned owner, unsigned cell, uint64_t epoch, bool is_short,
                 bool is_brief = false) {
        if (owner >= owners || cell >= ordinary || cell >= cells || epoch > last_generation) return;
        // Losing a positive observation can only withhold permission to mark
        // that one shape ordinary. It cannot revoke any cached bit. Propagate
        // a lost negative through *every* overwrite until the IO clears it.
        // Only this owner produces here. A concurrent exchange to zero can
        // cause an extra invalidation, never a missed one.
        uint64_t message = (epoch << shift) | cell | (is_short ? ordinary : 0) |
                           (is_short || is_brief ? brief_flag : 0);
        const auto previous = inbox[owner].load(std::memory_order_relaxed);
        if (previous && (previous & (ordinary | dropped)) != ordinary) message |= dropped;
        inbox[owner].store(message, std::memory_order_release);
        ready[owner/64].fetch_or(uint64_t{1} << (owner%64),std::memory_order_release);
    }
    void reset() {
        generation = 0;
        for (unsigned i = 0; i < nused; ++i) std::fill_n(row(used[i]),2*words,0);
    }
    void collect(uint64_t epoch) {
        if (generation != epoch) {
            reset();
            generation = epoch;
        }
        for (unsigned i = 0; i < owners; i += 64) {
            if (!ready[i/64].load(std::memory_order_relaxed)) continue;
            auto pending = ready[i/64].exchange(0,std::memory_order_acquire);
            while (pending) {
                const unsigned owner = i+std::countr_zero(pending);
                pending &= pending-1;
                auto message = inbox[owner].exchange(0,std::memory_order_acquire);
                if (!message || (message >> shift) != epoch) continue;
                const unsigned word = owner/64;
                const auto mask = uint64_t{1} << (owner%64);
                if (message & dropped)
                    for (unsigned j = 0; j < nused; ++j) {
                        row(used[j])[word] &= ~mask;
                        row(used[j])[words+word] &= ~mask;
                    }
                const unsigned cell = message & (ordinary-1);
                list(cell);
                auto* bits = row(cell);
                if (message & ordinary) bits[word] |= mask;
                else bits[word] &= ~mask;
                if (message & brief_flag) bits[words+word] |= mask;
                else bits[words+word] &= ~mask;
            }
        }
    }
    [[gnu::always_inline]] bool late(unsigned owner, unsigned cell) const {
        return owner >= owners || cell >= cells ||
               !(row(cell)[owner/64] & (uint64_t{1} << (owner%64)));
    }
    // Known to take less than a send (History::brief).
    [[gnu::always_inline]] bool brief(unsigned owner, unsigned cell) const {
        return owner < owners && cell < cells &&
               (row(cell)[words+owner/64] & (uint64_t{1} << (owner%64)));
    }
    unsigned shapes() const { return nused; }
};

struct alignas(64) Worker {
    Table table;
    Sampler sampler;
    Hints hints;
    uint64_t starts = 0, selected = 0, accepted = 0, discarded = 0;
    uint64_t changes = 0, entries = 0, exits = 0;
    uint64_t slice_service = 0, slices = 0;
    void charge_slice(uint64_t duration) {
        slice_service = rounds::add(slice_service,duration);
        ++slices;
    }
    // Selected completions only. Cold observers never read mutable histories.
    struct Snapshot {
        std::atomic<uint64_t> accepted{}, discarded{}, changes{}, entries{}, exits{}, threshold{}, reference{};
        // Start the unsigned words at zero without constructing a hot
        // atomic array. All accesses after allocation remain atomic.
        struct Cell {
            using Ref = std::atomic_ref<uint64_t>;
            static_assert(Ref::is_always_lock_free);
            alignas(Ref::required_alignment) mutable uint64_t value;
            uint64_t load(std::memory_order order = std::memory_order_seq_cst) const {
                return Ref(value).load(order);
            }
            void store(uint64_t next, std::memory_order order = std::memory_order_seq_cst) {
                Ref(value).store(next, order);
            }
        };
        Cells<Cell> cells;
    } snapshot;
    void init(unsigned n, unsigned extent, bool both = false) {
        table.init(extent,both);
        hints.init(n,table.size);
        snapshot.cells = zero_cells<Snapshot::Cell>(table.size);
    }
    [[gnu::always_inline]] bool select() {
        ++starts;
        if (!sampler.select()) return false;
        ++selected;
        return true;
    }
    void censor() { snapshot.discarded.store(++discarded,std::memory_order_relaxed); }
    [[gnu::noinline]] bool complete(const Ticket& sample, uint64_t epoch, uint64_t reference) {
        if (sample.cell >= table.size) { censor(); return false; }
        const auto& h = table.judge[sample.cell];
        const auto before = h.state;
        if (!table.complete(sample,epoch)) { censor(); return false; }
        if (before != h.state) {
            snapshot.changes.store(++changes,std::memory_order_relaxed);
            if (h.state == State::Protected) snapshot.entries.store(++entries,std::memory_order_relaxed);
            if (before == State::Protected) snapshot.exits.store(++exits,std::memory_order_relaxed);
        }
        auto& cell = snapshot.cells[sample.cell];
        const uint64_t total = (cell.load(std::memory_order_relaxed) >> 8)+1;
        cell.store((total << 8) | (std::popcount(h.dear) << 2) | unsigned(h.state),
                   std::memory_order_relaxed);
        snapshot.threshold.store(sample.threshold,std::memory_order_relaxed);
        snapshot.reference.store(reference,std::memory_order_relaxed);
        snapshot.accepted.store(++accepted,std::memory_order_relaxed);
        return true;
    }
};
} // namespace tomo::cost

namespace tomo::r7 {
class ReorderLearn {
    std::atomic<uint64_t> routes{1};
public:
    const unsigned nworkers;
    // The owners of this server set long commands aside (--reorder 1). The answer of such a command can
    // come late however short its service is, so no finished reply may wait for it: to the workers that
    // send it, only an ordinary shape is brief.
    const bool holds;
    std::unique_ptr<cost::Worker[]> workers;
    explicit ReorderLearn(unsigned n, bool sets_aside = false)
        : nworkers(n), holds(sets_aside), workers(new cost::Worker[n]) {
        for (unsigned i = 0; i < n; ++i) workers[i].init(n,command_ordinal_extent(),holds);
    }
    uint64_t generation() const { return routes.load(std::memory_order_acquire); }
    void moved() { routes.fetch_add(1,std::memory_order_release); }
    bool complete(unsigned owner, const cost::Ticket& ticket, uint64_t reference) {
        auto& worker = workers[owner];
        const bool was_brief = worker.table.brief(ticket.cell), was_cold = worker.table.cold(ticket.cell);
        if (!worker.complete(ticket,generation(),reference)) return false;
        const bool brief = worker.table.brief(ticket.cell);
        // Whoever sent it learns about it. A shape that is no longer unknown concerns everyone:
        // the next one of a rare shape will come through another worker.
        const bool news = was_cold && !worker.table.cold(ticket.cell);
        for (unsigned io = news ? 0 : ticket.io; io < nworkers; ++io) {
            workers[io].hints.publish(owner,ticket.cell,ticket.generation,
                                      !worker.table.late(ticket.cell),brief && !holds);
            if (!news) break;
        }
        return was_brief && !brief;
    }
    std::string debug(bool table) const {
        std::string out;
        for (unsigned i = 0; i < nworkers; ++i) {
            const auto& stats = workers[i].snapshot;
            const auto prefix = "owner " + std::to_string(i) + " ";
            if (!table) {
                out += prefix + "samples " + std::to_string(stats.accepted.load()) +
                    " discarded " + std::to_string(stats.discarded.load()) +
                    " rank_changes " + std::to_string(stats.changes.load()) +
                    " entries " + std::to_string(stats.entries.load()) +
                    " exits " + std::to_string(stats.exits.load()) +
                    " T " + std::to_string(stats.threshold.load()) +
                    " reference " + std::to_string(stats.reference.load()) + "\n";
                continue;
            }
            for (unsigned j = 0; j < command_registry_size(); ++j) {
                const auto* spec = command_registry_at(j);
                if (spec->id*cost::widths >= workers[i].table.size) continue;
                for (unsigned k = 0; k < cost::widths; ++k) {
                    const auto data = stats.cells[spec->id*cost::widths+k].load();
                    if (!data) continue;
                    out += prefix + spec->name + " " + std::to_string(k) + " " +
                        std::to_string(data & 3) + " " + std::to_string(data >> 8) +
                        " " + std::to_string((data >> 2) & 63) + "\n";
                }
            }
        }
        return out;
    }
};
} // namespace tomo::r7
