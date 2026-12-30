// A frozen expiry front need not imply an idle worker. Distinguish
// destruction due from setup commands from expiration of the live hash.
#define main e3_worker_main
#include "v13_e3_worker.cc"
#undef main

namespace tomo {
struct FusedDrainTest {
    static void run(CoreConcurrencyTest& f) {
        Config cfg;
        cfg.shards = 16;
        cfg.databases = 16;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.save.clear();
        auto& server = f.server;
        assert(server.prepare_boot(cfg) && server.init(cfg));
        command_bind_server(&server);
        auto& ex = f.ex;
        ex.self_ = &server.thread(server.worker_of_shard(0));
        ex.srv_ = &server;
        ex.refresh_live_config();
        auto& shard = server.shard(0);
        auto& s = shard.store();
        constexpr int64_t start = 10000, due = start + 6;
        shard.set_cached_now_ms(start);
        constexpr auto fields = FlatStore::kMinCap * FlatStore::kMinCap;
        for (unsigned i = 0; i < fields; ++i) {
            const auto field = std::to_string(i);
            f.command({"HSET", "hash", field, "v"}, ":1\r\n");
            f.command({"HPEXPIRE", "hash", "6", "FIELDS", "1", field}, "*1\r\n:1\r\n");
        }
        while (s.next_expiry_ms() <= start) assert(s.active_expire(rounds::width));
        assert(s.size() == 1 && s.field_expire_count() == 1 && s.next_expiry_ms() == due);
        const auto backlog = s.reclaim_due();
        assert(backlog && s.snapshot_prepare(1, start) == FlatStore::SnapshotWriteResult::Ready);
        assert(s.snapshot_mark(0, start));
        ex.cached_now_ms_ = due;
        unsigned turns = 0;
        while (s.reclaim_due()) {
            assert(f.service() && ++turns <= fields);
            assert(!s.field_expired() && s.size() == 1 && s.field_expire_count() == 1);
        }
        assert(!f.service());
        f.timeout(BlockingKind::Blpop, due);
        s.snapshot_cancel();
        std::atomic<uint64_t> pause{UINT64_MAX};
        auto* prior = client_pause_expiry_clock.exchange(&pause);
        shard.set_cached_now_ms(due);
        f.service();
        f.timeout(BlockingKind::Xread, due);
        assert(!s.field_expired() && s.size() == 1);
        client_pause_expiry_clock.store(prior);
        ex.cached_now_ms_ = due + 1;
        unsigned recovery = 0;
        while (s.size() || s.reclaim_due()) {
            assert(f.service() && ++recovery <= fields * 2);
        }
        assert(!s.field_expire_count() && s.field_expired() == fields && !s.calendar_bytes());
        std::printf("PASS frozen worker backlog=%u turns=%u expired=%u recovery=%u\n",
                    backlog, turns, fields, recovery);
        command_bind_server(nullptr);
    }
};
}  // namespace tomo

int main() {
    assert(tomo::command_registry_init(false));
    tomo::FusedDrainTest::run(*std::make_unique<tomo::CoreConcurrencyTest>());
}
