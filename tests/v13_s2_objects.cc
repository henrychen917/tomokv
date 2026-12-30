// Same key and identical query bytes with two different object sizes. Exercise
// real handlers without relying on wall-time separation to prove a policy.
#define main s2_native_main
#include "v13_s2_native.cc"
#undef main
namespace tomo {
struct CoreConcurrencyTest {
    static void run(bool reorder) {
        slices::targets[slices::Bits] = {};
        FusedDrainTest f(reorder);
        auto require = FusedDrainTest::require;
        auto& loop = f.loop;
        auto& rob = f.client.rob();
        auto command = [&](const char* verb, Slice arg, unsigned copies, std::string expected,
                           size_t bytes = 0) {
            auto* op = rob.acquire<false>();
            require(op,"object slot");
            f.init(*op,verb);
            for (unsigned i = 0; i < copies; ++i) require(op->push_arg(arg),"variadic member");
            wblat::prepare(*op);
            wblat::command(*op,*op->spec);
            const auto cell = cost::shape(*op);
            const auto starts = f.worker().starts;
            op->state.store(OpState::Issued);
            Task task{&f.client,rob.dispatch_id(),~int32_t{1},nullptr};
            rob.publish();
            require(loop.self_->post_task_quiet(0,task,loop.self_->sig()),"object post");
            loop.self_->flush_task_notify(0,loop.ring_,loop.self_->sig());
            const auto took = reorder ? loop.r7_drain_tasks<>() : loop.drain_tasks<>();
            require(took == 1,"object dispatch");
            f.begin_held();
            const auto before = f.worker().slices;
            const auto accepted = f.worker().accepted;
            size_t turns = 0;
            const size_t unit = loop.long_yield_limit_;
            // Longer than a slice: it has only taken its place, and all of it is done in turns.
            for (size_t pos = 0; pos < bytes; ++turns) {
                require(!f.done && loop.long_yield_pending_ && loop.long_yield_pending_->size()==1,
                        "one live continuation");
                auto& pending = loop.long_yield_pending_->front();
                require(pending.task.op_id==task.op_id && pending.pos==pos &&
                        f.worker().slices==before+turns && f.worker().accepted==accepted,
                        "exact issued work, no premature acceptance");
                pos += std::min(bytes-pos, unit*slices::targets[slices::Bits].units);
                require(loop.long_yield_rotation(false,true)==1 && f.done==unsigned(pos==bytes),
                        "complete on final slice only");
            }
            require(f.worker().slices==before+turns, "all resumes counted");
            // A worker that has measured nothing takes the search in a list of B+1 elements for long.
            while (!f.done) require(loop.long_yield_rotation(false,true) == 1, "one more slice");
            require(f.done == 1 && f.worker().starts == starts+1,"one completed command");
            require(rob.drain([&](Op& done) {
                require(std::string_view(done.reply.data(),done.reply.size()) == expected,
                        "exact object reply");
            }) == 1,"one object retirement");
            f.done = 0;
            return cell;
        };
        const auto small = command("SET",Slice("x"),1,"+OK\r\n");
        const auto short_read = command("BITCOUNT",{},0,":4\r\n");
        const std::string value(ExLoop::long_yield_limit_*cost::B,'x');
        const auto huge = command("SET",Slice(value),1,"+OK\r\n");
        const auto long_read = command("BITCOUNT",{},0,
            ":"+std::to_string(4*value.size())+"\r\n",value.size());
        require(short_read == long_read && small != huge,"hidden and explicit sizes");
        loop.long_yield_rotation(true);
        f.fresh_key();
        const auto one = command("LPUSH",Slice("x"),1,":1\r\n");
        const auto many = command("LPUSH",Slice("x"),cost::B,
                                  ":"+std::to_string(cost::B+1)+"\r\n");
        require(one != many,"spilled variadic arguments changed class key");
        command("LPOS",Slice("absent"),1,"$-1\r\n");
        std::puts("ok two SET sizes, identical BITCOUNT arguments, LPUSH spill and unsuccessful LPOS");
    }
};
}
int main() {
    tomo::FusedDrainTest::require(tomo::command_registry_init(false),"registry");
    for (bool reorder : {false,true}) tomo::CoreConcurrencyTest::run(reorder);
}
