// O.L01. Every end of a drain must clear its own deadline before it publishes Idle, because Idle
// admits the next plan. Here the next drain opens and arms deadline 2 exactly when Idle is
// stored. The product's method bodies run unchanged, only the stage word is substituted.
#include "src/core/io_loop.h"

namespace tomo {
struct LbPlannerTest : Server {
    struct ObservedStage : std::atomic<LbStage> {
        std::atomic<uint64_t>& deadline;
        bool opened = false;
        ObservedStage(std::atomic<uint64_t>& value, LbStage stage)
            : std::atomic<LbStage>(stage), deadline(value) {}
        void store(LbStage stage, std::memory_order order) {
            std::atomic<LbStage>::store(stage, order);
            if (stage != LbStage::Idle) return;
            deadline.store(2, std::memory_order_release);
            std::atomic<LbStage>::store(LbStage::ClientDrain, std::memory_order_release);
            opened = true;
        }
    } lb_stage_;

    explicit LbPlannerTest(LbStage stage) : lb_stage_(lb_deadline_ns_, stage) {
        Server::lb_stage_.store(stage);
        lb_deadline_ns_.store(1);
        lb_client_inflight_id_.store(1);
    }

#include "src/core/client_transfer.inc"

    int check(const char* exit) {
        const bool kept = lb_stage_.opened && lb_deadline_ns() == 2;
        std::printf("%s: the next drain keeps its deadline %d\n", exit, kept);
        return !kept;
    }
};
}

int main() {
    using tomo::LbPlannerTest;
    using tomo::LbStage;
    int failures = 0;
    {
        auto test = std::make_unique<LbPlannerTest>(LbStage::ClientMoving);
        test->lb_client_move_cancelled(1);
        failures += test->check("cancelled client move");
    }
    {
        auto test = std::make_unique<LbPlannerTest>(LbStage::ClientMoving);
        test->lb_client_move_committed(1, 0, 0);
        failures += test->check("committed client move");
    }
    {
        auto test = std::make_unique<LbPlannerTest>(LbStage::ClientDrain);
        test->lb_refuse_client_request();
        failures += test->check("refused client move");
    }
    {
        auto test = std::make_unique<LbPlannerTest>(LbStage::ExDrain);
        test->lb_commit_shard_plan(1);
        failures += test->check("committed shard move");
    }
    return failures;
}
