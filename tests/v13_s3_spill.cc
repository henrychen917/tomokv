// Reject each of the two real, nonthrowing held growth allocations under
// the production drain. A cold, selected fallback must charge the visit
// without changing c, class history, or either pre-existing queue.
#define main s2_native_main
#include "v13_s2_native.cc"
#undef main
namespace {
unsigned fail_at = 0, attempts = 0;
}
extern "C" void* __real__ZnamRKSt9nothrow_t(size_t,const std::nothrow_t&) noexcept;
extern "C" void* __wrap__ZnamRKSt9nothrow_t(size_t n,const std::nothrow_t& tag) noexcept {
    if (fail_at && ++attempts==fail_at) return nullptr;
    return __real__ZnamRKSt9nothrow_t(n,tag);
}
namespace tomo {
struct CoreConcurrencyTest {
    static bool run(unsigned allocation) {
        using F = FusedDrainTest;
        F f(true);
        auto& worker = f.worker();
        auto& loop = f.loop;
        auto& held = *f.srv->held_owner(0);
        auto& clock = f.sweep().cost;
        Client peer(-1);
        peer.set_id(2);
        peer.set_ifid_thread(0);
        peer.set_wb_slot(loop.self_->assign_wb_slot(&peer));
        auto& rob = peer.rob();
        while (held.size<held.capacity) {
            auto* op = rob.acquire<false>();
            F::require(op,"backlog slot");
            f.init(*op,"LPOS");
            F::require(op->push_arg(Slice("x")),"needle");
            op->state.store(OpState::Issued);
            const auto id = rob.dispatch_id();
            rob.publish();
            held.push(Task{&peer,id,op->shard,nullptr},loop.held_clock());
        }
        const auto count = held.size;
        uint64_t seed=0;
        while ((std::mt19937_64(seed)() & (cost::B-1))!=0) ++seed;
        worker.sampler = cost::Sampler(seed);
        const auto task = f.post("GET");
        auto& op = f.client.rob().at(task.op_id);
        F::require(loop.owner_late(op),"unknown GET");
        loop.self_->flush_task_notify(0,loop.ring_,loop.self_->sig());
        pull::Account account(f.srv->cfg().shards, 1);
        {
            pull::Binding binding(&account);
            fail_at = allocation;
            attempts = 0;
            F::require(loop.r7_drain_tasks<>()==1,"fallback drain");
            fail_at = 0;
        }
        F::require(attempts==2 && held.counts[r7::HeldGrowFailures]==1 &&
                   held.counts[r7::ForcedAdmissions]==1 && held.size==count &&
                   held.capacity==count && held.first(&peer)==held.head &&
                   held.first(&f.client)==r7::kHeldNil,"both memberships unchanged");
        F::require(f.done==1 && worker.starts==1 && worker.selected==1 &&
                   account.data().starts==1 && account.data().owner_tickets==1 &&
                   !clock.eligible && f.sweep().units,"one charged start outside c");
        F::require(account.data().owner_exact &&
                   account.data().shards.at(op.shard).exact==account.data().owner_exact &&
                   !account.data().censored,"C2 retained the complete executing-shard charge");
        const bool cold = loop.owner_late(op) && !worker.accepted && worker.discarded==1;
        std::printf("%s allocation=%u starts=%lu selected=%lu accepted=%lu censored=%lu eligible=%lu\n",
                    cold?"ok":"FAIL",allocation,worker.starts,worker.selected,worker.accepted,
                    worker.discarded,clock.eligible);
        F::require(f.client.rob().drain([](Op& done) {
            F::require(std::string_view(done.reply.data(),done.reply.size())=="$-1\r\n","GET response");
        })==1,"ordered fallback");
        for (unsigned i=0; i<count; ++i) {
            F::require(held.entry(0).task.op_id==i && held.first(&peer)==held.head,"FIFO");
            loop.held_admit_one<false>(0,r7::HeldAdmissions);
            F::require(rob.drain([](Op&){})==1,"one predecessor");
        }
        F::require(f.done==1+count && !held.size,"all retired exactly once");
        return cold;
    }
};
}
int main() {
    using namespace tomo;
    FusedDrainTest::require(command_registry_init(false),"registry");
    const bool queue = CoreConcurrencyTest::run(1);
    const bool members = CoreConcurrencyTest::run(2);
    return !queue || !members;
}
