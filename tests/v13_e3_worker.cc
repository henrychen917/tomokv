// One owner, a frozen command clock and the production registry. Nothing
// listens, runs a worker thread or offers requests over a connection.
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#include "src/cmd/xshard.cc"
#include "src/core/io_loop.h"
#include <cassert>
#include <cstdio>
#include <memory>

namespace tomo {
struct CoreConcurrencyTest {
    Server server;
    ExLoop ex;
    Ring ring;

    void command(std::initializer_list<std::string_view> args, std::string_view expect) {
        Op op;
        op.reset();
        for (auto arg : args) assert(op.push_arg(Slice(arg)));
        op.hash = FlatStore::hash_key(op.arg(1));
        op.shard = 0;
        op.spec = command_lookup(op.arg(0));
        assert(op.spec);
        op.mark_no_borrow();
        op.spec->handler(server.shard(0), op);
        assert(std::string_view(op.reply.data(), op.reply.size()) == expect);
    }
    void timeout(BlockingKind kind, int64_t due) {
        auto& self = *ex.self_;
        auto& shard = server.shard(0);
        Client waiter(-1);
        waiter.set_id(8);
        auto* op = waiter.rob().acquire<false>();
        assert(op);
        if (kind == BlockingKind::Blpop) {
            for (auto arg : {"BLPOP", "absent", "1"}) assert(op->push_arg(Slice(arg, std::strlen(arg))));
        } else {
            for (auto arg : {"XREAD", "BLOCK", "1", "STREAMS", "absent", "0"})
                assert(op->push_arg(Slice(arg, std::strlen(arg))));
        }
        op->spec = command_lookup(op->arg(0));
        assert(op->spec);
        op->state.store(OpState::Issued);
        waiter.rob().publish();
        auto* state = new BlockingState;
        state->server = &server;
        state->client = &waiter;
        state->op_id = 0;
        state->kind = kind;
        state->active_tasks.store(1); // hold delivery while inspecting the timeout winner
        state->deadline_ms = due;
        state->phase.store(BlockingPhase::Parked);
        BlockingKey key;
        key.key = "absent";
        key.hash = FlatStore::hash_key(Slice("absent"));
        key.shard = 0;
        state->keys.push_back(key);
        assert(blocking_registry_get(shard, true)->add(shard, *state, 0));
        assert(blocking_owner_deadline(self, due + 1) == due);
        assert(blocking_owner_cycle(server, self, ring, due, true));
        assert(state->phase == BlockingPhase::Completed && state->unblock_reply == 1);
        assert(!shard.has_blocking_waiters());
        blocking_state_release(state);
    }

    uint32_t service() {
        ExLoop::MaintenanceTurn turn(ex, false, false);
        const auto before = turn.state.spent;
        const auto work = ex.spend_maintenance();
        assert(turn.state.spent - before <= rounds::width);
        return work;
    }

    void run() {
        Config cfg;
        cfg.shards = 16;
        cfg.databases = 16;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.save.clear();
        assert(server.prepare_boot(cfg) && server.init(cfg) && server.nthreads() == 8);
        command_bind_server(&server);
        auto& self = server.thread(server.worker_of_shard(0));
        assert(self.init_task_inbox_local_fused());
        ex.self_ = &self;
        ex.srv_ = &server;
        ex.refresh_live_config();
        constexpr int64_t start = 10000, due = start + 6;
        auto& shard = server.shard(0);
        auto& s = shard.store();
        shard.set_cached_now_ms(start);
        constexpr unsigned keys = 1000000, fields = 4096;
        for (unsigned i = 0; i < keys; ++i) {
            const auto name = std::to_string(i);
            auto* o = kvobj_new_string(Slice(name), Slice("v"), due - 1);
            assert(o && s.insert(FlatStore::hash_key(Slice(name)), o) == FlatStore::InsertResult::Inserted);
        }
        for (unsigned i = 0; i < fields; ++i) {
            const auto field = std::to_string(i);
            command({"HSET", "hash", field, "v"}, ":1\r\n");
            command({"HPEXPIRE", "hash", "6", "FIELDS", "1", field}, "*1\r\n:1\r\n");
        }
        while (s.next_expiry_ms() <= start) assert(s.active_expire(rounds::width));
        assert(s.size() == keys + 1 && s.expire_count() == keys && s.field_expire_count() == 1);
        shard.publish_size();
        assert(server.databases().swap(0, 1));
        const auto map = server.databases().capture();
        assert(map[1] == 0 && map[0] == 1);
        assert(s.published_database_counts(map[1]) == ((uint64_t{keys} << 32) | (keys + 1)));
        assert(!s.published_database_counts(map[0]) && s.next_expiry_ms() == due);
        assert(server.databases().swap(0, 1));

        assert(s.snapshot_prepare(1, start) == FlatStore::SnapshotWriteResult::Ready);
        assert(s.snapshot_mark(0, start));
        ex.cached_now_ms_ = due;
        service();
        assert(s.size() == keys + 1 && s.expire_count() == keys && !s.field_expired());
        timeout(BlockingKind::Blpop, due);
        std::atomic<uint64_t> pause{UINT64_MAX};
        auto* prior = client_pause_expiry_clock.exchange(&pause);
        s.snapshot_cancel();
        shard.set_cached_now_ms(due);
        service();
        timeout(BlockingKind::Xread, due);
        assert(s.size() == keys + 1 && !s.field_expired());
        client_pause_expiry_clock.store(prior);
        ex.cached_now_ms_ = due + 1;
        const size_t bytes = s.calendar_bytes();
        assert(service() == rounds::width);
        assert(s.expire_count() < keys && s.field_expired() && s.field_expired() < fields);
        shard.set_cached_now_ms(due + 1);
        command({"SETEX", "probe", "60", "v"}, "+OK\r\n");
        command({"GET", "probe"}, "$1\r\nv\r\n");
        timeout(BlockingKind::Blpop, due + 1);
        timeout(BlockingKind::Xread, due + 1);
        uint64_t turns = 1;
        while (s.size() > 1 || s.next_expiry_ms() <= ex.cached_now_ms_) {
            const uint32_t n = service();
            assert(n && n <= rounds::width && ++turns <= keys + fields);
        }
        command({"GET", "probe"}, "$1\r\nv\r\n");
        assert(s.expire_count() == 1 && !s.field_expire_count() && s.field_expired() == fields);
        assert(s.erase(FlatStore::hash_key(Slice("probe")), Slice("probe")));
        assert(!s.calendar_bytes() && !s.size());
        const auto& stats = s.calendar_stats();
        assert(stats.key_overdue_ms == 1 && stats.field_overdue_ms == 1);
        std::printf("PASS owner burst keys=%u fields=%u bytes=%zu recovery_turns=%lu "
                    "key_overdue_ms=%lu field_overdue_ms=%lu action_ns_max=%lu service_ns_max=%lu\n",
                    keys, fields, bytes, turns, stats.key_overdue_ms.load(),
                    stats.field_overdue_ms.load(), stats.action_ns.load(), stats.service_ns.load());
        std::puts("PASS capture PAUSE SWAPDB GET SETEX BLPOP XREADGROUP");
        command_bind_server(nullptr);
    }
};
}  // namespace tomo

int main() {
    assert(tomo::command_registry_init(false));
    std::make_unique<tomo::CoreConcurrencyTest>()->run();
}
