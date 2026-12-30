// What the balancer (pull.h) keeps beside its evidence: its beat, the limit of one move, and the
// refusals of a connection move.

#pragma once
#include <cstdint>
#include <memory>
#include "lbstall.h"
#include "pull.h"

namespace tomo {

struct LbAutotune {
    static constexpr uint32_t kTickMs = 1000;
    static constexpr uint64_t kMoveTimeoutNs = 5ull * 1000 * 1000 * 1000;

    std::unique_ptr<pull::Controller> pulls;
    LbStallState stall;  // allocated with the LB sidecar; absent when both knobs are 0
};

}  // namespace tomo
