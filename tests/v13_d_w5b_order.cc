// The next client must observe an accepted access even before a wake is serviced.
// Use both a direct registered handler and the ordinary owner dispatch path.
#define main existing_native_main
#include "v13_d_w5_native.cc"
#undef main

namespace tomo {
struct CoreConcurrencyTest : FusedDrainTest {
    int run() {
        setup();
        const auto name = foreign_key('a'), second = foreign_key('b'), missing = foreign_key('m');
        const Slice a(name), b(second);
        const auto h = FlatStore::hash_key(a);
        const auto sid = srv_->router().shard_of(h);
        auto& shard = srv_->shard(sid);
        auto& store = shard.store();
        changed_hash = FlatStore::hash_key(b);
        changing = &srv_->shard(srv_->router().shard_of(changed_hash)).store();
        for (auto* s : {&store,changing}) {
            s->set_cached_now_ms(1000);
            check(s->configure_maxmemory(true,SIZE_MAX,MaxmemoryPolicy::AllKeysLfu,1), "LFU");
        }
        auto* value = kvobj_new_int(a,1);
        auto* other_value = kvobj_new_int(b,2);
        check(value && other_value && store.insert(h,value) == FlatStore::InsertResult::Inserted &&
              changing->insert(changed_hash,other_value) == FlatStore::InsertResult::Inserted, "insert");
        store.set_cached_now_ms(4000);
        const auto seed = store.random_state_, other_seed = changing->random_state_;
        const auto flags = value->read_local_flags(), other_flags = other_value->read_local_flags();
        auto quiet = [&] {
            return store.eviction_score(value) == 5 && changing->eviction_score(other_value) == 5 &&
                   value->read_local_flags() == flags && other_value->read_local_flags() == other_flags &&
                   value->eviction_meta() == 5 &&
                   store.random_state_ == seed && changing->random_state_ == other_seed;
        };
        check(quiet(), "known idle and score");
        ExLoop reader;
        reader.srv_ = srv_;
        reader.self_ = &server->thread(1);
        reader.cached_now_ms_ = 3000;
        reader.maxmemory_enabled_ = true;
        reader.foreign_touch_policy_ = ExLoop::kForeignTouchLfu;
        auto& stats = reader.self_->read_local_stats();
        const auto draw = reader.foreign_touch_random_;
        auto* log = srv_->local_access_log(reader.self_->id(), SIZE_MAX);
        check(log && !log->committed.next.load() && !stats.hits && !stats.mget_local_hits &&
              !stats.keyspace_hits && !stats.keyspace_misses, "clean reader state");
        auto prepare = [&](Op& op, Slice tail) {
            for (auto arg : {Slice("MGET"),a,tail}) check(op.push_arg(arg), "read argument");
            op.spec = command_lookup(op.cmd_name());
            check(op.spec, "MGET lookup");
        };
        Op reject;
        prepare(reject,b);
        ExLoop::test_local_read_copied_ = [] {
            ++invalidations;
            auto change = changing->foreign_read_key_guard(changed_hash);
        };
        const auto reason = reader.strict_local_read(reject);
        ExLoop::test_local_read_copied_ = nullptr;
        check(invalidations == 1 && reason == ReadLocalFallbackReason::Generation &&
              !reject.reply.size(), "exactly one late decline");
        expect(quiet() && reader.foreign_touch_random_ == draw && !stats.hits &&
               !stats.mget_local_hits && !stats.keyspace_hits && !stats.keyspace_misses &&
               !log->committed.next.load() && !srv_->drain_local_access(0),
               "strict last-copy refusal leaves both scores, idle, flags, draws, stats and cursor unchanged");

        Client no_touch(-1);
        no_touch.set_no_touch(true);
        Op suppressed;
        suppressed.reset(no_touch.op_route_flags());
        prepare(suppressed,Slice(missing));
        check(suppressed.no_touch() && reader.strict_local_read(suppressed) ==
              ReadLocalFallbackReason::None, "NO-TOUCH accepted");
        expect(srv_->climon_no_touch_ops() == 1 && !log->committed.next.load() &&
               !srv_->drain_local_access(0) && quiet() && reader.foreign_touch_random_ == draw,
               "NO-TOUCH hit with a miss is counted by its reader, without a report");

        Op accepted;
        prepare(accepted,Slice(missing));
        check(reader.strict_local_read(accepted) == ReadLocalFallbackReason::None &&
              std::string_view(accepted.reply.data(),accepted.reply.size()) == "*2\r\n$1\r\n1\r\n$-1\r\n",
              "accepted hit and miss");
        expect(quiet() && reader.foreign_touch_random_ == draw && stats.hits == 2 &&
               stats.keyspace_hits == 2 && stats.keyspace_misses == 2 && stats.mget_local_hits == 2 &&
               log->committed.next.load() == 1 && srv_->local_access_pending(0),
               "only accepted commands increment reader statistics and publish");
        auto object = [&](Op& op) {
            for (auto arg : {Slice("OBJECT"),Slice("FREQ"),a}) check(op.push_arg(arg), "OBJECT arg");
            op.spec = command_lookup(op.cmd_name());
            check(op.spec, "OBJECT lookup");
            op.hash = h;
            op.shard = sid;
        };
        Op bypass;
        object(bypass);
        bypass.spec->handler(shard,bypass);
        check(std::string_view(bypass.reply.data(),bypass.reply.size()) == ":5\r\n" && quiet(),
              "missing drain must expose old score");
        ExLoop owner;
        owner.srv_ = srv_;
        owner.self_ = self_;
        owner.cached_now_ms_ = 4000;
        owner.maxmemory_enabled_ = true;
        const bool epoll = g_ring_epoll_mode;
        g_ring_epoll_mode = true;
        check(owner.ring_.init(srv_->nthreads()), "eventfd-only owner mailbox");
        g_ring_epoll_mode = epoll;
        owner.read_local_.impl = std::make_unique<ReadLocalExImpl>();
        Client observer(-1);
        observer.set_id(1);
        observer.set_ifid_thread(0);
        observer.set_wb_slot(self_->assign_wb_slot(&observer));
        auto* lookup = observer.rob().acquire<false>();
        check(lookup, "observer ROB");
        object(*lookup);
        lookup->state.store(OpState::Issued);
        observer.rob().publish();
        unsigned completions = 0;
        owner.bind_fused_completion(&completions, [](void* p, Client*) { ++*static_cast<unsigned*>(p); });
        check(owner.execute({&observer,0,sid,nullptr}) && completions == 1, "other client dispatch");
        auto expected = seed;
        expected ^= expected >> 12;
        expected ^= expected << 25;
        expected ^= expected >> 27;
        expect(std::string_view(lookup->reply.data(),lookup->reply.size()) == ":6\r\n" &&
               store.eviction_score(value) == 6 && value->eviction_meta() == 6 &&
               value->read_local_flags() == ((flags & KvObjFlags::LayoutMask) | (6 << 3)) &&
               store.random_state_ == expected &&
               !srv_->local_access_pending(0) && !srv_->drain_local_access(0),
               "owner OBJECT sees the trial before wake, bypass saw 5 and dispatch sees 6");
        queue.drain_shutdown();
        other.drain_shutdown();
        command_set_local_context(nullptr,nullptr);
        command_bind_server(nullptr);
        return failures != 0;
    }
};
}
int main() {
    setbuf(stdout,nullptr);
    tomo::FusedDrainTest::check(tomo::command_registry_init(false,true,true),"registry");
    return tomo::CoreConcurrencyTest().run();
}
