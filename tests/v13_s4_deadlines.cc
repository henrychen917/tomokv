// Every time that ends a sleep (docs/design/sleep-and-wakeup.md, "Times"): in-memory fused workers, and the actual
// selection of the next deadline with a frozen monotonic clock. Times of the wall clock are read
// with the real one, so they are checked to 5 ms.
#include "src/core/io_loop.h"
#include <cassert>
#include <cstdio>
#include <memory>

namespace tomo {
struct CoreConcurrencyTest {
    static constexpr uint64_t ms = 1000000, now = 1234 * ms;
    unsigned failures = 0;
    Server server;
    IoLoop io;
    ExLoop ex;

    template<class Loop> static uint64_t until(Loop& loop, uint64_t t) {
        if constexpr (requires { loop.idle_deadline_ns(t); })
            return loop.idle_deadline_ns(t);
        else
            return t + ms * loop.idle_timeout_ms(t / 1000);
    }
    void check(bool ok, const char* name) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
        failures += !ok;
    }
    void expect(const char* name, uint64_t ns, uint64_t t = now) {
        auto actual = until(io, t);
        std::printf("expected=%llu actual=%llu ", (unsigned long long)ns,
                    (unsigned long long)(actual - t));
        check(actual == t + ns, name);
    }
    void none(const char* name) {
        const auto actual = until(io, now);
        std::printf("expected=none actual=%llu ", (unsigned long long)actual);
        check(actual == UINT64_MAX, name);
    }
    void about(const char* name, uint64_t delay_ms) {
        const auto actual = until(io, now);
        const uint64_t left = actual == UINT64_MAX ? actual : (actual - now) / ms;
        std::printf("expected=%llu ms actual=%llu ms ", (unsigned long long)delay_ms, (unsigned long long)left);
        check(left <= delay_ms && left + 5 >= delay_ms, name);
    }
    static int64_t wall() {
        timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    }
    // Times of the wall clock, further away than the 50 ms that every sleep once had as its limit.
    void wall_times() {
        constexpr int64_t hour = 3600000;
        auto& shard = *io.self_->shards().front();
        auto& store = shard.store();
        int64_t begin = wall();
        shard.set_cached_now_ms(begin);
        const Slice key("ttl", 3);
        const auto h = store.hash_key(key);
        assert(store.insert(h, kvobj_new_string(key, Slice("v", 1), begin + hour)) == FlatStore::InsertResult::Inserted);
        // The calendar sorts by digits of the time, so a far key comes nearer in a few steps.
        unsigned steps = 0;
        int64_t at = begin;
        while (store.expire_count() && steps < 20) {
            const int64_t next = store.next_expiry_ms();
            if (next > at) ++steps;
            at = std::max(at, next);
            shard.set_cached_now_ms(at + (at == begin + hour));
            while (store.next_expiry_ms() <= at && store.expire_count()) store.active_expire(1);
        }
        std::printf("steps=%u ", steps);
        check(!store.expire_count() && at >= begin + hour && at <= begin + hour + 1 && steps < 8,
              "expiry in an hour takes a few wakes, and the last is in time");
        none("nothing is left to expire");
        begin = wall();
        shard.set_cached_now_ms(begin);
        assert(store.insert(h, kvobj_new_string(key, Slice("v", 1), begin + 200)) == FlatStore::InsertResult::Inserted);
        const auto far = until(io, now) - now;
        check(far > 50 * ms && far <= 200 * ms, "expiry in 200 ms");
        store.erase(h, key);
        for (int step = 0; step < 100000 && store.next_expiry_ms() == 0; ++step) store.active_expire(1);  // tables shrink
        none("the key is gone");

        // The save schedule: `save 3600 1`, by the elected worker. Without a schedule there is nothing to look at.
        io.save_cron_writer_ = true;
        io.save_cron_beat_ms_ = now / ms + 3;
        none("changes, but no schedule");
        server.live_save_armed_.fetch_or(Server::kSaveConfigured);
        expect("the schedule has not been looked at since a change", 3 * ms);
        server.save_changed_.store(false);
        none("no change, no time");
        io.save_look_.at_s = wall() / 1000 + 3600;
        const auto save = (until(io, now) - now) / ms;
        check(save > 3598000 && save <= 3600000, "a clause that has its changes, at its time");
        io.save_look_.soon = true;
        expect("a save under way: once a second", 3 * ms);
        io.save_look_ = {};
        server.live_save_armed_.fetch_and(uint8_t(~Server::kSaveConfigured));
        io.save_cron_writer_ = false;
        server.save_changed_.store(true);
    }
    // The cron beats while there is something to do, and at rest it leaves the first client's time.
    void cron_rest() {
        io.client_cron_started_ = true;
        io.client_cron_beat_ms_ = now / ms + 7;
        io.receive_rests_ = true;
        expect("cron, not at rest", 7 * ms);
        io.cron_round_.rests = true;
        none("cron at rest");
        io.cron_round_.due_ms = now / ms + 90000;
        expect("the time of a client, at rest", 90000 * ms);
        io.receive_rests_ = false;
        expect("memory to give back: the beat", 7 * ms);
        io.receive_rests_ = true;
        io.cron_round_ = {};
        io.client_cron_started_ = false;
    }
    void run() {
        Config cfg;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.strict_order = kStrictBuild;
        cfg.shards = 16;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.save.clear();
        assert(server.prepare_boot(cfg) && server.init(cfg) && server.nthreads() == 8);
        command_bind_server(&server);
        auto& self = server.thread(0);
        assert(self.init_task_inbox_local_fused());
        ex.self_ = io.self_ = &self;
        ex.srv_ = io.srv_ = &server;
        ex.refresh_live_config();
        io.bind_fused_executor(&ex);
        io.cached_now_ms_ = now / ms;
        io.client_cron_started_ = true;
        io.client_cron_beat_ms_ = now / ms + 7;
        expect("client cron even with stretched net", 7 * ms);
        io.client_cron_started_ = false;
        io.climon_armed_cached_ = Server::kClimonPause;
        io.climon_pause_deadline_ms_ = now / ms + 4;
        expect("PAUSE", 4 * ms);
        io.climon_armed_cached_ = 0;
        using Kind = IoLoop::DeferredTimerKind;
        auto add = [&](Kind kind, unsigned delay) {
            io.deferred_timers_.push_back({nullptr, 0, delay ? now / ms + delay : 0, 0, {}, kind});
        };
        add(Kind::WaitZero, 6);
        expect("WAIT", 6 * ms);
        add(Kind::AcceptRetry, 5);
        expect("accept", 5 * ms);
        add(Kind::ReceiveEof, 3);
        expect("EOF has no progress clock", 5 * ms);
        add(Kind::ReceiveFin, 0);
        expect("FIN retries short reads", ms);
        io.deferred_timers_.pop_back();
        add(Kind::TrackingOn, 0);
        expect("TRACKING", ms);
        io.deferred_timers_.clear();
        none("nothing to wait for");
        wall_times();
        cron_rest();
        io.client_cron_beat_ms_ = now / ms + 7;
        io.client_cron_started_ = true;
        expect("elapsed service debited", 6100000, now + 900000);
        expect("due now", 0, now + 7 * ms);

        io.client_cron_started_ = false;
        server.climon_set_pause(now / ms + 1, Server::kPauseAll, now / ms);
        io.climon_refresh_armed();
        assert(io.climon_pause_armed());
        expect("armed PAUSE", ms);
        ++io.cached_now_ms_;
        io.climon_release_pause();
        check(!io.climon_pause_armed() && !server.climon_pause_end_ms(), "PAUSE expired");
        Client closing(-1);
        closing.mark_closing();
        io.mark_active(&closing);
        expect("close grace audit", ms);
        closing.append_fill("+OK\r\n", 5);
        closing.swap_buffers();
        closing.set_send_inflight(true);
        io.client_cron_started_ = true;
        expect("plain close has an outstanding send", 7 * ms);
        closing.set_tls_slot(0);
        expect("TLS close still needs an audit", ms);
        closing.set_tls_slot(Client::kNoTlsSlot);
        closing.set_send_inflight(false);
        expect("plain close still needs submission", ms);
        io.client_cron_started_ = false;
        io.active_.erase(&closing);

        // IO publishes an Issued WAIT and owns its only completion. SWAPDB
        // cannot require the timer to expire, especially for timeout zero.
        for (auto command : {"WAIT", "WAITAOF", "GET"}) {
            Client client(-1);
            client.set_id(1);
            client.set_ifid_thread(0);
            self.add_client(&client);
            auto* op = client.rob().acquire<false>();
            assert(op && op->push_arg(Slice(command, std::strlen(command))));
            op->spec = command_lookup(op->arg(0));
            assert(op->spec);
            const bool local = op->spec->flags & CmdFlags::DeferredLocal;
            if (local) {
                assert(op->push_arg(Slice("1")));
                if (!std::strcmp(command, "WAITAOF")) assert(op->push_arg(Slice("1")));
                assert(op->push_arg(Slice("0")));
                assert(io.deferred_timer_start(&client, 0, Kind::WaitZero, 0, 0, {}));
                client.set_blocked(true);
                io.barrier_arm(&client, BarrierOwner::Wait);
            }
            op->state.store(OpState::Issued, std::memory_order_release);
            client.rob().publish();
            check(multidb_io_drained(self) == local, command);
            if (local) {
                assert(!io.deferred_timer_pass(now / ms) && client.blocked());
                io.deferred_timers_.front().deadline_ms = now / ms + 1;
                io.timers_due_ms_ = 0;  // as for every change of an entry in place
                expect("finite WAIT family", ms);
                check(io.deferred_timer_pass(now / ms + 1) == 1 && op->replied() &&
                      op->state.load() == OpState::Done && !client.blocked() &&
                      io.pending_serve_.size() == 1 && io.pending_serve_.front() == &client,
                      "timer delivered to writer");
                io.pending_serve_.clear();
                io.active_.erase(&client);
            }
            self.remove_client(&client);
        }
        // A held EXEC has no timer or CQE of its own. Leave one owner outstanding,
        // then apply the real mailbox and require a final pass before sleeping again.
        server.set_hz(server.client_hz());
        const auto version = server.live_config_snapshot(self.id()).version;
        for (uint32_t i = 1; i < server.nthreads(); ++i)
            server.tracking_config_applied(i, server.live_config_snapshot(i).version);
        assert(version && !server.tracking_config_ready(version));
        io.tracking_exec_until_ = version;
        expect("EXEC polls pending tracking owner", ms);
        ex.refresh_live_config();
        assert(server.tracking_config_ready(version));
        expect("EXEC tracking ready requires another pass", 0);
        check(!io.tracking_exec_until_, "EXEC tracking poll disarmed");

        // Only active_ retains this closing connection. Its parked WAIT must not
        // hide an older unfinished write on the same ROB.
        Client hidden(-1), swapper(-1);
        hidden.set_ifid_thread(self.id());
        swapper.set_ifid_thread(self.id());
        for (const char* name : {"SET", "WAIT"}) {
            Op* op = hidden.rob().acquire<false>();
            assert(op && op->push_arg(Slice(name, std::strlen(name))));
            op->spec = command_lookup(op->arg(0));
            assert(op->spec);
            op->state.store(OpState::Issued);
            hidden.rob().publish();
        }
        io.barrier_arm(&hidden, BarrierOwner::Wait);
        hidden.set_blocked(true);
        hidden.mark_closing();
        io.mark_active(&hidden);
        server.database_boundary_begin(swapper, self.id(), 0);
        constexpr auto drain = BoundaryStage::DatabaseIoDrain;
        assert(server.boundary_stage() == drain && multidb_io_drained(self));
        io.boundary_pass_begin();
        io.database_control_pass();
        check(!server.boundary_acked(self.id(), drain), "closing WAIT retains older write");
        hidden.rob().at(0).state.store(OpState::Done);
        io.database_control_pass();
        check(server.boundary_acked(self.id(), drain), "closing WAIT alone allows ACK");
        server.database_boundary_end(swapper, 0);
        io.active_.erase(&hidden);
        command_bind_server(nullptr);
    }
};
}
int main() {
    assert(tomo::command_registry_init(false));
    auto test = std::make_unique<tomo::CoreConcurrencyTest>();
    test->run();
    return test->failures != 0;
}
