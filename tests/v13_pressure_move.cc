// Move the physical store while a third thread holds an old hash image.
// The committed CONFIG version changes before the quiesced adoption.
#define main native_main
#include "tests/v13_d_w5_native.cc"
#undef main

int main() {
    using namespace tomo;
    FusedDrainTest f;
    auto check = FusedDrainTest::check;
    check(command_registry_init(false, true, true), "registry");
    f.setup();
    auto& server = *f.srv_;
    const auto key = f.foreign_key('h');
    const auto hash = FlatStore::hash_key(Slice(key));
    const auto sid = server.router().shard_of(hash);
    auto& shard = server.shard(sid);
    auto& store = shard.store();
    auto command = [&](std::initializer_list<Slice> argv) {
        Op op;
        for (auto arg : argv) check(op.push_arg(arg), "arguments");
        op.spec = command_lookup(op.cmd_name());
        op.hash = hash;
        op.shard = sid;
        check(op.spec && op.spec->handler, "hash command");
        op.spec->handler(shard, op);
        return std::string(op.reply.data(), op.reply.size());
    };
    check(command({Slice("HSET"), Slice(key), Slice("f"), Slice("old")}) == ":1\r\n", "seed");
    auto read = [&] {
        check(command({Slice("HGET"), Slice(key), Slice("f")}) == "$3\r\nold\r\n", "owner reply");
    };
    read(); read();
    check(store.hash_view_acquire(hash) && f.queue.empty() && f.other.empty(), "armed");
    auto* cache = store.hash_view_cache_owner();
    auto sample = [&](auto& s) {
        if constexpr (requires { s.pressure_totals(); }) return s.pressure_totals();
        else {
            // PRE only reported live bytes. Missing charges must fail.
            struct Before { uint64_t live, physical, reserved, shed, ceiling; };
            return Before{cache->bytes.load(), 0, 0, 0, 0};
        }
    };
    const auto live = sample(server);
    bool pending = false;
    server.bind_owner_notify_pending(1, &pending);
    check(server.reserve_shard_capacity(1, 1), "destination capacity");
    const uint64_t limit = sid + 1;
    server.set_maxmemory_config(limit, MaxmemoryPolicy::NoEviction, 1);
    uint64_t bytes = 0;
    {
        ReadLocalScope reader(server.thread(2), server);
        auto* view = store.hash_view_acquire(hash);
        bytes = view->allocation;
        check(live.live == bytes && server.transfer_shard_quiesced(sid, 0, 1), "transfer");
        command_set_local_context(nullptr, &server.thread(1));
        check(pending && server.worker_of_shard(sid) == 1 && cache == store.hash_view_cache_owner(),
              "new owner adopts physical cache");
        // The shard has no quota that could move with it: it holds a lease on the server's budget,
        // which is what it uses. A write that finds no room sheds the view.
        f.expect(store.lease_bytes() == store.charged_bytes() &&
                 server.memory_budget().leased.load() >= store.lease_bytes(), "lease survives move");
        f.expect(!store.budget_admit(Slice(key)), "no room under the new limit");
        const auto held = sample(server);
        f.expect(!store.hash_view_acquire(hash) && !held.live && held.shed == bytes &&
                 held.physical == live.physical && held.ceiling == limit, "shed and keep charge");
        if (store.hash_view_acquire(hash)) store.hash_view_clear_all();
        check(f.queue.empty() && f.other.size() == 1 && !f.other.drain_ready() &&
              f.other.pending_bytes() == bytes && view->find(Slice("f")), "old image pinned on destination");
    }
    check(f.other.drain_ready() == 1 && f.other.empty(), "destination frees without another command");
    const auto released = sample(server);
    f.expect(released.physical + bytes == live.physical && !released.live && !released.reserved,
             "return charge once");
    check(store.size() == 1, "no victim during adoption");
    server.bind_owner_notify_pending(1, nullptr);
    shard.bind_notify_pending(nullptr);
    command_set_local_context(nullptr, nullptr);
    command_bind_server(nullptr);
    if (!f.failures) std::puts("PASS pinned view across CONFIG and owner transfer");
    return f.failures != 0;
}
