// Run real fragment dispatch on two logical owners. No network, worker loops,
// data races or measurement load. The native fixture owns the ring and ROB.
#define main s2_native_main
#include "v13_s2_native.cc"
#undef main

namespace tomo {
struct CoreConcurrencyTest {
    static void exercise(bool reorder) {
        FusedDrainTest f(reorder);
        const auto require = FusedDrainTest::require;
        auto& srv = *f.srv;
        auto& c = f.client;
        auto& rob = c.rob();
        ExLoop peer;
        peer.srv_ = &srv;
        peer.self_ = &srv.thread(1);
        require(peer.self_->init_task_inbox_local_fused(),"second owner");
        require(peer.ring_.init(kInboxSlots),"second mailbox");
        peer.refresh_live_config();
        srv.fused_drain_budget(1).sweep->cost = f.sweep().cost;
        ExLoop* owners[] = {&f.loop,&peer};
        std::string keys[2];
        int32_t shards[2] = {-1,-1};
        // Fill each store. Use valid local keys and
        // verify the read results independently of the scheduling assertions.
        constexpr unsigned kKeys = 1024;
        for (unsigned id = 0; id < 2; ++id) {
            for (unsigned s = 0; s < srv.cfg().shards; ++s)
                if (srv.worker_of_shard(s) == id) { shards[id] = s; break; }
            require(shards[id] >= 0,"owned shard");
            auto& sh = srv.shard(shards[id]);
            auto& store = sh.store();
            unsigned inserted = 0;
            for (unsigned i = 0; inserted < kKeys &&
                 i < kKeys*kInboxSlots; ++i) {
                auto key = "s2-weave-" + std::to_string(i);
                const auto hash = FlatStore::hash_key(Slice(key));
                if (srv.router().shard_of(hash) != shards[id]) continue;
                if (!inserted) keys[id] = key;
                require(store.insert(hash,store.make_set_string(Slice(key),id ? Slice("b") : Slice("a"))) ==
                        FlatStore::InsertResult::Inserted,"insert");
                ++inserted;
            }
            sh.publish_size();
            require(sh.published_size() >= kKeys,"visible keys");
        }
        const auto id = rob.dispatch_id();
        auto* op = rob.acquire<false>();
        require(op && op->push_arg(Slice("MGET")) && op->push_arg(Slice(keys[0])) &&
                op->push_arg(Slice(keys[1])),"two-key read");
        op->spec = command_lookup(op->arg(0));
        require(op->spec && !cost::mandatory(*op->spec),"ordinary fragment");
        op->state.store(OpState::Issued);
        ScatterArenaPool pool;
        ScatterDispatch dispatch;
        require(xshard_prepare(srv,*op,pool,0,c.id(),dispatch,false,&c) ==
                ScatterPrepare::Ready && dispatch.nshards == 2,"two fragments");
        op->attach_scatter_state(dispatch.state);
        f.train(0,*op,false);
        f.train(1,*op,false);
        wblat::Binding bind(srv.wb_group_thread(0));
        wblat::prepare(*op);
        wblat::command(*op,*op->spec);
        for (auto owner : {0u,1u}) wblat::route(c,*op,id,owner,true);
        require(op->wb_class == wblat::Multi,"both initially ordinary");
        rob.publish();
        wblat::form(c,id);
        // A draw on a different command with the same shape has protected
        // this fragment after IO classified it. Test both directions.
        const unsigned expensive = reorder ? 0 : 1;
        f.prove(expensive,*op);
        require(xshard_wb_queued(*op,1,0) && xshard_wb_queued(*op,2,0),
                "both fragments outstanding");
        for (auto owner : {1u,0u}) {
            auto& loop = *owners[owner];
            command_set_local_context(nullptr,loop.self_);
            auto& budget = *srv.fused_drain_budget(owner).sweep;
            Task task{&c,id,shards[owner],dispatch.state};
            const bool isolated = ExLoop::RoundHooks{loop,budget,false}.single(&task);
            require(isolated == (expensive == owner),"gather uses this owner");
            auto before = f.worker(owner).starts;
            loop.exec_batch_prefetched(&task,1);
            require(f.worker(owner).starts == before+1 && budget.cost.eligible == 1,
                    "one start and completion on the executing owner");
            require(!xshard_wb_queued(*op,1ull<<owner,0),"completed fragment pruned");
            if (owner) require(xshard_wb_queued(*op,1,0) && op->state.load() != OpState::Done,
                               "other fragment remains queued");
        }
        require(op->state.load() == OpState::Done && f.done == 1,"one completion");
        xshard_retire(srv,srv.thread(0),f.loop.ring_,c,*op,pool,0,nullptr,nullptr,nullptr);
        require(rob.drain([&](Op& reply) {
            require(std::string_view(reply.reply.data(),reply.reply.size()) ==
                    "*2\r\n$1\r\na\r\n$1\r\nb\r\n","reply order");
        }) == 1,"retire once");
        pool.reap_deferred();
        std::puts("ok owner gather, weave, completion and ordered two-shard MGET");
    }
};
}
int main() {
    tomo::FusedDrainTest::require(tomo::command_registry_init(false),"registry");
    for (bool reorder : {false,true}) tomo::CoreConcurrencyTest::exercise(reorder);
}
