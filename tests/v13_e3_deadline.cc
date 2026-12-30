// Exercise the actual S4 minimum with a reproducible wall/monotonic phase.
// No listener or runtime worker is started.
#include "src/core/io_loop.h"
#include <cassert>
#include <cstdio>
#include <memory>

static constexpr int64_t wall = 10000;
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t clock, timespec* ts) {
    if (clock != CLOCK_REALTIME) return __real_clock_gettime(clock, ts);
    *ts = {wall / 1000, 250000};
    return 0;
}

namespace tomo {
struct CoreConcurrencyTest {
    Server server;
    IoLoop io;
    ExLoop ex;
    unsigned failed = 0;
    unsigned run() {
        Config cfg;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.shards = 16;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.save.clear();
        assert(server.prepare_boot(cfg) && server.init(cfg) && server.nthreads() == 8);
        command_bind_server(&server);
        auto& self = server.thread(server.worker_of_shard(0));
        assert(self.init_task_inbox_local_fused());
        ex.self_ = io.self_ = &self;
        ex.srv_ = io.srv_ = &server;
        ex.refresh_live_config();
        io.bind_fused_executor(&ex);
        ex.cached_now_ms_ = wall;
        constexpr uint64_t stamp = 1000000000;
        auto delay = [&] { return io.idle_deadline_ns(stamp) - stamp; };
        const uint64_t empty = delay();
        assert(empty > 10000000);
        auto test = [&](const char* label, uint64_t expected) {
            const auto actual = delay();
            std::printf("%s %s expected=%lu actual=%lu ns\n", actual == expected ? "PASS" : "FAIL",
                        label, expected, actual);
            failed += actual != expected;
        };
        auto& s = server.shard(0).store();
        s.set_cached_now_ms(wall);
        const Slice key("ttl", 3);
        const auto h = s.hash_key(key);
        auto* o = kvobj_new_string(key, Slice("v", 1), wall + 8);
        assert(o && s.insert(h, o) == FlatStore::InsertResult::Inserted);
        test("absolute expiry", 8750000);
        assert(s.set_expire(h, key, wall + 2) == FlatStore::TtlResult::Updated);
        test("earlier expiry", 2750000);
        assert(s.persist(h, key) == FlatStore::TtlResult::Updated);
        test("cancel last", empty);
        command_bind_server(nullptr);
        return failed;
    }
};
}
int main() {
    return std::make_unique<tomo::CoreConcurrencyTest>()->run() != 0;
}
