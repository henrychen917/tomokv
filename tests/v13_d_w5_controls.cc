// Extra postconditions for the native driver. Keep allocation injection in
// this link only, separate from the fully instrumented TSan and ASan builds.
#define main native_fixture_main
#include "v13_d_w5_native.cc"
#undef main
#include <sys/wait.h>

static int refuse_at;
extern "C" void* __real__ZnamRKSt9nothrow_t(size_t, const std::nothrow_t&) noexcept;
extern "C" void* __real__ZnwmRKSt9nothrow_t(size_t, const std::nothrow_t&) noexcept;
extern "C" void* __wrap__ZnamRKSt9nothrow_t(size_t n, const std::nothrow_t& tag) noexcept {
    if (refuse_at && !--refuse_at) return nullptr;
    return __real__ZnamRKSt9nothrow_t(n, tag);
}
extern "C" void* __wrap__ZnwmRKSt9nothrow_t(size_t n, const std::nothrow_t& tag) noexcept {
    if (refuse_at && !--refuse_at) return nullptr;
    return __real__ZnwmRKSt9nothrow_t(n, tag);
}

namespace tomo {
struct CoreConcurrencyTest {
    using F = FusedDrainTest;
    static void allocations(F& f) {
        auto& q = f.queue;
        unsigned freed = 0;
        ReadLocalScope pin(f.server->thread(1), *f.server);
        for (unsigned i = 0; i < q.kCapacity; ++i) F::retire(q,freed);
        const auto owed = q.pending_bytes();
        // Slots, slab descriptor, string metadata and the new history.
        for (int n = 1; n <= 4; ++n) {
            refuse_at = n;
            F::check(!q.reserve_one() && !refuse_at, "injected allocation refusal");
            F::bounds(q);
            F::check(q.capacity() == q.kCapacity && q.pending_bytes() == owed &&
                     q.size() == q.kCapacity && !q.drain_ready() && !freed,
                     "preserve every obligation across failed growth");
        }
        F::check(q.reserve_one() && q.capacity() == 2 * q.kCapacity, "recovered growth");
        pin.close();
        F::check(q.drain_ready() == q.kCapacity && freed == q.kCapacity && q.capacity() == q.kCapacity,
                 "release after recovered growth");
        F::bounds(q);
        std::puts("ok allocation refusal at all four growth allocations");
    }

    static inline FlatStore* changing;
    static inline unsigned calls;
    static inline uint64_t hash;
    static void hash_checks(F& f) {
        const auto name = f.foreign_key('h');
        const Slice key(name);
        hash = FlatStore::hash_key(key);
        const auto sid = f.server->router().shard_of(hash);
        auto& shard = f.server->shard(sid);
        auto& store = shard.store();
        auto command = [&](std::initializer_list<Slice> arguments) {
            Op op;
            for (auto arg : arguments) F::check(op.push_arg(arg), "command argument");
            op.hash = hash;
            op.shard = sid;
            op.spec = command_lookup(op.cmd_name());
            F::check(op.spec, "command handler");
            op.spec->handler(shard,op);
            return std::string(op.reply.data(), op.reply.size());
        };
        F::check(command({Slice("HSET"),key,Slice("a"),Slice("old"),Slice("b"),Slice("old")})
                 == ":2\r\n", "seed hash");
        const auto baseline = command({Slice("HGETALL"),key});
        F::check(baseline == command({Slice("HGETALL"),key}), "stable owner reply");
        auto* view = store.hash_view_acquire(hash);
        F::check(view && view->source && view->key_hash == hash, "published hash view");
        auto* cache = store.hash_view_cache_owner();
        const auto slot = cache->index(hash);
        cache->mark_used(slot,false);
        ExLoop reader;
        reader.self_ = &f.server->thread(1);
        reader.srv_ = f.server.get();
        reader.cached_now_ms_ = 1;
        reader.maxmemory_enabled_ = true;
        reader.foreign_touch_policy_ = ExLoop::kForeignTouchLfu;
        const auto draw = reader.foreign_touch_random_;
        Op op;
        auto prepare = [&] {
            F::check(op.push_arg(Slice("HGETALL")) && op.push_arg(key), "local arguments");
            op.spec = command_lookup(op.cmd_name());
            op.shard = sid;
            op.hash = hash;
        };
        prepare();
        const auto child = fork();
        F::check(child >= 0, "child");
        if (!child) {
            (void)reader.prepare_local_hash_read(op);
            std::_Exit(0);
        }
        int status;
        F::check(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
                 WTERMSIG(status) == SIGABRT, "foreign access outside a scope must abort");
        std::puts("ok out-of-scope hash probe rejected");
        changing = &store;
        ReadLocalScope pin(*reader.self_, *f.server);
        ExLoop::test_local_read_copied_ = [] {
            ++calls;
            auto guard = changing->foreign_read_key_guard(hash);
        };
        auto result = reader.prepare_local_hash_read(op);
        ExLoop::test_local_read_copied_ = nullptr;
        F::check(calls == 1 && result.fallback == ReadLocalFallbackReason::SeqChurn &&
                 !cache->used(slot) && !op.reply.size() && reader.foreign_touch_random_ == draw,
                 "invalidate hash after last copy without touching hint");
        std::puts("ok invalidated hash leaves hint, private reply and PRNG untouched");
        Client client(-1);
        client.set_no_touch(true);
        op.reset(client.op_route_flags());
        prepare();
        result = reader.prepare_local_hash_read(op);
        F::check(op.no_touch() && result.fallback == ReadLocalFallbackReason::None &&
                 std::string_view(op.reply.data(),op.reply.size()) == baseline &&
                 cache->used(slot) && reader.foreign_touch_random_ == draw,
                 "an accepted read marks its view, NO-TOUCH or not");
        cache->mark_used(slot, false);
        const auto counted = f.server->climon_no_touch_ops();
        pin.close();
        op.reset(client.op_route_flags());
        prepare();
        F::check(reader.strict_local_read(op) == ReadLocalFallbackReason::None &&
                 std::string_view(op.reply.data(),op.reply.size()) == baseline &&
                 cache->used(slot) && reader.foreign_touch_random_ == draw &&
                 f.server->climon_no_touch_ops() == counted + 1 &&
                 !f.server->drain_local_access(f.self_->id()),
                 "accepted NO-TOUCH is counted by its reader, with no report and no LFU draw");
        cache->mark_used(slot, false);
        reader.maxmemory_enabled_ = false;
        op.reset(client.op_route_flags());
        prepare();
        F::check(reader.strict_local_read(op) == ReadLocalFallbackReason::None &&
                 std::string_view(op.reply.data(),op.reply.size()) == baseline &&
                 cache->used(slot) && !f.server->local_access_pending(f.self_->id()) &&
                 !f.server->drain_local_access(f.self_->id()),
                 "without a memory limit a read reports nothing to the owner");
        reader.maxmemory_enabled_ = true;
        std::puts("ok no report without a memory limit");
        std::puts("ok accepted NO-TOUCH hash reply, owner hint and LFU state");
        store.hash_view_clear_all();
    }
};
}
int main() {
    using namespace tomo;
    setbuf(stdout,nullptr);
    FusedDrainTest::check(command_registry_init(false, true, true), "registry");
    FusedDrainTest f;
    f.setup();
    f.enter();
    CoreConcurrencyTest::allocations(f);
    CoreConcurrencyTest::hash_checks(f);
    f.leave();
    f.queue.drain_shutdown();
    f.other.drain_shutdown();
    command_set_local_context(nullptr,nullptr);
    command_bind_server(nullptr);
}
