// Exercise each non-list destructor with real expanded command payloads,
// including a stream group and a set reader that survives the logical cut.
#include "src/core/server.h"
#include <cstdio>
using namespace tomo;
namespace {
void need(bool ok, const char* reason) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", reason);
        std::exit(1);
    }
}
using Words = std::vector<std::string>;
std::string run(Shard& shard, const Words& words) {
    Op op;
    for (auto& word : words) need(op.push_arg(Slice(word)), "argv");
    op.spec = command_lookup(op.cmd_name());
    need(op.spec && op.spec->handler, "handler");
    op.hash = FlatStore::hash_key(op.arg(words[0] == "XGROUP" ? 2 : 1));
    op.mark_no_borrow();
    op.spec->handler(shard, op);
    std::string reply(op.reply.data(), op.reply.size());
    if (reply.starts_with("-")) std::fprintf(stderr, "%s", reply.c_str());
    need(!reply.empty() && !reply.starts_with("-"), "setup command");
    return reply;
}
void expanded() {
    Shard shard;
    auto& s = shard.store();
    shard.set_cached_now_ms(1000);
    const auto baseline = s.accounted_bytes();
    const unsigned n = FlatStore::kMinCap;
    const std::string large(n * n, 'x');
    for (auto i = 0u; i < n; ++i) {
        const auto id = std::to_string(i);
        run(shard, {"HSET", "h", id, large});
        run(shard, {"SADD", "s", id + large});
        run(shard, {"ZADD", "z", id, id + large});
        run(shard, {"XADD", "x", std::to_string(i+1) + "-0", "field", large});
    }
    run(shard, {"HEXPIRE", "h", "60", "FIELDS", "1", "1"});
    run(shard, {"XGROUP", "CREATE", "x", "group", "0"});
    for (auto i = 0u; i < n; ++i)
        run(shard, {"XGROUP", "CREATECONSUMER", "x", "group", std::to_string(i)});
    run(shard, {"XREADGROUP", "GROUP", "group", "0", "STREAMS", "x", ">"});
    need(run(shard, {"XPENDING", "x", "group"}).starts_with("*4\r\n:" +
             std::to_string(n) + "\r\n"), "all stream entries pending");
    auto* set = s.find_no_touch(FlatStore::hash_key(Slice("s")), Slice("s"));
    need(set && set->encoding() == Enc::Extern, "expanded set");
    auto held = static_cast<SetVal*>(set->external_ptr())->pin_table();
    need(held->size() == n, "real pin");
    const auto charged = s.accounted_bytes();
    s.detach_flush(-1, true);
    need(!s.size() && !s.flush_join() && charged == s.accounted_bytes(), "cut");
    unsigned turns = 0, pinned = 0;
    while (s.reclaim_due() && turns < n*n) {
        ++turns;
        if (!s.reclaim_step()) ++pinned;
        if (s.reclaim_due() == 1 && pinned) break;
    }
    need(turns < n*n && turns >= 4*n && pinned && !s.flush_join() &&
         s.reclaim_due() == 1 && held->size() == n, "other payloads drained around pin");
    held.reset();
    unsigned final = 0;
    while (s.reclaim_step() && final < n*n) ++final;
    need(final == n + 1 && s.flush_join() && s.accounted_bytes() == baseline,
         "one set member per turn and all charges released");
    std::printf("PASS expanded hash, stream, zset and set turns=%u pinned=%u last=%u\n",
                turns, pinned, final);
}

void deadlines() {
    Shard shard;
    auto& s = shard.store();
    shard.set_cached_now_ms(1000);
    const auto populate = [&] {
        run(shard, {"HSET", "h", "f", "1"});
        run(shard, {"HPEXPIRE", "h", "100", "FIELDS", "1", "f"});
        run(shard, {"PEXPIRE", "h", "200"});
        need(s.expire_count() == 1 && s.field_expire_count() == 1, "both deadlines");
    };
    populate();
    const auto charge = s.calendar_bytes();
    s.detach_flush(0, false);
    need(charge && s.calendar_bytes() == charge && !s.expire_count() &&
         !s.field_expire_count(), "both deadlines detached");
    populate(); // Same key, same times, distinct physical word.
    const auto room = s.capacity();
    for (size_t i = 0; i < room && s.reclaim_due(); ++i)
        need(s.reclaim_step(), "retire hash after refile");
    need(!s.flush_busy() && !s.reclaim_due() && s.expire_count() == 1 &&
         s.field_expire_count() == 1 && s.calendar_bytes() == charge, "refiled token survived");
    shard.set_cached_now_ms(1101);
    s.active_expire(FlatStore::kMinCap);
    need(!s.size() && s.field_expired() == 1 && !s.calendar_bytes(), "exactly one field fire");
    std::puts("PASS same deadline recreated for key and field, one fire, no residual calendar");
}

