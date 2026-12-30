// Why the move of a connection was given up, and diagnostic counters of that. Included by
// weighted_lb.h. Nothing here runs on a stable placement's request path.

#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <string>

namespace tomo {

enum class LbStallReason : uint8_t {
    PassLimit,  // the time for the move is over
    Pipeline,
    Protocol,
    DeferredOutput,
    ClientState,
    Executor,
    InvalidClient,
    Destination,
    Count
};
LbStallReason lb_stall_reason(const std::string& error);

// Each IO writes its own Watch. The totals are atomics.
struct LbStallState {
    struct alignas(64) Watch {
        uint64_t epoch = 0;
        uint64_t first_park_ns = 0;
    };
    std::array<Watch, 128> owners{};  // checked against kMaxThreads at the call site
    std::array<std::atomic<uint64_t>, static_cast<size_t>(LbStallReason::Count)> refused{};
    std::atomic<uint64_t> pending_ns_max{0};
    std::atomic<uint64_t> parked_passes{0};
    std::atomic<uint64_t> parked_bytes_max{0};
    std::atomic<uint64_t> parked_ns_max{0};
    std::atomic<uint64_t> shard_timeouts{0};
    std::atomic<uint64_t> shard_timeout_ns_max{0};
};

}  // namespace tomo
