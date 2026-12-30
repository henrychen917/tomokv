// Watch the successful single-SET decision. Three uses of the original
// bytes force the normal overlay, which cannot fit in the same headroom.
#define main atomic_survivors_main
#include "tests/atomic_survivors_unit.cc"
#undef main

namespace {
enum class Case { Watch, Loan, Armed, Multiple };

bool check(Server& server, Case test) {
    const auto sid = static_cast<int>(test);
    const auto key = key_on(server, sid, "commit-");
    const auto h = FlatStore::hash_key(slice(key));
    auto& shard = server.shard(sid);
    auto& s = shard.store();
    KvBlockCache blocks;
    if (test == Case::Armed) {
        require(s.prepare_read_local(), "RL sidecar");
        s.configure_read_local(true, {nullptr,
            [](void*, void* owner, void* p, size_t n, ReadLocalRetireSink::ReclaimFn reclaim) {
                reclaim(owner, p, n);
            }, &blocks});
        require(s.read_local_enabled(), "RL armed");
    }
    require(s.configure_maxmemory(true, SIZE_MAX, MaxmemoryPolicy::NoEviction, 1), "memory");
    const std::string old(4096, 'a'), next(old.size(), 'b');
    require(local(server, {"SET", key, old}) == "+OK\r\n", "seed");
    const auto limit = s.accounted_bytes() + FlatStore::kSlotOverheadPerKey;
    server.set_maxmemory_config(limit * server.nshards(), MaxmemoryPolicy::NoEviction, 1);
    require(s.configure_maxmemory(true, limit, MaxmemoryPolicy::NoEviction, 1), "limit");
    shard.publish_size();

    auto* original = s.find_no_touch(h, slice(key));
    const char* loan = original->str_data();
    if (test == Case::Loan) s.borrow(loan);
    Client watcher{-1}, writer{-1};
    watcher.set_id(91);
    writer.set_id(92);
    auto generation = watcher.next_watch_generation();
    require(shard.watch_add(slice(key), &watcher, generation), "watch");
    watcher.clear_watch_dirty();
    require(multi_io(server, writer, {"MULTI"}) == "+OK\r\n", "MULTI");
    require(multi_io(server, writer, {"SET", key, next}) == "+QUEUED\r\n", "queue SET");
    if (test == Case::Multiple)
        require(multi_io(server, writer, {"GET", key}) == "+QUEUED\r\n", "queue GET");
    auto result = multi_io(server, writer, {"EXEC"});
    const auto* current = s.find_no_touch(h, slice(key));
    // A pass is charged what it adds, so a value of the same size goes in: over the old one where
    // nobody reads that, else in its place. What a reply still sends stays. There is no room for both,
    // but the EXEC began within the limit and runs to its end.
    const std::string done = test == Case::Multiple
        ? "*2\r\n+OK\r\n$" + std::to_string(next.size()) + "\r\n" + next + "\r\n" : "*1\r\n+OK\r\n";
    bool ok = current && (current == original) == (test == Case::Watch) &&
              current->str_value() == slice(next) && watcher.watch_dirty() && result == done;
    shard.watch_remove(slice(key), &watcher, generation);
    if (test == Case::Loan) {
        ok &= !std::memcmp(loan, old.data(), old.size());
        s.unborrow(loan);
    }
    if (test == Case::Armed) {
        s.configure_read_local(false, {});
        blocks.release_all();
    }
    const char* labels[] = {"WATCH", "borrowed", "read-local", "multiple commands"};
    std::printf("%s SET %s %s", ok ? "PASS" : "FAIL", labels[sid], result.c_str());
    return ok;
}
}  // namespace

int main() {
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.shards = 16;
    cfg.databases = 1;
    cfg.key_lb = cfg.client_lb = 0;
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "private owners");
    command_bind_server(&server);
    std::string err;
    require(acl_initialize(server, cfg, err), "ACL");
    unsigned passed = 0;
    for (auto test : {Case::Watch, Case::Loan, Case::Armed, Case::Multiple})
        passed += check(server, test);
    command_bind_server(nullptr);
    std::printf("%u/4 passed\n", passed);
    return passed != 4;
}
