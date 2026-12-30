// Both keys are watched. On refusal the original TTL, charge and notification
// counter must survive. The retry proves both observation routes are armed.
#include "v13_local_fixture.h"
#include "src/cmd/watch_modified.h"
using namespace data_test;

static void observe(Results& results, const Args& command, const Args& seed, const Args& read) {
    Fixture f;
    Client watcher{-1};
    watcher.set_id(1);
    const auto generation = watcher.next_watch_generation();
    const Slice a("a"), b("b");
    if (!seed.empty()) {
        require(!f.call(seed).starts_with('-'), "seed");
        require(f.call({"PEXPIREAT", "a", "5000"}) == ":1\r\n", "source deadline");
    }
    f.fill_capture(seed.empty() ? 1 : 0);
    require(f.sh.watch_add(a, &watcher, generation) && f.sh.watch_add(b, &watcher, generation),
            "watch");
    f.sh.set_notify_mask(NOTIFY_SAVE);
    auto call = [&] {
        Request req(command);
        watch_execute_handler(f.sh, req.op);
        return req.reply();
    };
    const auto old = f.call(read);
    const auto ttl = f.call({"PEXPIRETIME", "a"});
    const auto bytes = f.store.accounted_bytes();
    const auto saved = f.sh.save_changes();
    watcher.clear_watch_dirty();
    f.arm_growth();
    const auto error = call();
    f.check_growth();
    const bool clean = error == "-ERR keyspace insert failed\r\n" &&
        !f.store.slot_promises() && !watcher.watch_dirty() &&
        f.sh.save_changes() == saved && f.store.snapshot_active() &&
        f.store.accounted_bytes() == bytes && old == f.call(read) && !f.lookup(b) &&
        f.call({"PEXPIRETIME", "a"}) == ttl;
    // With allocation restored, D9 must admit the same command during this cut.
    const auto capacity = f.store.capacity();
    watcher.clear_watch_dirty();
    const auto retry = call();
    std::printf("  clean=%d retry=%.*s dirty=%d changes=%lu\n", clean,
                int(retry.size()) - 2, retry.data(), watcher.watch_dirty(),
                f.sh.save_changes() - saved);
    results.check(clean && !retry.empty() && !retry.starts_with('-') && watcher.watch_dirty() &&
                  f.sh.save_changes() > saved && f.lookup(b) && !f.store.slot_promises() &&
                  f.store.snapshot_active() && f.store.capacity() > capacity, command.front() + " effects");
    f.sh.watch_remove(a, &watcher, generation);
    f.sh.watch_remove(b, &watcher, generation);
}

int main() {
    require(command_registry_init(false), "registry");
    Results results;
    for (auto name : {"MSET", "MSETNX"})
        observe(results, {name, "a", "one", "b", "two"}, {}, {"GET", "a"});
    observe(results, {"RENAME", "a", "b"}, {"SET", "a", "one"}, {"GET", "a"});
    observe(results, {"SMOVE", "a", "b", "x"}, {"SADD", "a", "x"}, {"SMEMBERS", "a"});
    observe(results, {"LMOVE", "a", "b", "LEFT", "RIGHT"}, {"RPUSH", "a", "x"},
            {"LRANGE", "a", "0", "-1"});
    return results.finish();
}
