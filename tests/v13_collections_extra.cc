// Owner-only refusal and history checks. The zset allocator uses nothrow
// new, which a throwing-new sweep alone does not necessarily intercept.
#include "v13_local_fixture.h"
#include "src/cmd/hll.h"
#include <new>

using namespace data_test;
namespace {
const Slice key("h");
const auto hash = FlatStore::hash_key(key);
#ifndef TOMO_STRICT_ENGINE
bool armed, refused;
size_t calls, fail;
#endif
}

#ifndef TOMO_STRICT_ENGINE
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    if (armed && ++calls == fail) {
        refused = true;
        return nullptr;
    }
    try { return ::operator new(n); }
    catch (const std::bad_alloc&) { return nullptr; }
}

static void zset(Results& out) {
    const std::string a(kCollectionEmbedMax + 1, 'a'), b(a.size(), 'b'), c(a.size(), 'c');
    const Args seed{"ZADD", "h", "1", a};
    const Args write{"ZADD", "h", "2", b, "3", c};
    const Args read{"ZRANGE", "h", "0", "-1", "WITHSCORES"};
    auto run = [&](Fixture& f, size_t site) {
        Request r(write);
        fail = site;
        calls = 0;
        refused = false;
        armed = true;
        r.run(f.sh);
        armed = false;
        return r.reply();
    };
    Fixture control;
    require(control.call(seed) == ":1\r\n" && run(control, 0) == ":2\r\n", "ZADD control");
    const auto sites = calls;
    require(sites >= 2, "two new nodes");
    const auto committed = control.call(read);
    Fixture f;
    require(f.call(seed) == ":1\r\n" && f.call({"PEXPIREAT", "h", "5000"}) == ":1\r\n",
            "seed zset");
    const auto old = f.call(read);
    const auto bytes = f.store.accounted_bytes();
    const auto denial = run(f, sites);
    const bool same = refused && denial.starts_with("-ERR") && f.call(read) == old &&
        f.store.accounted_bytes() == bytes && f.call({"PEXPIRETIME", "h"}) == ":5000\r\n";
    const bool retry = f.call(write) == ":2\r\n" && f.call(read) == committed &&
        f.store.object_bytes() == kvobj_size(f.lookup(key));
    out.check(same && retry, "ZADD last node refused, same-object charge and retry");
}
#endif

static void quota(Results& out) {
    Fixture f;
    require(f.call({"PFADD", "h", "a", "b"}) == ":1\r\n", "dirty HLL");
    Client watcher{-1};
    const auto generation = watcher.next_watch_generation();
    require(f.sh.watch_add(key, &watcher, generation), "watch HLL");
    require(f.store.configure_maxmemory(true, 1, MaxmemoryPolicy::NoEviction, 1), "limit");
    const auto raw = f.call({"GET", "h"});
    const auto bytes = f.store.accounted_bytes();
    watcher.clear_watch_dirty();
    out.check(f.call({"PFCOUNT", "h"}) == ":2\r\n" && raw == f.call({"GET", "h"}) &&
              !watcher.watch_dirty() && bytes == f.store.accounted_bytes(), "PFCOUNT cache quota");
    f.sh.watch_remove(key, &watcher, generation);
}

static void history(Results& out) {
    Fixture f, newer;
    require(f.call({"PFADD", "h", "a"}) == ":1\r\n" &&
            newer.call({"PFADD", "h", "a", "b"}) == ":1\r\n", "two dirty images");
    const auto raw = newer.lookup(key)->str_value();
    auto* value = kvobj_new_string(key, raw);
    void* record = nullptr;
    require(value && f.store.atomic_prepare_plain(key, hash, 3, record) &&
            f.store.atomic_admit(key, value), "prepare newer PFADD");
    f.store.atomic_install_plain(hash, key, record, value, 2);
    f.store.atomic_set_read_context(1, 4);
    Client watcher{-1};
    const auto generation = watcher.next_watch_generation();
    require(f.sh.watch_add(key, &watcher, generation), "watch across cut");
    watcher.clear_watch_dirty();
    const auto count = f.call({"PFCOUNT", "h"});
    const bool clean = !watcher.watch_dirty();
    f.store.atomic_finish_plain();
    out.check(count == ":1\r\n" && clean && f.store.find_resident(hash, key)->str_value() == raw,
              "older PFCOUNT preserves newer PFADD");
    out.check(f.call({"PFCOUNT", "h"}) == ":2\r\n" &&
              hll::cache_valid(f.store.find_resident(hash, key)->str_value()) &&
              watcher.watch_dirty(), "current PFCOUNT refreshes after cut");
    f.sh.watch_remove(key, &watcher, generation);
}
int main() {
    require(command_registry_init(false), "registry");
    Results out;
#ifndef TOMO_STRICT_ENGINE
    zset(out);
#endif
    quota(out);
    history(out);
    return out.finish();
}
