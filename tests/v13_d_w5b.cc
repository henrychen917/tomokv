// Exercise the same armed stores from outside the parser's TLS guard. No IO.
#define main inherited_d_w5_main
#include "v13_d_w5_native.cc"
#undef main

namespace tomo {
struct CoreConcurrencyTest : FusedDrainTest {
    // The grant binds while something waits: one object may always go. Leaves one waiting.
    size_t occupy(FlatStore& store, char name_of) {
        const auto name = foreign_key(name_of);
        const Slice key(name);
        const auto h = FlatStore::hash_key(key);
        auto& home = srv_->shard(srv_->router().shard_of(h)).store();
        (void)store;
        const auto before = queue.pending_bytes();
        check(home.insert(h, kvobj_new_int(key, 1, -1)) == FlatStore::InsertResult::Inserted &&
                  home.insert(h, kvobj_new_int(key, 2, -1)) == FlatStore::InsertResult::Inserted &&
                  queue.pending_bytes() > before, "one object waits");
        return queue.pending_bytes();
    }
    void pressure_before_publish() {
        const auto name = foreign_key('p');
        const Slice key(name);
        const auto h = FlatStore::hash_key(key);
        auto& store = srv_->shard(srv_->router().shard_of(h)).store();
        auto* old = kvobj_new_int(key, 8, INT64_MAX);
        check(old && store.insert(h,old) == FlatStore::InsertResult::Inserted, "pressure seed");
        const size_t bytes = kvobj_capacity(old);
        {
            Capture pin(server->thread(1), *srv_);
            queue.set_credit(bytes - 1);
            auto* replacement = kvobj_new_int(key, 9, INT64_MAX);
            check(replacement, "value allocation");
            const auto result = store.insert(h,replacement);
            if (result != FlatStore::InsertResult::Inserted) kvobj_free(replacement);
            expect(result == FlatStore::InsertResult::Inserted && store.find(h,key) == replacement &&
                   queue.pending_bytes() == bytes, "one object may go, however small the grant");
            queue.set_credit(2 * bytes - 1);
            expect(store.set_expire(h,key,INT64_MAX - 10) == FlatStore::TtlResult::Oom &&
                   store.find(h,key) == replacement && replacement->expire_at_ms() == INT64_MAX &&
                   queue.pending_bytes() == bytes, "one byte short, deadline refuses before registration");
            queue.set_credit(2 * bytes);
            expect(store.set_expire(h,key,INT64_MAX - 11) == FlatStore::TtlResult::Updated &&
                   queue.pending_bytes() == 2 * bytes && !queue.drain_ready(),
                   "exact credit buys one change, no release through pin");
        }
        queue.set_credit(SIZE_MAX);
        expect(queue.drain_ready() == 2 && queue.empty(), "two physical versions after release");
    }
    void collection_deadline() {
        const auto name = foreign_key('t');
        const Slice key(name);
        const auto h = FlatStore::hash_key(key);
        auto& store = srv_->shard(srv_->router().shard_of(h)).store();
        auto* payload = new ListVal;
        auto* old = kvobj_new_list(key, payload);
        check(old && store.insert(h, old) == FlatStore::InsertResult::Inserted, "seed external list");
        const auto bytes = kvobj_capacity(old);
        const auto flags = old->read_local_flags();
        check((flags & KvObjFlags::OwnsExtern) && kvobj_size(old) > bytes, "owned list payload");
        {
            Capture pin(server->thread(1), *srv_);
            const auto held = occupy(store, 'T');
            queue.set_credit(held + bytes - 1);
            expect(store.set_expire(h, key, INT64_MAX) == FlatStore::TtlResult::Oom &&
                   store.find_no_touch(h, key) == old && old->read_local_flags() == flags &&
                   queue.pending_bytes() == held, "unfunded list TTL preserves ownership and deadline");
            queue.set_credit(held + bytes);
            check(store.set_expire(h, key, INT64_MAX) == FlatStore::TtlResult::Updated, "fund list header");
            auto* next = store.find_no_touch(h, key);
            expect(next && next != old && next->external_ptr() == payload &&
                   (next->flags & KvObjFlags::OwnsExtern) && next->expire_at_ms() == INT64_MAX &&
                   old->read_local_flags() == flags && !old->has_ttl_slot() &&
                   queue.pending_bytes() == held + bytes && !queue.drain_ready(),
                   "pinned list header stays immutable across payload transfer");
            queue.set_credit(SIZE_MAX);
        }
        check(queue.drain_ready() == 2 && queue.empty(), "release only old header");
        expect(store.erase(h, key) && queue.drain_ready() == 1 && queue.empty(),
               "release transferred list once with its final header");
    }
    inline static unsigned copies = 0;
    void accepted() {
        const auto name = foreign_key('f');
        const Slice key(name);
        const auto h = FlatStore::hash_key(key);
        auto& store = srv_->shard(srv_->router().shard_of(h)).store();
        check(store.configure_maxmemory(true, SIZE_MAX, MaxmemoryPolicy::AllKeysLfu, 1),
              "install the real owner clock");
        auto* object = kvobj_new_int(key, 11, -1);
        check(object && store.insert(h,object) == FlatStore::InsertResult::Inserted, "LFU seed");
        ExLoop reader;
        reader.srv_ = srv_;
        reader.self_ = &server->thread(1);
        reader.cached_now_ms_ = 2;
        reader.maxmemory_enabled_ = true;
        reader.foreign_touch_policy_ = ExLoop::kForeignTouchLfu;
        const auto seed = reader.foreign_touch_random_;
        ExLoop owner;
        owner.srv_ = srv_;
        owner.self_ = self_;
        owner.read_local_.impl = std::make_unique<ReadLocalExImpl>();
        check(self_->init_task_inbox_local_fused(), "owner inbox");
        check(owner.owner_quiesced(), "transfer idle before publication");
        const auto flags = object->read_local_flags();
        const auto meta = object->eviction_meta();
        const auto initial = store.random_state_;
        check(store.eviction_score(object) == 5, "armed eviction seed");
        Op op;
        for (auto arg : {Slice("MGET"),key,key}) check(op.push_arg(arg), "MGET arg");
        op.spec = command_lookup(op.cmd_name());
        check(reader.strict_local_read(op) == ReadLocalFallbackReason::None &&
              std::string_view(op.reply.data(),op.reply.size()) == "*2\r\n$2\r\n11\r\n$2\r\n11\r\n",
              "duplicate MGET really accepted");
        expect(reader.foreign_touch_random_ == seed && object->eviction_meta() == meta &&
               initial == store.random_state_ && store.eviction_score(object) == 5,
               "accepted duplicate waits for owner without reader PRNG or flag writes");
        expect(!owner.owner_quiesced(), "transfer waits for last published report");
        auto x = initial;
        for (unsigned i=0; i<2; ++i) { x ^= x >> 12; x ^= x << 25; x ^= x >> 27; }
        const auto expected = 6 + ((x*2685821657736338717ULL) % 11 == 0);
        expect(srv_->drain_local_access(0) == 2 && store.random_state_ == x &&
               store.eviction_score(object) == expected &&
               object->read_local_flags() == ((flags & KvObjFlags::LayoutMask) | (expected << 3)) &&
               !srv_->drain_local_access(0), "two owner trials, exact score, immutable layout and one ack");
        expect(owner.owner_quiesced(), "ack permits handoff");
        ExLoop::test_local_read_copied_ = [] { ++copies; };
        for (unsigned i=0; i < kInboxSlots/2; ++i)
            check(reader.strict_local_read(op) == ReadLocalFallbackReason::None, "funded prefix");
        expect(reader.strict_local_read(op) == ReadLocalFallbackReason::ContextRoute &&
               copies == kInboxSlots/2 && store.random_state_ == x,
               "full report log declines before capture with no trial");
        ExLoop::test_local_read_copied_ = nullptr;
        expect(srv_->drain_local_access(0) == kInboxSlots &&
               reader.strict_local_read(op) == ReadLocalFallbackReason::None,
               "one captured tail, then reuse after ack");
        const auto before_recreate = store.random_state_;
        check(store.erase(h,key), "remove old incarnation");
        auto* replacement = kvobj_new_int(key, 12, -1);
        check(replacement && store.insert(h,replacement)==FlatStore::InsertResult::Inserted,
              "recreate same key");
        expect(queue.drain_ready() == 1 && store.eviction_score(replacement)==5 &&
               store.random_state_ == before_recreate && !srv_->drain_local_access(0),
               "after grace settle old reports before reuse, recreated key stays cold");
        check(store.configure_maxmemory(false, 0, MaxmemoryPolicy::NoEviction, 1), "disable score");
        expect(queue.empty(), "exclusive clock disable has no coordinator enqueue");
    }
    // A scan before a write cannot rule out a reader starting immediately
    // afterwards. Force one on each side of the first seal, including a
    // reader that remains inside while the older prefix is recycled.
    void string_generations() {
        const auto name = foreign_key('u');
        const Slice key(name);
        const auto hash = FlatStore::hash_key(key);
        auto& store = srv_->shard(srv_->router().shard_of(hash)).store();
        constexpr unsigned size = 2 * kEmbedMaxDefault;  // has a block of its own
        const std::string a(size, 'a'), b(size, 'b'), c(size, 'c'), d(size, 'd');
        auto install = [&](const std::string& data, bool funded = true) {
            auto* next = store.make_set_string(key, Slice(data));
            check(next && next->encoding() == Enc::Extern, "external string");
            const auto result = store.insert(hash, next);
            if (!funded) {
                check(result == FlatStore::InsertResult::Failed, "one byte short");
                store.discard_set_value(next);
            } else check(result == FlatStore::InsertResult::Inserted, "ordinary replacement");
        };
        auto read = [&] {
            auto r = store.read_local_prefetch_capture(hash, key);
            check(r.result == FlatStore::ReadLocalProbeResult::Hit && r.object, "captured slot");
            return r.object;
        };
        auto value = [](const KvObj* o) {
            return o->read_local_str_value(o->read_local_flags()).sv();
        };
        install(a);
        auto* old = store.find_resident(hash, key);
        const auto bytes = kvobj_size(old);
        const auto held = occupy(store, 'U');
        queue.set_credit(held + bytes - 1);
        install(b, false);
        check(queue.pending_bytes() == held && store.find_resident(hash, key) == old, "no partial replacement");
        queue.set_credit(SIZE_MAX);
        check(queue.drain_ready() == 1 && queue.empty(), "the first object has gone");
        const auto position = queue.retired_total();
        std::barrier phase(2);
        std::thread reader([&] {
            Capture first(server->thread(1), *srv_);
            const auto* pinned = read();
            check(pinned == old, "first generation pinned");
            phase.arrive_and_wait();
            phase.arrive_and_wait();
            check(value(pinned) == a && value(read()) == b, "first copy survived");
            first.close();
            Capture second(server->thread(1), *srv_);
            const auto* later = read();
            check(value(later) == b, "entered after first seal");
            phase.arrive_and_wait();
            phase.arrive_and_wait();
            check(value(later) == b && value(read()) == d, "later copy survived reuse");
        });
        phase.arrive_and_wait();
        install(b);
        check(!queue.drain_ready() && queue.pending_bytes() == bytes, "first seal pinned");
        phase.arrive_and_wait();
        phase.arrive_and_wait();
        install(c);
        check(queue.reclaimed_through(position + 1, 1) && !queue.drain_ready() &&
              queue.size() == 1 && queue.pending_bytes() == bytes, "only first version graced");
        install(d);
        check(store.find_resident(hash, key) == old && !queue.drain_ready() &&
              queue.pending_bytes() == 2 * bytes, "only graced address reused");
        phase.arrive_and_wait();
        reader.join();
        expect(queue.drain_ready(1) == 1 && queue.pending_bytes() == bytes &&
               queue.drain_ready(1) == 1 && queue.reclaimed_through(position + 3, 0) &&
               queue.empty() && !queue.pending_bytes(), "overlapping readers, exact FIFO debt and grant");
        bounds(queue);
    }
    void compact_generations() {
        const auto name = foreign_key('h');
        const Slice key(name);
        const auto hash = FlatStore::hash_key(key);
        auto& shard = srv_->shard(srv_->router().shard_of(hash));
        auto& store = shard.store();
        auto invoke = [&](std::initializer_list<Slice> args) {
            Op op;
            for (auto arg : args) check(op.push_arg(arg), "hash argument");
            op.hash = hash;
            op.shard = shard.id();
            op.spec = command_lookup(op.cmd_name());
            check(op.spec, "hash command");
            op.spec->handler(shard, op);
            return std::string(op.reply.data(), op.reply.size());
        };
        const std::string a(64, 'a'), b(64, '\0');
        check(invoke({Slice("HSET"), key, Slice("f"), Slice(a)}) == ":1\r\n", "insert compact field");
        auto* old = store.find_resident(hash, key);
        check(old && old->encoding() == Enc::Compact &&
              !CollectionRef(old).embedded_bytes_fit(2 * embedded_compact(old)->encoded_bytes()),
              "repeat needs private staging");
        const auto bytes = kvobj_capacity(old);
        const std::string encoded(old->val_ptr(), old->vlen);
        {
            Capture pin(server->thread(1), *srv_);
            const auto held = occupy(store, 'H');
            queue.set_credit(held + bytes - 1);
            check(invoke({Slice("HSET"), key, Slice("f"), Slice(b)}) == "-ERR keyspace insert failed\r\n" &&
                  store.find_resident(hash, key) == old && queue.pending_bytes() == held, "compact admission");
            queue.set_credit(held + bytes);
            check(invoke({Slice("HSET"), key, Slice("f"), Slice(b)}) == ":0\r\n" &&
                  store.find_resident(hash, key) != old && queue.pending_bytes() == held + bytes &&
                  !queue.drain_ready() && std::string_view(old->val_ptr(), old->vlen) == encoded,
                  "immutable compact update behind pin");
            queue.set_credit(SIZE_MAX);
        }
        check(queue.drain_ready() == 2 && queue.empty(), "compact grace");
        check(invoke({Slice("HGET"), key, Slice("f")}) == "$64\r\n" + b + "\r\n", "binary field value");
        check(store.set_expire(hash, key, INT64_MAX) == FlatStore::TtlResult::Updated,
              "compact deadline");
        expect(invoke({Slice("HMSET"), key, Slice("f"), Slice(a)}) == "+OK\r\n" &&
               store.find_resident(hash, key)->expire_at_ms() == INT64_MAX &&
               invoke({Slice("HGET"), key, Slice("f")}) == "$64\r\n" + a + "\r\n",
               "HMSET preserves compact TTL and reply");
        queue.drain_ready();
        check(queue.empty(), "compact queue empty");
    }
    void direct_returns() {
        auto& cache = *queue.sink()->block_cache;
        cache.release_all();
        // Cross the transition in both directions. Only the overflow
        // block can acquire an intrusive link before the next take.
        constexpr auto bytes = 64u;
        std::array<void*, KvBlockCache::kDirect + 1> blocks{};
        for (auto& block : blocks) {
            block = alloc_raw(bytes);
            check(block, "direct block");
            std::memset(block, 0x5d, bytes);
            queue.defer(&cache, block, bytes, [](void* owner, void* p, size_t n) {
                check(static_cast<KvBlockCache*>(owner)->put(p, n, KvBlockCache::kMaxBytes),
                      "funded return");
            });
        }
        check(queue.drain_ready(1) == 1 && queue.drain_ready() == blocks.size() - 1,
              "partially drained batch");
        bounds(queue);
        for (auto i = blocks.size(); i; --i) {
            void* p = cache.take(bytes);
            check(p == blocks[i-1], "same-class LIFO across overflow");
            if (i <= KvBlockCache::kDirect)
                for (unsigned j = 0; j < bytes; ++j)
                    check(static_cast<unsigned char*>(p)[j] == 0x5d, "no value-line stores");
            free_sized(p, bytes);
        }
        expect(!cache.bytes.load() && !cache.take(bytes), "direct and overflow counts agree");
    }
    void paired_returns() {
        auto& cache = *queue.sink()->block_cache;
        cache.release_all();
        constexpr size_t head = 32, value = 64;
        std::array<void*, KvBlockCache::kDirect + 1> headers{}, values{};
        const auto puts = cache.owner_counters[KvBlockCache::Puts];
        for (size_t i = 0; i < headers.size(); ++i) {
            auto* record = cache.acquire_retirement();
            record->capacity = head;
            record->external_bytes = value;
            record->external = values[i] = alloc_raw(value);
            headers[i] = alloc_raw(head);
            check(headers[i] && values[i], "pair allocation");
            queue.defer(&cache, headers[i], reinterpret_cast<size_t>(record),
                [](void* owner, void* p, size_t aux) {
                    auto& c = *static_cast<KvBlockCache*>(owner);
                    auto* r = reinterpret_cast<KvBlockCache::StringRetirement*>(aux);
                    const auto held = c.bytes.load();
                    check(!c.return_string(p, *r, held + head + value - 1) &&
                          c.bytes.load() == held, "no partial pair below ceiling");
                    check(c.return_string(p, *r, held + head + value), "exact paired credit");
                    c.release_retirement(r);
                });
        }
        check(queue.pending_bytes() == headers.size() * (head + value) &&
              queue.drain_ready() == headers.size() && queue.pending_bytes() == 0 &&
              cache.owner_counters[KvBlockCache::Puts] == puts + 2 * headers.size(),
              "one retirement and two returns per pair");
        for (auto i = headers.size(); i; --i) {
            check(cache.take(head) == headers[i-1] && cache.take(value) == values[i-1],
                  "both classes cross overflow in order");
            free_sized(headers[i-1], head);
            free_sized(values[i-1], value);
        }
        expect(!cache.bytes.load(), "paired overflow and exact byte ceiling");
    }
    int run() {
        setup();
        direct_returns();
        paired_returns();
        string_generations();
        compact_generations();
        words();
        expect(queue.drain_ready() == 2 && queue.empty(), "grace after unguarded owner calls");
        pressure_before_publish();
        collection_deadline();
        accepted();
        queue.drain_shutdown();
        other.drain_shutdown();
        command_set_local_context(nullptr,nullptr);
        command_bind_server(nullptr);
        return failures != 0;
    }
};
}
int main() {
    setbuf(stdout, nullptr);
    tomo::FusedDrainTest::check(tomo::command_registry_init(false,true,true), "registry");
    return tomo::CoreConcurrencyTest().run();
}
