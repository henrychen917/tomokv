// Value snapshots and renderers for LB diagnostics; capture is implemented in cmd/lbsignals.cc.
// Loop signals use operations, nanoseconds and queue entries; shards also expose foreign
// operations. INFO/DEBUG capture cumulative counters without retaining a shared reader window,
// so each reader derives its own rates. Placement and role controllers also read the underlying
// signals. Capture runs only on cold INFO/DEBUG paths or a controller beat.
//
// Writers use ordinary owner-local stores for many scheduling counters; capture's relaxed
// __atomic_load_n on those fields does not establish a race-free C++ publication. The snapshot
// is not a coherent instant across threads. Atomic socket counters have their own defined
// loads.
//
// Role ns_per_op is diagnostic: EX counts shard tasks while IO counts commands. Their ratio
// cannot estimate a multikey role split; flip_policy.h uses wall-minus-idle demand. Queue
// delay/age can motivate investigation but do not establish that a different placement improves
// throughput.

#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "signal.h"
#include "thread.h"

namespace tomo {

class Server;

struct LbThreadRow {
    uint32_t tid = 0;
    Role role = Role::Idle;
    uint32_t domain = 0;
    uint32_t clients = 0;  // Ifid only: connections owned
    uint32_t accept_inflight = 0;  // Fresh accepts reserved for this owner.
    uint64_t iterations = 0;
    uint64_t ops = 0;
    uint64_t busy_ns = 0;
    uint64_t idle_ns = 0;
    uint64_t cpu_ns = 0;  // CLOCK_THREAD_CPUTIME_ID — the DEFER_TASKRUN-proof reading
    uint64_t depth_sum = 0;
    uint64_t depth_samples = 0;
    uint64_t queue_delay_samples = 0;
    double queue_delay_ewma_us = 0.0;
    uint64_t oldest_age_us = 0;
    uint64_t oldest_age_samples = 0;
    double oldest_age_ewma_us = 0.0;
    uint64_t oldest_age_min_us = 0;
    uint64_t oldest_age_max_us = 0;
    uint64_t full_events = 0;
    uint32_t masked_lane_high_water = 0;
    uint64_t masked_lane_full_events = 0;
    uint64_t masked_arena_occupancy_at_lane_full_sum = 0;
    uint64_t masked_arena_capacity_at_lane_full_sum = 0;
    uint64_t wakes_sent = 0;
    uint64_t wakes_recv = 0;
    uint64_t spins = 0;
    double masked_arena_occupancy_at_lane_full() const {
        return masked_arena_capacity_at_lane_full_sum
                   ? static_cast<double>(masked_arena_occupancy_at_lane_full_sum) /
                         static_cast<double>(masked_arena_capacity_at_lane_full_sum)
                   : 0.0;
    }
};

struct LbShardRow {
    uint32_t sid = 0;
    uint32_t owner_tid = 0;
    uint32_t owner_domain = 0;
    uint64_t ops = 0;
    uint64_t foreign_ops = 0;  // executed by a worker outside the shard's home L3 domain
    uint64_t migrations = 0;
    uint32_t size = 0;
    uint64_t obj_bytes = 0;
};

struct LbRoleRollup {
    uint32_t threads = 0;
    uint64_t ops = 0;
    uint64_t busy_ns = 0;
    uint64_t idle_ns = 0;
    uint64_t cpu_ns = 0;
    uint64_t depth_sum = 0;
    uint64_t depth_samples = 0;
    uint64_t full_events = 0;
    uint32_t masked_lane_high_water = 0;
    uint64_t masked_lane_full_events = 0;
    uint64_t masked_arena_occupancy_at_lane_full_sum = 0;
    uint64_t masked_arena_capacity_at_lane_full_sum = 0;
    uint64_t queue_delay_samples = 0;
    double queue_delay_ewma_weighted = 0.0;
    uint64_t oldest_age_samples = 0;
    double oldest_age_ewma_weighted = 0.0;
    uint64_t oldest_age_min_us = 0;
    uint64_t oldest_age_max_us = 0;
    bool oldest_age_first = true;
    double busy_frac() const {
        const uint64_t t = busy_ns + idle_ns;
        return t ? static_cast<double>(busy_ns) / static_cast<double>(t) : 0.0;
    }
    double ns_per_op() const {
        return ops ? static_cast<double>(busy_ns) / static_cast<double>(ops) : 0.0;
    }
    double avg_depth() const {
        return depth_samples ? static_cast<double>(depth_sum) / static_cast<double>(depth_samples)
                             : 0.0;
    }
    double queue_delay_ewma_us() const {
        return queue_delay_samples ? queue_delay_ewma_weighted / queue_delay_samples : 0.0;
    }
    double oldest_age_ewma_us() const {
        return oldest_age_samples ? oldest_age_ewma_weighted / oldest_age_samples : 0.0;
    }
    double masked_arena_occupancy_at_lane_full() const {
        return masked_arena_capacity_at_lane_full_sum
                   ? static_cast<double>(masked_arena_occupancy_at_lane_full_sum) /
                         static_cast<double>(masked_arena_capacity_at_lane_full_sum)
                   : 0.0;
    }
};

// Contract: The capturing caller owns these vectors and rollups by value. Capture/format run on
// cold INFO/DEBUG paths; the struct adds no synchronization to the sampled counters. Allocation
// can throw. Zero denominators render as zero, and rows do not promise a coherent cross-thread
// snapshot or transfer authority over clients/shards.
struct LbSnapshot {
    uint64_t stamp_ns = 0;  // CLOCK_MONOTONIC at capture
    bool fused_mode = false;
    uint32_t client_threads = 0;  // threads capable of owning connections
    uint32_t owner_threads = 0;   // distinct tids named by shard rows
    std::vector<LbThreadRow> threads;
    std::vector<LbShardRow> shards;
    LbRoleRollup io;     // Role::Ifid rollup
    LbRoleRollup ex;     // Role::Ex rollup
    LbRoleRollup fused;  // combined 1s loop work; never a synthetic split
};

// Capture is declared here and defined in src/cmd/lbsignals.cc (it needs the full Server type).
LbSnapshot lbsignals_capture(Server& srv);

// Text renderers. Format is line-oriented, space-separated columns after a row tag — built for
// the study harness and future tooling to parse without a JSON dependency:
//   lbver 1 stamp_ns <ns>
//   thread <tid> <io|ex|fused> <domain> <clients> <iterations> <ops> <busy_ns> <idle_ns> <cpu_ns>
//          <depth_sum> <depth_samples> <full_events> <wakes_sent> <wakes_recv> <spins>
//          <queue_delay_samples> <queue_delay_ewma_us> <oldest_age_us>
//          <oldest_age_samples> <oldest_age_ewma_us> <oldest_age_min_us> <oldest_age_max_us>
//          masked_lane_high_water <n> masked_lane_full_events <n>
//          masked_arena_occupancy_at_lane_full <fraction> accept_inflight=<n>
//   shard <sid> <owner_tid> <owner_domain> <ops> <foreign_ops> <migrations> <size> <obj_bytes>
//   rollup <io|ex|fused> <threads> <ops> <busy_ns> <idle_ns> <cpu_ns> <busy_frac> <ns_per_op>
//          <avg_depth> <full_events> <queue_delay_samples> <queue_delay_ewma_us>
//          <oldest_age_min_us> <oldest_age_max_us> <oldest_age_ewma_us>
//          masked_lane_high_water <n> masked_lane_full_events <n>
//          masked_arena_occupancy_at_lane_full <fraction>
// The derived row reports thread_mode, foreign_frac, and actual distinct shard-owner and
// client-serving thread counts. In 1s it also reports fused_threads; neither mode predicts a split.
void lbsignals_format(const LbSnapshot& snap, std::string& out);
// The short derived block for INFO's # LB section.
void lbsignals_info_section(Server& srv, std::string& out);

}  // namespace tomo
