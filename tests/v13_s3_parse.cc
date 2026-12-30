// Exercise the real R7 parser, D-W2 owner-slot publication and plain hold.
#define main dw2_main
#include "v13_d_w2_unit.cc"
#undef main

namespace tomo {
struct NetcmdRegression {
    static void release(CoreConcurrencyTest& f) {
        auto& rob = f.r;
        if (!rob.plain_hold().live()) return;  // nobody read behind an unfinished command
        f.io.scatter_pool_.plain_hold_retire(f.server,rob.plain_hold(),rob.flush_id(),
                                             rob.quiesced(),0);
        require(!rob.plain_hold().live(),"released hold");
    }
};
struct FusedDrainTest {
    using F = CoreConcurrencyTest;
    static void first(F& f) {
        auto& q = *f.server.held_owner(0);
        auto& loop = f.ex;
        auto& clock = f.server.fused_drain_budget(0).sweep->cost;
        clock.seed(1'000'000'000,0);
        f.parse(frame({"LPOS",f.keys[0],"needle"}));
        require(f.r.in_flight()==1,"first read published");
        auto& op = f.r.at(0);
        auto* model = f.server.reorder_learning();
        const auto t = clock.threshold();
        for (unsigned i=0; i<2; ++i)
            loop.complete_sample({t,model->generation(),t,cost::shape(op),0,op.shard});
        require(loop.r7_drain_tasks<>(true)==1 && q.size==1,"held predecessor");
        // With nothing in flight before it, a read needs no registration, however long it waits: who reads
        // behind it registers, and that keeps every version from this one's cut on.
        expect(op.has_read_cut() && !f.r.plain_hold().live() && op.state.load()!=OpState::Done,
               "the first held read has its cut and no registration");
    }
    static void local() {
        auto owner = std::make_unique<F>(true,true);
        auto& f = *owner;
        first(f);
        const auto cut = f.r.at(0).read_cut(0);
        f.parse(frame({"GET",f.keys[0]})+frame({"GET",f.keys[1]}));
        expect(f.r.in_flight()==3 && !f.r.pending_read_local(1) && f.r.pending_read_local(2),
               "same key routes to owner, disjoint GET stays local");
        auto& get = f.r.at(1);
        const auto t = f.server.fused_drain_budget(0).sweep->cost.threshold();
        f.ex.complete_sample({t,f.server.reorder_learning()->generation(),0,
                              cost::shape(get),0,get.shard});
        require(!f.ex.owner_late(get),"fast follower");
        f.ex.r7_drain_tasks<>(true);
        f.ex.drain_local_reads();
        require(!f.server.held_owner(0)->size,"dependency released");
        require(f.r.at(0).read_cut(0)==cut && f.r.plain_hold().live(),"original cut");
        expect(f.r.drain([](Op&) {})==3,
               "unchanged predecessor stamp and terminal prefix");
        NetcmdRegression::release(f);
    }
    static bool finished(F& f, uint64_t id) { return f.r.at(id).state.load() == OpState::Done; }
    // Behind a held read of keys[0]: the parser posts the command at once, and the owner runs the held
    // read first if both name a key.
    static void follower(std::string verb, bool meets) {
        auto owner = std::make_unique<F>(false,true);
        auto& f = *owner;
        // A multi-key read can pass the held read when the ROB records that no writes are open.
        require(f.r.start_open_writes(f.server.atomic_commit_drawn()),"track open writes");
        first(f);
        const auto a = f.keys[meets ? 0 : 2], b = f.keys[1];
        f.parse(frame(verb=="MSET" ? std::vector<std::string>{verb,a,"1",b,"2"}
                                   : std::vector<std::string>{verb,a,b}));
        expect(f.r.in_flight()==2 && f.client.rpos()==f.client.rlen(), verb+" does not wait in the parser");
        require(f.ex.r7_drain_tasks<>(true)==1,"follower admitted");
        expect(finished(f,1) && finished(f,0)==meets && f.server.held_owner(0)->size==unsigned(!meets),
               verb+(meets ? " runs behind the held read of its key" : " passes the held read of another key"));
        f.ex.held_admit_all(r7::BarrierAdmissions,&f.client);
        std::string wire;
        require(f.r.drain([&](Op& op) { op_materialise_code(op); wire.append(op.reply.data(),op.reply.size()); })==2,"both retire");
        // Behind the MSET the list command would find a string.
        expect(wire.starts_with("$-1\r\n"), verb+": the held read saw the state before it");
        NetcmdRegression::release(f);
    }
    // What may touch any key waits for everything before it, with and without reordering.
    static void barrier(std::string verb) {
        auto owner = std::make_unique<F>(false,true);
        auto& f = *owner;
        first(f);
        std::vector<std::string> args{verb};
        if (verb=="EVAL") args={verb,"return 1","0"};
        std::string suffix = frame(args);
        f.parse(suffix);
        expect(f.r.in_flight()==1 && f.client.frame_size()==suffix.size() &&
               !std::memcmp(f.client.frame_data(), suffix.data(), suffix.size()),
               verb+" frame intact before owner completion");
        f.ex.held_admit_all(r7::BarrierAdmissions,&f.client);
        require(f.r.drain([](Op&) {})==1,"forced admission");
        NetcmdRegression::release(f);
    }
    static void sliced() {
        auto owner = std::make_unique<F>(false,false);
        auto& f = *owner;
        f.parse(frame({"SET",f.keys[0],std::string(4096,'x')}));
        require(f.finish()=="+OK\r\n","BITCOUNT data");
        f.client.reset_rbuf_at_quiescence();
        f.parse(frame({"BITCOUNT",f.keys[0]}));
        const auto id = f.r.flush_id();
        require(f.r.in_flight()==1 && f.r.at(id).has_read_cut(),"single read stamp");
        auto cut = f.r.at(id).read_cut(0);
        f.ex.drain_tasks(true);
        require(f.ex.long_yield_pending_ && !f.ex.long_yield_pending_->empty(),"pending first copy");
        unsigned steps=0;
        while (f.r.at(id).state.load()!=OpState::Done && steps<4096) {
            require(f.r.plain_hold().live() && f.r.at(id).read_cut(0)==cut,"registration across slices");
            require(f.ex.long_yield_rotation(false,true)==1,"resumption");
            ++steps;
        }
        expect(steps && f.r.drain([](Op&) {})==1,"yielding read retains the original floor");
        NetcmdRegression::release(f);
        f.ex.long_yield_rotation(true);
    }
};
}
int main() {
    using namespace tomo;
    std::setvbuf(stdout,nullptr,_IONBF,0);
    require(command_registry_init(false),"registry");
    FusedDrainTest::local();
    for (auto verb : {"MGET","MSET","DEL"})
        for (bool meets : {false,true}) FusedDrainTest::follower(verb,meets);
    for (auto verb : {"EVAL","EXEC"}) FusedDrainTest::barrier(verb);
    FusedDrainTest::sliced();
    return failures!=0;
}
