// Exercise the E8 stationary-owner schedule through real accepted GETs.
// Keep the owner stopped until the reader has released its QSBR pin and
// published the reply. A capture-only helper would miss a foreign commit.
#define main inherited_d_w5_main
#include "v13_d_w5_native.cc"
#undef main

namespace tomo {
struct CoreConcurrencyTest : FusedDrainTest {
    using Policy = MaxmemoryPolicy;
    static constexpr int64_t tick = 256000;  // after which the owner asks for a use again
    int64_t start = 20 * tick;               // time does not go back from one policy to the next

    void policy(Policy policy, bool immediate) {
        start += 10 * tick;
        const auto name = foreign_key('i');
        const Slice key(name);
        const auto h = FlatStore::hash_key(key);
        const auto sid = srv_->router().shard_of(h);
        auto& shard = srv_->shard(sid);
        auto& store = shard.store();
        check(srv_->worker_of_shard(sid) == 0 &&
              store.configure_maxmemory(true, SIZE_MAX, policy, 1), "stationary owner");
        shard.set_cached_now_ms(start);
        auto* value = kvobj_new_string(key, Slice("v"), INT64_MAX);
        check(value && store.insert(h, value) == FlatStore::InsertResult::Inserted, "volatile value");
        const auto flags = value->read_local_flags();
        const auto initial = store.eviction_score(value);
        const auto seed = store.random_state_;
        const bool lfu = maxmemory_policy_is_lfu(policy);
        shard.set_cached_now_ms(start + tick + 1000);
        const auto idle = store.object_idle_seconds(value);
        check((lfu ? initial == 5 : idle >= 256) &&
              !srv_->local_access_pending(0), "known owner score and time");

        std::thread foreign([&] {
            ExLoop reader;
            reader.srv_ = srv_;
            reader.self_ = &srv_->thread(1);
            command_set_local_context(nullptr, reader.self_);
            reader.read_local_.impl = std::make_unique<ReadLocalExImpl>();
            reader.maxmemory_enabled_ = true;
            reader.foreign_touch_policy_ = local_touch_policy(policy);
            reader.cached_now_ms_ = start + tick;
            const auto draw = reader.foreign_touch_random_;
            const auto hits = reader.self_->read_local_stats().hits;
            auto prepare = [&](Op& op) {
                check(op.push_arg(Slice("GET")) && op.push_arg(key), "GET args");
                op.spec = command_lookup(op.cmd_name());
                op.hash = h;
                op.shard = sid;
            };
            auto reply = [](Op& op) {
                check(std::string_view(op.reply.data(), op.reply.size()) == "$1\r\nv\r\n",
                      "GET returned the seeded bytes");
            };
#if !TOMO_STRICT_BUILD
            if (immediate) {
                Op op;
                prepare(op);
                check(reader.strict_local_read(op) == ReadLocalFallbackReason::None, "inline hit");
                reply(op);
            } else
#endif
            {
                auto& lane = reader.read_local_impl();
                lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(kInboxSlots);
                lane.lane_fallbacks = std::make_unique<ReadLocalFallbackReason[]>(kInboxSlots);
                unsigned done = 0;
                reader.bind_fused_completion(&done, [](void* p, Client*) { ++*static_cast<unsigned*>(p); });
                Client client(-1);
                client.set_id(1);
                client.set_ifid_thread(1);
                auto& rob = client.rob();
                auto* op = rob.acquire_read_local();
                check(op, "GET slot");
                prepare(*op);
                op->mark_read_local();
                op->state.store(OpState::Issued, std::memory_order_release);
                const auto id = rob.dispatch_id();
                rob.mark_current_read_local_hash(id, h);
                rob.publish();
                reader.enqueue_local_read(&client, id, 1);
                check(reader.drain_local_reads_bounded(1) == 1 && done == 1 &&
                      rob.drain(reply) == 1 && !lane.lane_count, "lane hit and one Done");
            }
            check(reader.self_->read_local_stats().hits == hits + 1 &&
                  reader.foreign_touch_random_ == draw &&
                  ThreadCtx::read_local_publication_parked(reader.self_->read_local_publication()),
                  "accepted GET without reader draw or surviving pin");
            command_set_local_context(nullptr, nullptr);
        });
        foreign.join();
        const bool pristine = value->read_local_flags() == flags && store.eviction_score(value) == initial &&
                              store.object_idle_seconds(value) == idle && store.random_state_ == seed;
        check(srv_->local_access_pending(0) && srv_->reserve_shard_capacity(1, 1) &&
              !srv_->transfer_shard_quiesced(sid, 0, 1) &&
              !srv_->transfer_bucket_range_quiesced(shard.bucket_begin(), shard.bucket_end(), 0, 1) &&
              srv_->worker_of_shard(sid) == 0, "both handoffs refuse an outstanding hit");
        check(srv_->drain_local_access(0) == 1 && !srv_->drain_local_access(0) &&
              !srv_->local_access_pending(0), "one owner application and acknowledgement");
        auto next = seed;
        if (lfu) { next ^= next >> 12; next ^= next << 25; next ^= next >> 27; }
        const bool applied = (value->read_local_flags() & KvObjFlags::LayoutMask) == (flags & KvObjFlags::LayoutMask) &&
                             (lfu ? store.eviction_score(value) == 6 : store.object_idle_seconds(value) <= 1) &&
                             store.random_state_ == next;
        std::string label = std::string(maxmemory_policy_name(policy)) +
                            (immediate ? " inline" : " lane") + " GET owner-only metadata";
        expect(pristine && applied, label.c_str());
        check(store.erase(h, key) && queue.drain_ready() == 1 && queue.empty(), "fresh next trial");
    }

    int run() {
        setup();
        for (auto p : {Policy::NoEviction, Policy::AllKeysRandom, Policy::VolatileRandom,
                       Policy::VolatileTtl, Policy::AllKeysLru, Policy::VolatileLru,
                       Policy::AllKeysLfu, Policy::VolatileLfu}) {
            policy(p, false);
#if !TOMO_STRICT_BUILD
            policy(p, true);
#endif
        }
        queue.drain_shutdown();
        other.drain_shutdown();
        command_set_local_context(nullptr, nullptr);
        command_bind_server(nullptr);
        return failures != 0;
    }
};
} // namespace tomo

int main() {
    setbuf(stdout, nullptr);
    tomo::FusedDrainTest::check(tomo::command_registry_init(false, true, true), "registry");
    return tomo::CoreConcurrencyTest().run();
}