void sparse_primary() {
    if constexpr (kSingleDatabase) return;
    FlatStore s(1u << 16);
    const Slice key("only", 4, 255);
    const auto h = s.hash_key(key);
    const auto empty = s.resident_estimate();
    auto put = [&](Slice k, int value) {
        auto* object = kvobj_new_int(k, value);
        need(object && s.insert(s.hash_key(k), object) == FlatStore::InsertResult::Inserted,
             "insert across populations");
    };
    put(key, 1);
    // Nothing per slot of the table: only the places of its one key (db_index.h).
    need(s.resident_estimate() == empty + s.object_bytes() + s.database_index_bytes() &&
         s.database_index_bytes() < 1024, "the first database needs its index only");
    need(s.snapshot_prepare(1, 1) == FlatStore::SnapshotWriteResult::Ready, "prepare");
    put(Slice("side"), 2);
    need(s.snapshot_mark(0, 1), "mark after second namespace");
    s.snapshot_cancel();
    need(s.rehashing(), "arm source migration");
    s.detach_flush(255, false);
    need(!s.find_no_touch(h, key) && s.size() == 1, "only primary hidden");
    put(key, 3);
    while (s.rehashing()) s.active_expire(0);
    need(s.reclaim_step() && !s.flush_busy() && !s.reclaim_step(),
         "one sparse primary key costs one withdrawal");
    need(s.find_no_touch(h, key)->int_value() == 3 &&
         s.find_no_touch(s.hash_key(Slice("side")), Slice("side"))->int_value() == 2,
         "both databases after migration");
    for (unsigned i = 0; i < 16384; ++i) {
        const auto name = std::to_string(i);
        put(Slice(name), i);
    }
    s.detach_flush(255, false);
    need(s.reclaim_step() && !s.flush_busy() && s.size() == 16385, "large sibling untouched");
    put(key, 4);
    s.detach_flush(-1, false);
    // One key by its index, the others in the order of the slots, eight slots a look.
    unsigned steps = 0;
    for (; s.flush_busy(); ++steps) need(s.reclaim_step(), "mixed FLUSHALL");
    need(steps >= 16386 && steps <= 16386 + s.capacity() / 8, "a step takes a key or eight slots");
    need(!s.size() && !s.reclaim_step(), "both generations empty");
    std::puts("PASS sparse primary, prepared second namespace, rehash and mixed FLUSHALL");
}

void resize(bool cancel) {
    FlatStore s(FlatStore::kMinCap);
    const unsigned n = FlatStore::kMinCap;
    auto put = [&](unsigned i, int64_t generation) {
        auto name = std::to_string(i);
        const Slice key(name);
        auto* value = kvobj_new_int(key, generation, 2000 + i);
        need(s.insert(FlatStore::hash_key(key), value) == FlatStore::InsertResult::Inserted,
             "insert during resize");
    };
    for (unsigned i = 0; i < n; ++i) put(i, 1);
    while (s.snapshot_prepare(1, 1) == FlatStore::SnapshotWriteResult::Pending) {}
    need(s.snapshot_mark(0, 1), "snapshot mark");
    s.detach_flush(-1, false);
    need(!s.reclaim_step() && !s.size(), "frozen source");
    const auto cap = s.capacity();
    for (unsigned i = 0; i < n*n; ++i) {
        if (!cancel && i == n) s.snapshot_cancel();
        put(i, 2);
    }
    if (cancel) s.snapshot_cancel();
    need(s.capacity() > cap && s.flush_busy(), "detached words through growth");
    for (unsigned i = 0; i < s.capacity() && s.reclaim_due(); ++i)
        need(s.reclaim_step(), "stale generation cleanup");
    need(s.size() == n*n && s.expire_count() == n*n && !s.reclaim_due() &&
         !s.flush_busy(), "deadline ownership");
    unsigned visited = 0;
    s.for_each([&](KvObj* v) {
        need(v->int_value() == 2, "old value resurrected");
        ++visited;
    });
    need(visited == n*n, "each physical key returned once");
    s.detach_flush(-1, false);
    auto remaining = s.capacity();
    while (remaining-- && s.reclaim_step()) {}
    need(!s.size() && !s.reclaim_due() && !s.flush_busy() && !s.accounted_bytes(),
         "second generation returned to zero");
    std::printf("PASS snapshot cancel, resize and second generation frozen=%d\n", cancel);
}
}

int main() {
    need(command_registry_init(false), "registry");
    expanded();
    deadlines();
    sparse_primary();
    resize(false);
    resize(true);
}
