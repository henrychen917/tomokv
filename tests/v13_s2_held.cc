// Replacement witnesses for cost-held work. The inherited held fixture also
// checks the retired histogram API and cannot exercise this path on S2.
#define main s2_native_main
#include "v13_s2_native.cc"
#undef main
namespace tomo {
struct CoreConcurrencyTest {
    static void run() {
        FusedDrainTest f(true);
        auto& loop = f.loop;
        auto& worker = f.worker();
        auto& clock = f.sweep().cost;
        auto& queue = *f.srv->held_owner(0);
        auto require = FusedDrainTest::require;
        Op slow;
        f.init(slow,"LPOS");
        require(slow.push_arg(Slice("x")),"needle");
        f.prove(0,slow);
        for (bool forced : {false,true}) {
            const auto starts = worker.starts, eligible = clock.eligible;
            f.post("LPOS","x");
            loop.self_->flush_task_notify(0,loop.ring_,loop.self_->sig());
            require(loop.r7_drain_tasks<>() == 1 && queue.size == 1 && !f.done,
                    "the task is really held");
            require(worker.starts == starts && clock.eligible == eligible,
                    "no execution evidence at deferral");
            if (forced) loop.held_admit_all<false>(r7::ForcedAdmissions,&f.client);
            else loop.held_admit_unit(loop.held_clock());
            require(worker.starts == starts+1 && clock.eligible == eligible+!forced,
                    "one start, only cost-held completion enters c");
            require(!queue.size && f.done == 1 && f.client.rob().drain([](Op&) {}) == 1,
                    "one terminal reply");
            f.done = 0;
        }
        std::puts("ok held deferral, ordinary resumption and forced admission");
    }
    static void split() {
        FusedDrainTest f(false);
        auto require = FusedDrainTest::require;
        auto& loop = f.loop;
        auto& worker = f.worker();
        auto& clock = f.sweep().cost;
        Op get;
        f.init(get,"GET");
        Task point{&f.client,0,f.shard(),nullptr};
        Task retry = point;
        worker.table.cells[cost::shape(get)].state = cost::State::Ordinary;  // only draws select it
        // Arrange a ticket exactly on the interrupted member. Remain in the
        // same block through a rejected retry and the eligible suffix.
        uint64_t seed = 0;
        while ((std::mt19937_64(seed)() & (cost::B-1)) != 1) ++seed;
        worker.sampler = cost::Sampler(seed);
        {
            ExLoop::CostBatch batch(loop,4);
            { auto prefix = loop.sample_dispatch(point,get); }
            {
                auto split = loop.sample_dispatch(retry,get,true);
                require(bool(split.ticket) && clock.eligible == 1,"close prefix before forced service");
                split.censor();
            }
            { auto ignored = loop.sample_dispatch(retry,get,true); }
            { auto suffix = loop.sample_dispatch(point,get); }
        }
        require(worker.starts == 3 && worker.selected == 1 && worker.discarded == 1 &&
                !worker.accepted && clock.eligible == 2 && clock.count == 2,
                "split, censor, retry and partial cohort");
        std::puts("ok prefix and suffix survive a censored first start without a redraw");
    }
};
}
int main() {
    tomo::FusedDrainTest::require(tomo::command_registry_init(false),"registry");
    tomo::CoreConcurrencyTest::run();
    tomo::CoreConcurrencyTest::split();
}
