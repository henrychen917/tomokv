// Keep Image's real scatter decision, completion and filesystem checks.
// Its standalone owner driver pumps only snapshot IO. Install the missing
// maintenance turn through the fixture's before_pass hook.
#define main image_main
#include "v13_image_unit.cc"
#undef main

static void frozen(Fixture& f) {
    auto& server = f.server;
    const Slice key("before");
    const auto hash = FlatStore::hash_key(key);
    const auto sid = server.router().shard_of(hash);
    auto& s = server.shard(sid).store();
    check_save(local(server, 0, {"SET", "before", "old"}) == "+OK\r\n", "seed frozen");
    check_save(f.start(false) == Fixture::Result::Started && s.snapshot_active(), "frozen source");
    auto* old = s.find_no_touch(hash, key);
    s.detach_flush(0, false);
    check_save(old && !s.find_no_touch(hash, key) && !s.reclaim_step(), "snapshot holds source");
    check_save(local(server, 0, {"SET", "before", "new"}) == "+OK\r\n", "post-cut write");
    check_save(!s.reclaim_step() && old->str_value() == Slice("old"), "old word still pinned");
    f.finish();
    check_save(s.reclaim_step() && !s.flush_busy() && !s.reclaim_step() &&
               s.find_no_touch(hash,key)->str_value() == Slice("new"), "captured word released");
    auto fresh = std::make_unique<Fixture>();
    std::string error;
    auto saved = snapshot_read_plan(f.path().c_str(), server.nshards(), error);
    auto& target = fresh->server.shard(sid);
    check_save(saved && snapshot_load_shard(*saved, fresh->server, target, error), "reload frozen");
    auto* restored = target.store().find_no_touch(hash, key);
    check_save(restored && restored->str_value() == Slice("old"), "old generation persisted");
}

// A value that a reply has on loan when FLUSHDB SYNC cuts it away. The reply keeps the bytes, which
// nobody can change any more, and the flush does not wait for a client to read them.
static void outlives_flush(Fixture& f) {
    const Slice key("held");
    const auto hash = FlatStore::hash_key(key);
    auto& store = f.server.shard(f.server.router().shard_of(hash)).store();
    check_save(local(f.server, 0, {"SET", "held", "value"}) == "+OK\r\n", "loan seed");
    auto* ptr = store.find_no_touch(hash, key)->str_data();
    store.borrow(ptr);
    unsigned steps = 0;
    f.before_pass = [&] {
        if (store.size() || steps++) return;
        check_save(store.flush_busy(), "waiting for SYNC");
        check_save(store.reclaim_step(), "withdraw word after cut");
    };
    auto reply = flush(f, 0, {"FLUSHDB", "SYNC"});
    f.before_pass = {};
    check_save(steps && reply == "+OK\r\n" && !store.flush_busy() && !store.reclaim_due() &&
               store.outstanding_borrows() == 1 && !std::memcmp(ptr, "value", 5),
               "reply while the value is still lent, and whole");
    store.unborrow(ptr);
    check_save(!store.outstanding_borrows(), "the last release frees it");
}

int main() {
    for (const std::string_view name : {"sync", "async", "sync-error", "off", "db", "loan", "frozen"}) {
        auto child = fork();
        check_save(child >= 0, "fork");
        if (!child) {
            check_save(command_registry_init(false), "registry");
            auto f = std::make_unique<Fixture>();
            if (name == "loan") outlives_flush(*f);
            else if (name == "frozen") frozen(*f);
            else {
                f->before_pass = [&] {
                    for (unsigned sid = 0; sid < f->server.nshards(); ++sid)
                        f->server.shard(sid).store().reclaim_step();
                };
                check_save(durable(*f, name), "durability at completion");
            }
            f.reset();
            std::exit(0);
        }
        int status = -1;
        check_save(waitpid(child, &status, 0) == child, "wait");
        std::printf(" %.*s status=%d\n", int(name.size()), name.data(), status);
        std::fflush(stdout);
        if (status) return 1;
    }
    std::puts("PASS durable FLUSH, sync error, lent value that outlives it and frozen image");
}
