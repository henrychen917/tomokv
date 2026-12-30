// Diagnostic-only held scheduler observations. Included only with TOMO_HELD_INFO=1.
// The owner writes plain counters; INFO reads only the relaxed atomic publication.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>

namespace tomo::r7 {
struct HeldInfo {
    enum Field {
        ServiceEndNs, OldestSinceNs, LongHolds, ShortFollowerHolds,
        FollowerBatchMax, FollowerBatch1, FollowerBatch2To3, FollowerBatch4To7,
        FollowerBatch8To15, FollowerBatch16To31, FollowerBatch32Plus,
        ServiceCalls, ServiceUnits, ServiceElapsedNs, ServiceMaxNs, ServiceGaveWay,
        ServiceTimed, ServiceDrained, ServiceFrozen, ContinuationUnits,
        ShortPhaseLastNs, BudgetLastNs, Fields
    };
    static constexpr const char* names[] = {
        "service_end_ns", "oldest_since_ns", "long_holds", "short_follower_holds", "follower_batch_max", "follower_batch_1",
        "follower_batch_2_3", "follower_batch_4_7", "follower_batch_8_15",
        "follower_batch_16_31", "follower_batch_32_plus", "service_calls", "service_units",
        "service_elapsed_ns", "service_max_ns", "service_gave_way", "service_timed",
        "service_drained", "service_frozen", "continuation_units",
        "short_phase_last_ns", "budget_last_ns"
    };
    static_assert(std::size(names) == Fields);
    alignas(64) std::array<uint64_t, Fields> counts{};
    alignas(64) std::array<std::atomic<uint64_t>, Fields> snapshot{};

    void hold(unsigned rank) { ++counts[rank == 2 ? LongHolds : ShortFollowerHolds]; }
    void follower_batch(unsigned size) {
        counts[FollowerBatchMax] = std::max<uint64_t>(counts[FollowerBatchMax], size);
        unsigned bin = 0;
        for (unsigned n = size; n > 1 && bin < 5; n >>= 1) ++bin;
        ++counts[FollowerBatch1 + bin];
    }
    template<class Owner> void publish(const Owner& held) {
        // Reuse clocks already read by the scheduler. No clock read or queue walk here.
        counts[ServiceEndNs] = held.service_end;
        counts[OldestSinceNs] = held.size ? held.queue[held.head].since : 0;
        for (unsigned i = 0; i < Fields; ++i)
            snapshot[i].store(counts[i], std::memory_order_relaxed);
    }
};

// A row is deliberately not a coherent transaction: no owner lock, retry or seqlock.
// Null owners (reorder off, including split) need no diagnostic allocation and emit zero rows.
template<class Owner, class Learner>
void append_held_info(std::string& body, const Owner* owners, uint32_t nthreads,
                      std::span<const char* const> fields, const Learner* learning) {
    body += "# Held\r\nheld_info_enabled:1\r\nheld_info_armed:";
    body += owners ? "1\r\n" : "0\r\n";
    body += "held_info_threads:" + std::to_string(nthreads) + "\r\n";
    auto add = [&](const std::string& name, uint64_t value) {
        body += name + ":" + std::to_string(value) + "\r\n";
    };
    for (uint32_t tid = 0; tid < nthreads; ++tid) {
        const std::string prefix = "held_thread_" + std::to_string(tid) + "_";
        for (unsigned i = 0; i < fields.size(); ++i)
            add(prefix + fields[i], owners ? owners[tid].snapshot[i].load(std::memory_order_relaxed) : 0);
        for (unsigned i = 0; i < HeldInfo::Fields; ++i)
            add(prefix + HeldInfo::names[i], owners ? owners[tid].info.snapshot[i].load(std::memory_order_relaxed) : 0);
    }
    // Thresholds, samples and decisions are per owner, including FIFO.
    if (learning) for (unsigned tid = 0; tid < nthreads; ++tid) {
        const auto& stats = learning->workers[tid].snapshot;
        const auto prefix = "held_learn_" + std::to_string(tid) + "_";
        add(prefix+"samples",stats.accepted.load());
        add(prefix+"discarded",stats.discarded.load());
        add(prefix+"rank_changes",stats.changes.load());
        add(prefix+"entries",stats.entries.load());
        add(prefix+"exits",stats.exits.load());
        add(prefix+"threshold_ns",stats.threshold.load());
        add(prefix+"reference_ns",stats.reference.load());
    }
}
} // namespace tomo::r7
