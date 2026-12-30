// In-memory store, command registry, real grace scan and IO publication sites.
// No listener, reactor or scheduler. Synchronize reader lifetime explicitly.
#include "src/core/ex_loop.h"
#include <barrier>
#include <chrono>
#include <thread>

namespace tomo {
struct FusedDrainTest {
    static void check(bool ok, const char* reason) {
        if (!ok) { std::fprintf(stderr, "FAIL fixture %s\n", reason); std::abort(); }
    }
    unsigned failures = 0;
    void expect(bool ok, const char* name) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", name);
        failures += !ok;
    }
    std::unique_ptr<Server> server = std::make_unique<Server>();
    Server* srv_ = server.get();
    ThreadCtx* self_ = nullptr;
    ReadLocalDeferredQueue queue, other;
    static constexpr bool Fused = true;
    void enter() {
        // As in src/core/io_loop.h:
        self_->publish_read_local_quiescent(srv_->read_local_epoch());
        self_->set_read_local_lane_active(true);
        // (tests/source_excerpts.py compares)
    }
    void leave() {
        // As in src/core/io_loop.h:
        if constexpr (Fused) {
            // The read loop is over for this tenure. Teardown may take longer than another
            // owner's bounded retire queue can tolerate, but it performs no foreign store probe.
            if (srv_->read_local_enabled()) {
                self_->set_read_local_lane_active(false);
                self_->publish_read_local_parked(srv_->read_local_epoch());
            }
        }
        // (tests/source_excerpts.py compares)
    }
    void wake() {
        // As in src/core/io_loop.h:
        if constexpr (Fused) {
            // Wake itself acquires no foreign pointers. The first capture
            // performs the SC resume and sampling sequence, even in strict v1.
            if (__builtin_expect(srv_->read_local_enabled(), false))
                self_->require_read_local_quiescent();
        }
        // (tests/source_excerpts.py compares)
    }
    void setup() {
        cpu_set_t affinity;
        check(!sched_getaffinity(0, sizeof affinity, &affinity), "affinity");
        std::string cpus;
        unsigned count = 0;
        for (int i = 0; i < CPU_SETSIZE && count < 8; ++i) {
            if (!CPU_ISSET(i,&affinity)) continue;
            if (count++) cpus += '+';
            cpus += std::to_string(i);
        }
        check(count == 8 && server->topo_.declare(cpus.c_str()) &&
              server->placement_.build_fused(server->topo_,nullptr), "eight fused workers");
        Config cfg;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.strict_order = kStrictBuild;
        cfg.read_local = 1;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.shards = 16;
        cfg.slowlog_log_slower_than = -1;
        cfg.save.clear();
        check(server->init(cfg), "in-memory fixture");
        command_bind_server(server.get());
        self_ = &server->thread(0);
        check(queue.init(srv_, self_) && other.init(srv_, &server->thread(1)), "retire queues");
        self_->bind_read_local_retire_sink(*queue.sink());
        server->thread(1).bind_read_local_retire_sink(*other.sink());
        for (int i = 0; i < 8; ++i)
            server->thread(i).publish_read_local_parked(srv_->read_local_epoch());
        for (auto* sh : self_->shards()) sh->store().configure_read_local(true, *queue.sink());
        for (auto* sh : server->thread(1).shards()) sh->store().configure_read_local(true, *other.sink());
        command_set_local_context(nullptr, self_);
    }
    // Every probe must name a store actually owned by worker 0. The key
    // length keeps the published word aligned in both database layouts.
    std::string foreign_key(char prefix) {
        for (uint32_t i = 0; i < kNumBuckets; ++i) {
            std::string key(sizeof(uint64_t), prefix);
            const auto suffix = std::to_string(i);
            check(suffix.size() < key.size(), "key suffix fits");
            key.replace(key.size() - suffix.size(), suffix.size(), suffix);
            auto sid = srv_->router().shard_of(FlatStore::hash_key(Slice(key)));
            if (srv_->worker_of_shard(sid) == self_->id()) return key;
        }
        check(false, "foreign placement");
        return {};
    }
    using Capture = ReadLocalScope;
    static void retire(ReadLocalDeferredQueue& q, unsigned& frees) {
        q.defer(&frees, new uint64_t(123), sizeof(uint64_t), [](void* p, void* v, size_t) {
            check(*static_cast<uint64_t*>(v) == 123, "retired payload");
            delete static_cast<uint64_t*>(v);
            ++*static_cast<unsigned*>(p);
        });
    }
    void progress() {
        unsigned frees = 0;
        std::barrier rendezvous(2);
        std::atomic<bool> finished{false};
        std::thread busy([&] {
            wake();
            rendezvous.arrive_and_wait();
            auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            do { srv_->thread(0).sig().ops++; } while (std::chrono::steady_clock::now() < end);
            finished.store(true);
        });
        rendezvous.arrive_and_wait();
        expect(ThreadCtx::read_local_publication_parked(self_->read_local_publication()),
               "wake stays quiescent");
        for (unsigned i = 0; i < 100000 && !finished.load(); ++i) {
            if (other.size() == other.kCapacity) break; // Avoid wedging a broken writer.
            retire(other, frees);
            other.drain_ready();
        }
        expect(frees == 100000 && !finished.load(), "100000 frees during one second of owner work");
        busy.join();
        self_->publish_read_local_parked(srv_->read_local_epoch());
        other.drain_ready();
        check(other.empty(), "wake cleanup");
    }
    static void bounds(ReadLocalDeferredQueue& q) {
        const auto& c = *q.sink()->block_cache;
        size_t bytes = 0;
        check(c.window == q.capacity(), "cache window follows capacity");
        for (unsigned i = 0; i < c.kClasses; ++i) {
            unsigned n = 0;
            for (auto* b = c.heads[i]; b; b = b->next) {
                check(++n <= 2 * q.capacity(), "per class ceiling");
                bytes += b->allocation;
            }
            check(n == c.class_nodes[i], "class chain");
        }
        size_t recent = 0;
        for (unsigned i = 0; i < c.window; ++i) recent += c.history[i];
        check(bytes == c.bytes.load() && bytes <= recent && bytes <= c.headroom &&
              recent == c.graced_bytes, "aggregate cache bound");
    }
    void extensions() {
        auto* cache = queue.sink()->block_cache;
        const auto name = foreign_key('e');
        const Slice key(name);
        const auto h = FlatStore::hash_key(key);
        auto& store = srv_->shard(srv_->router().shard_of(h)).store();
        std::string value(1024, 'A');
        auto replace = [&](unsigned i) {
            value[0] = char('A' + (i % 26));
            auto* object = kvobj_new_string(key, (i & 1) ? Slice(value) : Slice("inline"),
                                            -1, false, (i & 1) != 0);
            check(object && store.insert(h,object) == FlatStore::InsertResult::Inserted, "mixed replace");
        };
        replace(1);
        {
            Capture pin(server->thread(1), *srv_);
            const auto old = store.read_local_prefetch_capture(h,key);
            check(old.object && old.object->encoding() == Enc::Extern, "external capture");
            for (unsigned i = 0; i < queue.kCapacity * 2 + 1; ++i) {
                if (i && (i % queue.kCapacity == 0)) {
                    check(!queue.drain_ready() && queue.size() == i, "sealed full queue");
                    bounds(queue);
                }
                replace(i);
            }
            expect(queue.capacity() > 2 * queue.kCapacity && queue.pending_bytes() > queue.size() * 512 &&
                   !std::memcmp(old.object->str_data(), "BAAA", 4), "mixed records survive two growths");
            bounds(queue);
        }
        check(queue.drain_ready() == 2 * queue.kCapacity + 1, "reclaim all mixed records");
        bounds(queue);
        expect(queue.empty() && !queue.pending_bytes() && queue.capacity() == queue.kCapacity &&
               !cache->bytes.load(), "shrink releases reserve before shutdown");
    }
    void transfer() {
        const auto sid = self_->shards().front()->id();
        auto& store = srv_->shard(sid).store();
        std::string key;
        for (unsigned i = 0; i < kNumBuckets; ++i) {
            key = "moving-" + std::to_string(i);
            if (srv_->router().shard_of(FlatStore::hash_key(Slice(key))) == sid) break;
        }
        const auto hash = FlatStore::hash_key(Slice(key));
        check(srv_->router().shard_of(hash) == sid && srv_->worker_of_shard(sid) == 0, "source route");
        auto replace = [&](int v) {
            check(store.insert(hash,kvobj_new_int(Slice(key),v)) == FlatStore::InsertResult::Inserted,
                  "moving value");
        };
        replace(1);
        replace(2);
        check(queue.drain_ready() == 1 && queue.empty() && other.empty(), "source drained");
        bounds(queue);
        bool pending = false;
        srv_->owner_notify_pending_[1] = &pending;
        check(srv_->reserve_shard_capacity(1,1) && srv_->transfer_shard_quiesced(sid,0,1) && pending,
              "quiesced transfer");
        command_set_local_context(nullptr,&srv_->thread(1));
        replace(3);
        expect(queue.empty() && other.size() == 1 && other.drain_ready() == 1 &&
               store.find(hash,Slice(key))->int_value() == 3, "only destination queue after c1 transfer");
        bounds(queue);
        bounds(other);
        command_set_local_context(nullptr,self_);
        srv_->owner_notify_pending_[1] = nullptr;
        srv_->shard(sid).bind_notify_pending(nullptr);
    }
    void unarmed() {
        FlatStore store(64);
        Slice key("aligned1");
        auto h = FlatStore::hash_key(key);
        auto* object = kvobj_new_int(key, 1, INT64_MAX);
        check(object && store.insert(h,object) == FlatStore::InsertResult::Inserted, "unarmed object");
        expect(store.try_publish_int(h,object,2) == FlatStore::OverwriteResult::Updated &&
               store.set_expire(h,key,INT64_MAX-1) == FlatStore::TtlResult::Updated &&
               store.find(h,key) == object && object->int_value() == 2 &&
               object->expire_at_ms() == INT64_MAX-1, "unarmed word updates unchanged");
    }
    void prefix(ExLoop& loop, Slice a, Slice b) {
        loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
        auto& lane = loop.read_local_impl();
        lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(kInboxSlots);
        lane.lane_fallbacks = std::make_unique<ReadLocalFallbackReason[]>(kInboxSlots);
        Client client(-1);
        client.set_id(1);
        client.set_ifid_thread(1);
        client.set_wb_slot(loop.self_->assign_wb_slot(&client));
        for (Slice key : {b, a}) {
            auto& rob = client.rob();
            Op* op = rob.acquire_read_local();
            check(op && op->push_arg(Slice("GET")) && op->push_arg(key), "prefix arguments");
            op->spec = command_lookup(op->arg(0));
            op->hash = FlatStore::hash_key(key);
            op->shard = srv_->router().shard_of(op->hash);
            op->mark_read_local();
            op->state.store(OpState::Issued, std::memory_order_release);
            const auto id = rob.dispatch_id();
            rob.mark_current_read_local_hash(id, op->hash);
            rob.publish();
            loop.enqueue_local_read(&client,id,1);
        }
        bool stopped = false;
        loop.bind_read_local_demotion(&stopped, [](void* p, Client*, const uint64_t*,
                const ReadLocalFallbackReason* reasons, uint32_t, uint32_t&) {
            check(reasons[0] == ReadLocalFallbackReason::Expired, "prefix declined");
            *static_cast<bool*>(p) = true;
            return false;
        });
        loop.cached_now_ms_ = 2;
        const auto before = loop.foreign_touch_random_;
        check(!loop.drain_local_reads_bounded(2) && stopped, "stop before owner fallback");
        expect(loop.foreign_touch_random_ == before &&
               ThreadCtx::read_local_publication_parked(loop.self_->read_local_publication()),
               "no effect for valid GET after a declined prefix");
        Op get;
        check(get.push_arg(Slice("GET")) && get.push_arg(a), "inline GET");
        get.spec = command_lookup(get.cmd_name());
        get.hash = FlatStore::hash_key(get.arg(1));
        get.shard = srv_->router().shard_of(get.hash);
        expect(loop.strict_local_read(get) == ReadLocalFallbackReason::None &&
               std::string_view(get.reply.data(),get.reply.size()) == "$1\r\n1\r\n" &&
               ThreadCtx::read_local_publication_parked(loop.self_->read_local_publication()),
               "strict v1 reads inside the same scope");
    }
    void pressure() {
        unsigned frees = 0;
        bool grew = false;
        {
            Capture pin(server->thread(1), *srv_);
            for (unsigned i = 0; i < queue.kCapacity; ++i) retire(queue, frees);
            auto* sink = queue.sink();
            sink->defer_resize(sink->context, new ResizeRetirement,
                               static_cast<uint64_t*>(std::calloc(queue.kCapacity, sizeof(uint64_t))));
            const size_t debt = queue.pending_bytes();
            check(debt >= 2 * queue.kCapacity * sizeof(uint64_t), "resize counted");
            queue.set_credit(debt);
            expect(!queue.reserve_one(sizeof(uint64_t)) && queue.capacity() == queue.kCapacity,
                   "refuse uncharged growth before mutation");
            bounds(queue);
            queue.set_credit(SIZE_MAX);
            grew = sink->available(sink->context);
            if (grew) retire(queue, frees);
            expect(grew, "preflight grows a full pinned ring");
            expect(!queue.drain_ready() && !frees && queue.resize_pending(), "held object and table");
        }
        queue.drain_ready();
        bounds(queue);
        expect(frees == queue.kCapacity + unsigned(grew) && queue.empty(), "release drains both queues");
    }
    void words() {
        const auto name = foreign_key('i');
        const Slice key(name);
        auto h = FlatStore::hash_key(key);
        auto& shard = srv_->shard(srv_->router().shard_of(h));
        auto& store = shard.store();
        auto* old = kvobj_new_int(key, 17, INT64_MAX);
        check(old && old->int_word_aligned() && store.insert(h,old) == FlatStore::InsertResult::Inserted,
              "aligned KV");
        std::barrier sync(2);
        bool old_int = false, old_ttl = false;
        std::thread reader([&] {
            Capture pin(server->thread(1), *srv_);
            const auto first = store.read_local_prefetch_capture(h, key);
            check(first.object == old, "foreign integer capture");
            const auto flags = first.object->read_local_flags();
            sync.arrive_and_wait();
            sync.arrive_and_wait();
            old_int = first.object->read_local_int_value(flags) == 17;
            const auto next = store.read_local_prefetch_capture(h, key);
            check(next.object && next.object->read_local_expire_at_ms(flags) == INT64_MAX, "foreign TTL capture");
            const auto next_flags = next.object->read_local_flags();
            sync.arrive_and_wait();
            sync.arrive_and_wait();
            old_ttl = next.object->read_local_expire_at_ms(next_flags) == INT64_MAX;
        });
        sync.arrive_and_wait();
        Op incr;
        check(incr.push_arg(Slice("INCR")) && incr.push_arg(key), "INCR args");
        incr.spec = command_lookup(incr.cmd_name());
        incr.hash = h;
        incr.shard = shard.id();
        check(incr.spec, "registered INCR");
        incr.spec->handler(shard, incr);
        auto* current = store.find(h,key);
        check(current && current->int_value() == 18 && !queue.drain_ready(), "INCR visible");
        sync.arrive_and_wait();
        sync.arrive_and_wait();
        check(store.set_expire(h,key,INT64_MAX-1) == FlatStore::TtlResult::Updated, "deadline");
        auto* last = store.find(h,key);
        check(last && last->expire_at_ms() == INT64_MAX-1 && !queue.drain_ready(), "TTL visible");
        sync.arrive_and_wait();
        reader.join();
        expect(old_int && old != current, "armed INCR immutable");
        expect(old_ttl && current != last, "armed TTL immutable");
    }
    void turnover() {
        auto* cache = queue.sink()->block_cache;
        for (size_t bytes : {1024u,64u}) {
            for (unsigned i = 0; i < queue.kCapacity; ++i) {
                auto* block = alloc_raw(bytes);
                check(block, "turnover allocation");
                queue.defer(cache, block, bytes, [](void* p, void* b, size_t n) {
                    auto* c = static_cast<KvBlockCache*>(p);
                    if (!c->put(b,n,KvBlockCache::kMaxBytes)) c->dispose(b,n);
                });
            }
            check(queue.drain_ready() == queue.kCapacity, "turnover drain");
            if (bytes == 1024) check(cache->bytes.load(), "old class populated");
        }
        expect(cache->bytes.load() <= 64 * queue.kCapacity &&
               !cache->heads[kv_block_class(1024)], "drop idle class and high water before teardown");
        cache->release_all();
    }
    inline static FlatStore* changing;
    inline static unsigned invalidations;
    inline static uint64_t changed_hash;
    void decline() {
        const auto first = foreign_key('a'), second = foreign_key('b'), missing = foreign_key('m');
        const Slice a(first), b(second);
        changed_hash = FlatStore::hash_key(b);
        for (Slice key : {a,b}) {
            const auto h = FlatStore::hash_key(key);
            auto& store = srv_->shard(srv_->router().shard_of(h)).store();
            check(store.insert(h, kvobj_new_int(key, 1, key.p[0] == 'b' ? 1 : -1))
                  == FlatStore::InsertResult::Inserted, "LFU pair");
        }
        ExLoop loop;
        loop.srv_ = srv_;
        loop.self_ = &server->thread(1);
        loop.cached_now_ms_ = 2;
        loop.maxmemory_enabled_ = true;
        loop.foreign_touch_policy_ = ExLoop::kForeignTouchLfu;
        Op op;
        check(op.push_arg(Slice("MGET")) && op.push_arg(a) && op.push_arg(b), "MGET args");
        op.spec = command_lookup(op.cmd_name());
        auto before = loop.foreign_touch_random_;
        Capture pin(*loop.self_, *srv_);
        auto result = loop.prepare_captured_local_special(op);
        check(result.fallback == ReadLocalFallbackReason::Expired && !op.reply.size(), "decline on b");
        expect(loop.foreign_touch_random_ == before, "no LFU draw for rejected a,b");
        loop.cached_now_ms_ = 1;
        before = loop.foreign_touch_random_;
        changing = &srv_->shard(srv_->router().shard_of(FlatStore::hash_key(b))).store();
        ExLoop::test_local_read_copied_ = [] {
            ++invalidations;
            auto change = changing->foreign_read_key_guard(changed_hash);
        };
        result = loop.prepare_captured_local_special(op);
        ExLoop::test_local_read_copied_ = nullptr;
        check(invalidations == 1 && result.fallback == ReadLocalFallbackReason::Generation &&
              !op.reply.size(), "lose b after last copy exactly once");
        expect(loop.foreign_touch_random_ == before, "no LFU draw after invalidation at close");
        Op accepted;
        for (auto key : {Slice("MGET"),a,a,Slice(missing)}) check(accepted.push_arg(key), "duplicate");
        accepted.spec = command_lookup(accepted.cmd_name());
        result = loop.prepare_captured_local_special(accepted);
        expect(result.fallback == ReadLocalFallbackReason::None && result.keyspace_hits == 2 &&
               result.keyspace_misses == 1 && loop.foreign_touch_random_ == before,
               "capture counts duplicates and miss without drawing on the reader");
        pin.close();
        prefix(loop,a,b);
    }
    int run() {
        setup();
        progress();
        pressure();
        turnover();
        enter();
        extensions();
        words();
        decline();
        leave();
        expect(queue.drain_ready() == 2 && queue.empty(), "both old versions reclaimed after grace");
        expect(!word_publish_suppressed, "tenure restores TLS");
        unarmed();
        transfer();
        unsigned frees = 0;
        retire(other,frees);
        expect(!queue.drain_shutdown() && other.drain_shutdown() == 1 && frees == 1 &&
               !queue.sink()->block_cache->bytes.load() && !other.sink()->block_cache->bytes.load(),
               "shutdown releases unsealed and cached storage");
        command_set_local_context(nullptr,nullptr);
        command_bind_server(nullptr);
        return failures != 0;
    }
};
}
int main() {
    setbuf(stdout, nullptr);
    tomo::FusedDrainTest::check(tomo::command_registry_init(false, true, true), "command registry");
    return tomo::FusedDrainTest().run();
}
