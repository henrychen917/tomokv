// Drive the physical owner with a second connection's real GET in its inbox.
// A gather costs next to nothing here, so every turn is due and slices are short. How many fit into a
// turn is up to the host; what must hold is who goes on, and when a turn ends.
#define main s2_native_main
#include "v13_s2_native.cc"
#undef main
namespace tomo {
struct CoreConcurrencyTest {
    using F = FusedDrainTest;
    F f;
    Client peer{-1};
    bool ordered;
    unsigned arrives_in = 0;  // looks at the inbox until the GET is there; 0: none comes
    inline static CoreConcurrencyTest* current;
    explicit CoreConcurrencyTest(bool reorder) : f(reorder),ordered(reorder) {
        peer.set_id(2);
        peer.set_ifid_thread(0);
        peer.set_wb_slot(f.loop.self_->assign_wb_slot(&peer));
        current = this;
        f.sweep().cost.seed(1,0);
    }
    void post_get() {
        auto& rob = peer.rob();
        auto* op = rob.acquire<false>();
        F::require(op,"peer slot");
        f.init(*op,"GET");
        op->state.store(OpState::Issued);
        Task task{&peer,rob.dispatch_id(),op->shard,nullptr};
        rob.publish();
        auto* owner = f.loop.self_;
        F::require(owner->post_task_quiet(0,task,owner->sig()),"GET post");
        owner->flush_task_notify(0,f.loop.ring_,owner->sig());
        F::require(owner->long_yield_inbound_ready(),"GET actually queued");
    }
    static bool ready(void*) {
        if (current->arrives_in && !--current->arrives_in) current->post_get();
        return current->f.loop.self_->long_yield_inbound_ready();
    }
    void drain() {
        auto& loop = f.loop;
        loop.self_->flush_task_notify(0,loop.ring_,loop.self_->sig());
        F::require((ordered ? loop.r7_drain_tasks<>() : loop.drain_tasks<>())==1,"owner drain");
    }
    void get_done(std::string_view expected) {
        drain();
        F::require(peer.rob().drain([&](Op& op) {
            F::require(std::string_view(op.reply.data(),op.reply.size())==expected,"GET bytes");
        })==1,"peer terminal before continuations");
    }
    unsigned turn() {
        const auto before = f.worker().slices;
        auto& loop = f.loop;
        if (ordered) {
            // An even account, and anything owed is worth a slice (LongYieldAccount).
            f.sweep().cost.seed(1,0);
            loop.long_yield_idle_ = false;
            loop.long_yield_account_ = {};
            loop.long_yield_account_.owed = 1;
            loop.held_owner_service(ready);
        }
        else loop.long_yield_owner_service(ready);
        return f.worker().slices-before;
    }
    bool exercise(bool slow, unsigned depth) {
        auto& loop = f.loop;
        auto& worker = f.worker();
        slices::targets[slices::Bits] = {};
        Op put, bitcount, get;
        f.init(put,"SET");
        // Longer than any turn that the host may give to one command here.
        const std::string value(size_t{F::B}*F::B*kRobWindow*loop.long_yield_limit_,'x');
        F::require(put.push_arg(Slice(value)),"payload");
        put.spec->handler(f.srv->shard(f.shard()),put);
        f.init(bitcount,"BITCOUNT");
        if (slow) f.prove(0,bitcount);
        else f.train(0,bitcount,false);
        F::require(loop.owner_late(bitcount)==slow,"ordinary history");
        for (unsigned i=0; i<depth; ++i) {
            f.post("BITCOUNT");
            drain();
            // A long read never begins inside a sweep of the ordered engine.
            if (ordered && f.srv->held_owner(0)->size) loop.held_admit_unit(loop.held_clock());
        }
        auto& list = loop.long_yield_pending_;
        F::require(!f.done && list && list->size()==depth,"captured commands");
        for (auto& p : *list) F::require(!p.pos,"a long command takes its place and begins in its turn");
        std::string saved;
        saved.swap(f.key);
        f.fresh_key();
        F::require(f.key!=saved,"disjoint peer");
        f.init(get,"GET");
        f.train(0,get,false);
        post_get();
        loop.long_yield_idle_ = false;
        const auto busy = turn();
        if (f.done) {
            loop.long_yield_rotation(true);
            f.client.rob().drain([](Op&){});
            return false;  // the host gave this turn the time of the whole work. Reroll the state.
        }
        F::require(busy && ready(nullptr) && list->front().task.op_id==0 &&
                   (depth==1 || !list->back().pos),
                   "a turn beside a waiting peer ends, and it was for one command");
        get_done("$-1\r\n");
        F::require(f.done==1 && !ready(nullptr),"quiet after GET");
        // Nobody waits: the service goes on piece by piece and looks after each. The GET comes at the third look.
        arrives_in = 3;
        const auto quiet = turn();
        if (std::exchange(arrives_in,0) || f.done!=1) {
            loop.long_yield_rotation(true);
            f.client.rob().drain([](Op&){});
            return false; // the host left the service no time for three looks. Reroll the whole state.
        }
        F::require(quiet && ready(nullptr),"an arrival ends the quiet service");
        get_done("$-1\r\n");
        F::require(f.done==2,"two peer completions");
        F::require(list->front().task.op_id==0,"of many alike the first is finished first");
        unsigned turns=0;
        while (f.done<depth+2 && ++turns<=depth*value.size()/loop.long_yield_limit_)
            F::require(turn()>0 || f.done==depth+2,"progress without input");
        F::require(f.done==depth+2 && f.client.rob().drain([&](Op& op) {
            const auto expected = ":"+std::to_string(value.size()*4)+"\r\n";
            F::require(std::string_view(op.reply.data(),op.reply.size())==expected,"BITCOUNT bytes");
        })==depth,"complete captured prefix once");
        loop.long_yield_rotation(true);
        std::printf("ok peer slow=%d depth=%u busy=1 spare_turn=%u peer_replies=2 resumes=%lu\n",
                    slow,depth,quiet,worker.slices);
        return true;
    }
    static void run() {
        for (bool ordered : {false,true}) for (bool slow : {false,true})
            for (unsigned depth : {1u,F::B}) {
                unsigned attempt = 0;
                while (!CoreConcurrencyTest(ordered).exercise(slow,depth))
                    F::require(++attempt<F::B,"spare beat never observed");
            }
    }
};
}
int main() {
    tomo::FusedDrainTest::require(tomo::command_registry_init(false),"registry");
    tomo::CoreConcurrencyTest::run();
}
