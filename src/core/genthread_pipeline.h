// Task quanta used by io_loop.h (parse batch and the Fused test
// BatchOps == kGenthreadIfidBatchOps), ex_loop.h and reorder.cc.
// Boot selects a fixed schedule; these compile-time constants introduce
// no mutable tuning state or ownership hand-off on the operation path.
#pragma once
#include "../base/geometry.h"
#include <cstdint>
#include <bit>
#include <limits>

namespace tomo {

// Transfer, client and borrow-release channels retain their independent c1 size.
inline constexpr uint32_t kChannelSlots = 1024;
inline constexpr uint32_t kInboxSlots = kChannelSlots;  // legacy fixture geometry
// The commands that an owner takes in hand at once, so that the memory they need is fetched together. A
// capacity: a gather takes what is there and never waits for more. Measured (docs/design/worker-scheduling.md), the
// fixed price of a gather asks for 6 to 30 commands, and from 32 up the curve is flat.
inline constexpr uint32_t kTaskGather = 32;
// What a pass of a worker may post: a gather for each owner, and never less than the window of one
// connection. With one worker a gather is half of that, and a pass that ends there spreads its own cost
// over half as many commands: 3 to 6% of the rate (docs/design/worker-scheduling.md).
constexpr uint32_t task_pass_allowance(uint32_t workers) {
    if (!workers || workers > UINT16_MAX / kTaskGather) return 0;
    const uint32_t gathers = workers * kTaskGather;
    return gathers < kRobWindow ? kRobWindow : gathers;
}
// What a worker may have under way: two gathers for each owner, one that it works on and one that waits, as long
// as the core's own cache holds them, and one for each in any case. A key needs about 4 KB of that cache on its way,
// with its command, its reply and what the kernel keeps for both. So 1 MB is enough for 256, eight gathers.
inline constexpr uint64_t kKeyFootprint = 4096;
constexpr uint32_t under_way_allowance(uint32_t workers, uint64_t own_cache) {
    const uint64_t two = 2 * uint64_t{kTaskGather} * workers, fit = own_cache / kKeyFootprint;
    const uint32_t one = task_pass_allowance(workers);
    return one < two && one < fit ? uint32_t(two < fit ? two : fit) : one;
}
// Between two L3 slices or sockets a line takes about four times as long as within one: on this machine 202 to
// 219 ns against 55. So the fixed price of a gather for an owner over there is four times as high, and it takes
// four times as many commands to spread it as far. This says how much dearer than within a slice the average
// gather is for a worker that has `near` of all workers on its own, itself among them.
inline constexpr uint32_t kFarHandover = 4;
constexpr uint32_t handover_price(uint32_t workers, uint32_t near) {
    if (!near || near >= workers) return 1;
    return (near + kFarHandover * (workers - near) + workers / 2) / workers;
}
constexpr uint32_t task_lane_slots(uint32_t workers, uint32_t shards) {
    // H remains valid with every shard concentrated on a single destination.
    // A pending local prefix drains in whole-read waves of at most H.
    const auto q = task_pass_allowance(workers);
    if (!q || !shards || shards > UINT8_MAX + 1u) return 0;
    const auto k = std::bit_ceil(q < shards ? shards : q);
    return k <= UINT16_MAX ? k : 0;
}

// A submission can carry one receive and one send per visit plus control
// traffic to every physical peer. K and Q count tasks, never connections.
constexpr uint32_t worker_ring_entries(uint32_t workers, uint32_t maxclients) {
    const auto q = task_pass_allowance(workers);
    if (!q || !maxclients) return 0;
    const auto r = q < maxclients ? q : maxclients;
    return std::bit_ceil(r + r + workers);
}

// The ring on which a worker writes as an owner carries messages only: one to each worker, which it wakes
// once. Beside them it has two polls, for a shutdown and for a change of the databases, and one entry to go
// on with. A full ring is submitted (Ring::sqe).
constexpr uint32_t owner_ring_entries(uint32_t workers) { return std::bit_ceil(workers + 3); }

// The template argument identifies the fused parser and local-read quantum.
// It does not truncate a connection's arrival group.
inline constexpr uint32_t /* TOMO_TOOL_BIND kGenthreadIfidBatchOps */ kGenthreadIfidBatchOps =
    kTaskGather;
inline constexpr uint32_t /* TOMO_TOOL_BIND kGenthreadExBatchOps */ kGenthreadExBatchOps =
    kTaskGather;
}  // namespace tomo
