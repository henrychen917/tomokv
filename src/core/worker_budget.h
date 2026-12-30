// How many workers the memory of a machine feeds. Main thread, once at boot, for the automatic placement.
#pragma once
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <liburing.h>
#include <optional>
#include "genthread_pipeline.h"
#include "config.h"
#include "round.h"

namespace tomo {

// The optional lane starts one retirement queue per physical owner, and
// one publication and safety filter per shard, even before the first SET.
// Boot supplies the sizes from the running engine. Disabled costs zero.
struct ReadLocalFootprint {
    uint64_t owner = 0, store = 0;
    uint32_t shards = Config::kShardsAuto;
    uint64_t bytes(uint32_t workers) const {
        return workers * owner + (shards == Config::kShardsAuto ? cfg_default_shards(workers) : shards) * store;
    }
};

// What the server holds for so many workers before it has a key or a client. It grows faster than their
// number, because each worker has channels from all others and rings for what one pass may post to all:
// 1 MB for one, 20 for 16, 140 for 64, 440 for 128, and 18 MB for the program itself.
inline uint64_t empty_server_bytes(uint32_t workers, uint32_t maxclients, uint64_t page, bool io_uring,
                                   ReadLocalFootprint local = {}) {
    // Its arena, stack, tables and eight stores. These are sizes of this program and not of a machine:
    // 0.8 to 1.0 MB for each of 1 to 128 workers. tests/machines.py compares the sum with a real server.
    uint64_t each = 15 * 64 * 1024;
    // One ring for its connections and one as an owner. The kernel takes both at once, used or not.
    if (io_uring)
        each += (uint64_t{worker_ring_entries(workers, maxclients)} + owner_ring_entries(workers)) *
                (sizeof(io_uring_sqe) + 2 * sizeof(io_uring_cqe));
    // Of the channels from every worker, for connections and for returned loans, the first page is written at boot.
    return workers * (each + 2 * page * workers) + local.bytes(workers);
}

// A container can have a small memory limit and all CPUs of a large host. So many workers as the host has CPUs
// would take the memory for themselves: 450 MB of 512. So what they hold empty is at most the part that a fixed
// cost may take anywhere in this server (rounds::share). One worker is always there.
inline uint32_t workers_fed(uint64_t memory, uint32_t maxclients, uint64_t page, bool io_uring,
                            ReadLocalFootprint local = {}) {
    uint32_t workers = 1;
    while (workers < kMaxThreads &&
           empty_server_bytes(workers + 1, maxclients, page, io_uring, local) <= memory / rounds::share)
        ++workers;
    return workers;
}

// Does a quota or the memory leave some of the `usable` CPUs without a worker? (That there are no more than
// kMaxThreads workers does not count: it is no sign that somebody else uses the other CPUs.)
inline bool shares_cpus(std::optional<double> quota, uint32_t fed, size_t usable) {
    return (quota && std::ceil(*quota) < double(usable)) || (fed < kMaxThreads && fed < usable);
}

}  // namespace tomo
