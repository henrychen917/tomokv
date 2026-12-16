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
        SnapshotNs, RotationNs, DeepLastNs, DeepLevel, DeepActive, DeepUpNs, DeepDownNs,
        DeepSinceNs, ProtectedNow, LastShortNs, ServiceEndNs, OldestSinceNs,
        ProtectionHolds, BacklogHolds, LongHolds, ShortFollowerHolds,
        FollowerBatchMax, FollowerBatch1, FollowerBatch2To3, FollowerBatch4To7,
        FollowerBatch8To15, FollowerBatch16To31, FollowerBatch32Plus,
        ServiceCalls, ServiceUnits, ServiceElapsedNs, ServiceMaxNs, ServiceGaveWay,
        ServiceTimed, ServiceDrained, ServiceFrozen, ContinuationUnits, ShallowServices,
        ShortPhaseLastNs, BudgetLastNs, SpareUnits, Fields
    };
    static constexpr const char* names[] = {
        "snapshot_ns", "rotation_ns", "deep_last_ns", "deep_level", "deep_active",
        "deep_up_ns", "deep_down_ns", "deep_since_ns", "protected_now", "last_short_ns",
        "service_end_ns", "oldest_since_ns", "protection_holds", "backlog_holds",
        "long_holds", "short_follower_holds", "follower_batch_max", "follower_batch_1",
        "follower_batch_2_3", "follower_batch_4_7", "follower_batch_8_15",
        "follower_batch_16_31", "follower_batch_32_plus", "service_calls", "service_units",
        "service_elapsed_ns", "service_max_ns", "service_gave_way", "service_timed",
        "service_drained", "service_frozen", "continuation_units", "shallow_services",
        "short_phase_last_ns", "budget_last_ns", "spare_units"
    };
    static_assert(std::size(names) == Fields);
    alignas(64) std::array<uint64_t, Fields> counts{};
    alignas(64) std::array<std::atomic<uint64_t>, Fields> snapshot{};

    void hold(unsigned rank, bool protected_now) {
        if (rank == 2) {
            ++counts[LongHolds];
            ++counts[protected_now ? ProtectionHolds : BacklogHolds];
        } else {
            ++counts[ShortFollowerHolds];
        }
    }
    void follower_batch(unsigned size) {
        counts[FollowerBatchMax] = std::max<uint64_t>(counts[FollowerBatchMax], size);
        unsigned bin = 0;
        for (unsigned n = size; n > 1 && bin < 5; n >>= 1) ++bin;
        ++counts[FollowerBatch1 + bin];
    }
    template<class Owner> void publish(const Owner& held) {
        // Reuse clocks already read by the scheduler. No clock read or queue walk here.
        counts[SnapshotNs] = std::max(held.rotation_ns, held.service_end);
        counts[RotationNs] = held.rotation_ns;
        counts[DeepLastNs] = held.deep_last;
        counts[DeepLevel] = held.deep_level;
        counts[DeepActive] = held.deep_active;
        counts[DeepUpNs] = held.deep_up_ns;
        counts[DeepDownNs] = held.deep_down_ns;
        counts[DeepSinceNs] = held.deep_active ? held.deep_since : 0;
        counts[ProtectedNow] = held.protected_now();
        counts[LastShortNs] = held.last_short_ns;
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
    add("held_learn_publications", learning ? learning->publications.load(std::memory_order_relaxed) : 0);
    add("held_learn_rank_changes", learning ? learning->changes.load(std::memory_order_relaxed) : 0);
    add("held_learn_value_demotions", learning ? learning->value_demotions.load(std::memory_order_relaxed) : 0);
    add("held_learn_threshold_ns", learning ? learning->threshold.load(std::memory_order_relaxed) : 0);
    add("held_learn_reference_ns", learning ? learning->reference.load(std::memory_order_relaxed) : 0);
    // GET and LPOS are point shapes, so cell zero is their entire classifier history.
    for (const char* name : {"GET", "LPOS"}) {
        uint64_t rank = 0, samples = 0, share = 0;
        if (learning) {
            for (unsigned id = 0; id < learning->descriptors.size(); ++id) {
                const char* registered = learning->descriptors[id].name;
                if (!registered || std::strcmp(name, registered)) continue;
                rank = learning->rank_by_command[id].load(std::memory_order_relaxed);
                const auto& cell = learning->readout[id * 8];
                samples = cell.samples.load(std::memory_order_relaxed);
                share = cell.share.load(std::memory_order_relaxed);
                break;
            }
        }
        const std::string prefix = name[0] == 'G' ? "held_learn_get_" : "held_learn_lpos_";
        add(prefix + "rank", rank);
        add(prefix + "samples", samples);
        add(prefix + "tail_ppm", share);
    }
}
} // namespace tomo::r7
