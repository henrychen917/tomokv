// No owner loop, clock beat or listener. Drive real mutations and read the
// published RESP row at the owner boundary. Also drive both census producers.
#include "src/core/server.h"
#include "src/cmd/cmdmeta.h"
#include <cassert>
#include <cstdio>
#include <memory>
#include <string>

static int64_t wall;
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    if (id != CLOCK_REALTIME || !wall) return __real_clock_gettime(id, ts);
    *ts = {wall / 1000, (wall % 1000) * 1000000};
    return 0;
}

namespace tomo {
void multi_database_stats(Shard&, DatabaseStatsTable&, uint64_t cut, uint64_t origin_conn_id);
}

namespace {
using namespace tomo;
unsigned checks, failures;

void check(const char* label, const std::string& actual, const std::string& expected) {
    ++checks;
    if (actual == expected) return;
    ++failures;
    std::fprintf(stderr, "FAIL %s\n  expected %s  observed %s", label, expected.c_str(),
                 actual.c_str());
}

struct Fixture {
    KvBlockCache blocks;
    Server server;
    explicit Fixture(bool armed) {
        Config cfg;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.shards = 16;
        cfg.read_local = armed;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.save.clear();
        assert(server.prepare_boot(cfg) && server.init(cfg) && server.nthreads() == 8);
        command_bind_server(&server);
        for (unsigned i = 0; i < server.nshards(); ++i) {
            auto& store = server.shard(i).store();
            if (armed) {
                assert(store.prepare_read_local());
                store.configure_read_local(true, {nullptr, [](void*, void* owner, void* p, size_t n,
                    ReadLocalRetireSink::ReclaimFn reclaim) { reclaim(owner, p, n); }, &blocks});
            }
        }
        set_time(now_realtime_ms());
    }
    ~Fixture() {
        command_bind_server(nullptr);
        blocks.release_all();
    }
    void set_time(int64_t ms) {
        wall = ms;
        for (unsigned i = 0; i < server.nshards(); ++i) server.shard(i).set_cached_now_ms(ms);
        assert(now_realtime_ms() == ms);
    }
    std::string key_on(int sid, const char* prefix) {
        for (unsigned i = 0; i < kNumBuckets; ++i) {
            auto k = prefix + std::to_string(i);
            if (server.router().shard_of(FlatStore::hash_key(Slice(k))) == sid) return k;
        }
        std::abort();
    }
    void mutate(std::initializer_list<std::string> args, std::string_view reply = "+OK\r\n") {
        Op op;
        op.reset();
        for (const auto& arg : args) assert(op.push_arg(Slice(arg)));
        op.spec = command_lookup(op.cmd_name());
        assert(op.spec);
        multidb_stamp(server, op, 0);
        op.mark_no_borrow();
        op.hash = FlatStore::hash_key(op.key());
        op.shard = server.router().shard_of(op.hash);
        auto& shard = server.shard(op.shard);
        op.spec->handler(shard, op);
        assert(std::string_view(op.reply.data(), op.reply.size()) == reply);
        shard.publish_size();
    }
    enum Path { Published, Fields, Transaction };
    void row(const char* label, unsigned keys, unsigned expires, uint64_t ttl,
             Path path = Published, unsigned subexpiry = 0) {
        Op op;
        op.reset();
        assert(op.push_arg(Slice("INFO")) && op.push_arg(Slice("KEYSPACE")));
        op.spec = command_lookup(op.cmd_name());
        assert(op.spec);
        if (path == Published) {
            assert(!command_config_routes_all_shards(op));
            op.spec->handler(server.shard(0), op);
        } else {
            DatabaseStatsTable table{};
            for (unsigned sid = 0; sid < server.nshards(); ++sid) {
                auto& sh = server.shard(sid);
                if (path == Fields) multidb_stats(sh, table);
                else multi_database_stats(sh, table, server.atomic_snapshot(), 0);
            }
            command_info_with_databases(server, op, table);
        }
        std::string body = "# Keyspace\r\n";
        if (keys)
            body += "db0:keys=" + std::to_string(keys) + ",expires=" + std::to_string(expires) +
                    ",avg_ttl=" + std::to_string(ttl) + ",subexpiry=" + std::to_string(subexpiry) +
                    "\r\n";
        check(label, {op.reply.data(), op.reply.size()},
              "$" + std::to_string(body.size()) + "\r\n" + body + "\r\n");
    }
    void run() {
        const auto a = key_on(0, "a"), b = key_on(0, "b"), c = key_on(1, "c");
        const auto start = wall;
        auto at = [start](int offset) { return std::to_string(start + offset); };
        row("empty", 0, 0, 0);
        mutate({"SET", a, "v", "PXAT", at(100)});
        row("first filing", 1, 1, 100);
        mutate({"SET", b, "v", "PXAT", at(101)});
        row("single shard floor", 2, 2, 100);
        mutate({"SET", c, "v", "PXAT", at(102)});
        // (100+101+102)/3 = 101. Rounding on shard zero loses the deciding ms.
        row("cross-shard remainder", 3, 3, 101);
        mutate({"PEXPIREAT", b, at(100)}, ":1\r\n");
        row("same local floor", 3, 3, 100);
        mutate({"GETEX", b, "PXAT", at(101)}, "$1\r\nv\r\n");
        row("GETEX refresh", 3, 3, 101);
        mutate({"SET", a, "new", "KEEPTTL"});
        row("KEEPTTL", 3, 3, 101);
        mutate({"PERSIST", b}, ":1\r\n");
        row("PERSIST", 3, 2, 101);
        mutate({"SET", a, "plain"});
        row("overwrite", 3, 1, 102);
        mutate({"PEXPIREAT", b, at(10)}, ":1\r\n");
        row("reuse TTL slot", 3, 2, 56);
        set_time(start + 20);
        row("elapsed resident on one shard", 3, 2, 36);
        row("elapsed census", 3, 2, 36, Fields);
        row("elapsed EXEC", 3, 2, 36, Transaction);
        set_time(start + 56);
        row("mean exactly now", 3, 2, 0);
        set_time(start + 60);
        row("negative mean", 3, 2, 0);
        mutate({"GET", b}, "$-1\r\n");
        row("lazy reap", 2, 1, 42);
        set_time(start + 102);
        row("key deadline equality", 2, 1, 0);
        auto& second = server.shard(1);
        set_time(start + 103);
        assert(second.active_expire(kGenthreadExBatchOps) && !second.store().size());
        second.publish_size();
        row("active reap", 1, 0, 0);
        const auto max = std::to_string(INT64_MAX);
        const auto remaining = INT64_MAX - wall;
        mutate({"SET", a, "x", "PXAT", max});
        row("maximum", 1, 1, remaining);
        mutate({"SET", b, "x", "PXAT", max});
        row("two maxima", 2, 2, remaining);
        mutate({"SET", key_on(0, "d"), "x", "PXAT", max});
        row("wide local sum", 3, 3, remaining);
        row("wide census", 3, 3, remaining, Fields);
        row("wide EXEC", 3, 3, remaining, Transaction);
        auto& first = server.shard(0);
        first.store().clear();
        row("old row until FLUSH publication", 3, 3, remaining);
        first.publish_size();
        row("FLUSH", 0, 0, 0);
        mutate({"SET", a, "x", "PX", "7"});
        row("first after FLUSH", 1, 1, 7);
        auto& store = first.store();
        // The table may still be on its way to a smaller one, for which a cut waits.
        while (store.snapshot_prepare(1, wall) == FlatStore::SnapshotWriteResult::Pending) {}
        assert(store.snapshot_prepare(1, wall) == FlatStore::SnapshotWriteResult::Ready &&
               store.snapshot_mark(0, wall));
        store.clear_during_snapshot();
        row("old row until capture FLUSH publication", 1, 1, 7);
        first.publish_size();
        row("capture FLUSH", 0, 0, 0);
        store.snapshot_cancel();
    }
};
}  // namespace

int main() {
    assert(command_registry_init(false));
    for (bool armed : {false, true}) {
        const auto checked = checks, failed = failures;
        std::make_unique<Fixture>(armed)->run();
        std::printf("db=%u armed=%d checks=%u failures=%u\n", tomo::kSingleDatabase ? 1 : 16,
                    armed, checks - checked, failures - failed);
    }
    return failures != 0;
}
