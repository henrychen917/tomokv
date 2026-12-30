// Exercise S2's real sampled continuation under variable issue sizes.
// The size of each step follows the owner's pre-step target. The last turn
// must be the only completion, regardless of when the estimate changed.
#define main s2_native_main
#include "v13_s2_native.cc"
#undef main

namespace tomo {
struct CoreConcurrencyTest {
    static void accounting(bool ordered, size_t bytes) {
        using F = FusedDrainTest;
        F f(ordered);
        auto& loop = f.loop;
        auto& worker = f.worker();
        auto& clock = f.sweep().cost;
        auto& target = slices::targets[slices::Bits];
        target = {};
        for (unsigned i=0; i<2*F::B; ++i) {
            auto next = worker.sampler;
            if (next.select()) break;
            f.post("GET");
            f.visit(1);
        }
        Op set;
        f.init(set,"SET");
        const std::string value(bytes,'x');
        F::require(set.push_arg(Slice(value)),"value");
        set.spec->handler(f.srv->shard(f.shard()),set);
        F::require(std::string_view(set.reply.data(),set.reply.size())=="+OK\r\n","SET");
        const auto prior = loop.long_from(clock, ordered);
        const auto eligible = clock.eligible;
        const auto starts = worker.starts, draws = worker.selected;
        const auto accepted = worker.accepted, resumed = worker.slices;
        const auto task = f.post("BITCOUNT");
        loop.self_->flush_task_notify(0,loop.ring_,loop.self_->sig());
        F::require((ordered ? loop.r7_drain_tasks<>() : loop.drain_tasks<>()) == 1,
                   "real admission");
        f.begin_held();
        F::require(!f.done && loop.long_yield_pending_ && loop.long_yield_pending_->size()==1,
                   "continuation armed");
        const size_t unit = loop.long_yield_limit_;
        size_t position = 0, turns = 0;  // it took its place among the paused ones and has not begun
        uint64_t service = 0;
        clock.reference *= 8;
        clock.current *= 8;
        while (position < bytes) {
            const auto& pending = loop.long_yield_pending_->front();
            F::require(pending.task.op_id==task.op_id && pending.pos==position,
                       "exact pre-slice position");
            F::require(pending.ticket.threshold==prior && pending.ticket.elapsed>=service &&
                       worker.accepted==accepted && worker.selected==draws+1 &&
                       worker.starts==starts+1 && worker.slices==resumed+turns,
                       "original sample across service and threshold changes");
            service = pending.ticket.elapsed;
            position += std::min(bytes-position,unit*target.units);
            F::require(loop.long_yield_rotation(false,true)==1,"one step");
            ++turns;
            F::require(f.done==unsigned(position==bytes),"terminal slice only");
        }
        F::require(worker.starts==starts+1 && worker.accepted==accepted+1 &&
                   worker.selected==draws+1 && worker.slices==resumed+turns &&
                   worker.snapshot.threshold.load()==prior && clock.eligible==eligible,
                   "one selected start, one acceptance at original threshold, no c evidence");
        F::require(f.client.rob().drain([&](Op& op) {
            const auto expected = ":"+std::to_string(4*bytes)+"\r\n";
            F::require(std::string_view(op.reply.data(),op.reply.size())==expected,"exact population");
        })==1,"one retirement");
        loop.long_yield_rotation(true);
        std::printf("ok selected BITCOUNT bytes=%zu resumptions=%zu starts=1 accepts=1\n",
                    bytes,turns);
    }
    static void run() {
        const size_t unit = ExLoop::long_yield_limit_;
        for (bool ordered : {false,true}) {
            accounting(ordered,2*unit+1);
            accounting(ordered,FusedDrainTest::B*unit);
        }
    }
};
}
int main() {
    tomo::FusedDrainTest::require(tomo::command_registry_init(false),"registry");
    tomo::CoreConcurrencyTest::run();
}
