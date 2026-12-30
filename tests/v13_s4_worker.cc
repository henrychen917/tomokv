// Drive the registered blocking sweep, the TTL owner and the actual IO
// sleep inventory with in-memory workers and kernel doorbells only.
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#include "src/cmd/xshard.cc"
#include "src/core/io_loop.h"
#include "tests/post_from.h"
#include <cassert>
#include <cstdio>
#include <memory>
#include <optional>
#include <thread>

// Freeze the blocker and expiry tests. CLOCK_MONOTONIC and the kernel waits stay real.
static thread_local int64_t wall_ms = -1;
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t clock, timespec* ts) {
    if (clock != CLOCK_REALTIME || wall_ms < 0) return __real_clock_gettime(clock, ts);
    *ts = {wall_ms / 1000, wall_ms % 1000 * 1000000 + 250000};
    return 0;
}

namespace tomo {
struct CoreConcurrencyTest {
    SignalDoorbell stop;
    Server server;
    IoLoop io;
    ExLoop ex;
    Ring source;

    void initialize(bool epoll) {
        Config cfg;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.shards = 16;
        cfg.strict_order = kStrictBuild;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.net_io = epoll ? NetIoEngine::Epoll : NetIoEngine::Uring;
        cfg.save.clear();
        auto cpus = hw::affinity();
        assert(cpus.size() >= 8);
        cpus.resize(8);
        assert(server.prepare_boot(cfg, {cpus, {}, {}}));
        assert(server.init(cfg));
        assert(server.nthreads() == 8);
        command_bind_server(&server);
        auto& self = server.thread(server.worker_of_shard(0));
        assert(self.init_task_inbox_local_fused());
        ex.self_ = io.self_ = &self;
        ex.srv_ = io.srv_ = &server;
        ex.refresh_live_config();
        io.bind_fused_executor(&ex);
        io.epoll_ = g_ring_epoll_mode = epoll;
        assert(stop.init() && source.init(8) && io.ring_.init(8));
        if (epoll) {
            assert(io.ep_.init());
            assert(io.ep_.add(stop.fd(), EPOLLIN, ur_tag(UrKind::Shutdown, nullptr)));
            assert(io.ep_.add(io.ring_.wake_fd(), EPOLLIN, ur_tag(UrKind::Wake, nullptr)));
        }
        self.set_ring(&io.ring_);
        io.boundary_pass_begin();
        io.notify_config_version_ = server.dispatch_version();
        io.climon_armed_cached_ = server.climon_armed();
        io.client_cron_started_ = true;
        io.client_cron_beat_ms_ = UINT64_MAX;
        assert(!io.idle_work_pending(nullptr));
    }
    ~CoreConcurrencyTest() {
        io.self_->set_ring(nullptr);
        command_bind_server(nullptr);
    }
    void take_wake() {
        if (io.epoll_) {
            // The doorbell of the signal in blocking() stays up beside it.
            int wakes = 0;
            for (int left = io.ep_.wait(0); left--;) wakes += ur_kind(io.ep_.event(left).data.u64) == UrKind::Wake;
            assert(wakes == 1);
            io.ring_.drain_wake_fd();
        } else assert(io.ring_.submit_and_wait() >= 0);
        assert(io.ring_.for_each_cqe([](io_uring_cqe* e) {
            assert(ur_kind(e->user_data) == UrKind::Wake);
        }) == 1);
    }
    void controls() {
        auto& self = *io.self_;
        auto& deadlines = server.idle_deadlines(self.id());
        uint64_t fired = 0;
        auto arm = [&](auto source, uint64_t generation, uint64_t ns) {
            assert(server.arm_idle_deadline(self.id(), source, generation, ns,
                [](void* c, uint64_t g) { *static_cast<uint64_t*>(c) += g; }, &fired));
        };
        constexpr uint64_t t = 1000000000;
        using D = IdleDeadlines;
        arm(D::ShortVisit, 1, t + 4);
        self.arm_blocked();
        assert(io.idle_deadline_ns(t) == t + 4);
        std::thread early([&]{ arm(D::ShortVisit, 2, t + 2); });
        early.join();
        take_wake();
        assert(!deadlines.cancel(D::ShortVisit, 1));
        assert(io.idle_deadline_ns(t) == t + 2);
        arm(D::Pull, 3, t + 3);
        arm(D::Seal, 4, t);
        take_wake();
        assert(deadlines.service(t) == 1 && fired == 4);
        assert(deadlines.service(t + 1) == 0);
        assert(deadlines.service(t + 2) == 1 && fired == 6);
        assert(deadlines.service(t + 3) == 1 && fired == 9);
        assert(deadlines.next() == UINT64_MAX);
        server.set_hz(ClientHz::kMax);
        take_wake();
        assert(io.idle_work_pending(nullptr));
        io.notify_config_version_ = server.dispatch_version();
        assert(io.idle_deadline_ns(t) == UINT64_MAX);  // hz alone wakes nobody: the cron rests here
        io.backoff_accept(UrKind::Accept);
        assert(!io.deferred_timers_.empty());
        server.client_accepted();
        server.client_released();
        take_wake();
        assert(io.idle_work_pending(nullptr));
        ++io.accept_generation_; // consumed return must not rearm a retired listener
        assert(!io.deferred_timer_pass(0) && io.deferred_timers_.empty());
        assert(!io.idle_work_pending(nullptr));
        self.clear_blocked();
        std::puts("PASS shorten, stale cancel, seal, pull, B3, hz, descriptor return");
    }
    void inventory() {
        auto& self = *io.self_;
        auto* groups = server.wb_group_thread(self.id());
        assert(groups);
        const auto notify = groups->notify;
        groups->notify = [](void*, Client*) {};
        auto ready = [&]{ return io.idle_work_pending(groups); };
        for (bool parked : {false, true}) {
            if (parked) self.arm_blocked();
            auto check = [&](auto post, auto drain) {
                assert(!ready());
                post();
                assert(ready());
                if (parked) {
                    assert(source.submit_and_reap() >= 0);
                    take_wake();
                }
                drain();
                assert(!ready());
            };
            check([&] { assert(post_from<Door::Release>(self, 0, {7, nullptr}, source, self.sig())); },
                  [&] { assert(self.drain_releases([](auto){}) == 1); });
            check([&] { assert(post_from<Door::Client>(self, 0, nullptr, source, self.sig())); },
                  [&] { assert(self.drain_clients([](auto){}) == 1); });
            check([&] { assert(self.post_client_transfer(0, {}, source, self.sig())); },
                  [&] { assert(self.drain_client_transfers([](auto){}) == 1); });
            check([&] {
                assert(self.ready().set(ReadyMask::kSlots - 1));
                if (self.parked()) send_wake(source, self.sig(), self.ring());
            }, [&] { assert(self.ready().take(ReadyMask::kWords - 1)); });
            for (auto* flag : {&groups->routes.missed_notice, &self.stop_flag(),
                               &fused_owner_bells[self.id()].runnable}) {
                flag->store(true);
                assert(ready());
                flag->store(false);
            }
            io.receive_work_pending_ = true;
            assert(ready());
            io.receive_work_pending_ = false;
            assert(!ready());
            self.clear_blocked();
        }
        Client overflow(-1);
        std::vector<std::unique_ptr<Client>> clients;
        for (unsigned i = 0; i < ReadyMask::kSlots; ++i) {
            clients.emplace_back(std::make_unique<Client>(-1));
            assert(self.assign_wb_slot(clients.back().get()) == i);
        }
        assert(self.assign_wb_slot(&overflow) == ThreadCtx::kNoWbSlot);
        self.arm_blocked();
        assert(post_from<Door::Client>(self, 0, &overflow, source, self.sig()) && ready());
        assert(source.submit_and_reap() >= 0);
        take_wake();
        assert(self.drain_clients([&](Client* c){ assert(c == &overflow); }) == 1);
        for (unsigned i = 0; i < ReadyMask::kSlots; ++i) self.release_wb_slot(i);
        self.clear_blocked();
        std::puts("PASS readiness before and after arm, including ReadyMask overflow");
        groups->notify = notify;
    }
    // Each count alone: a timer return with nothing to do, a door raised without a message, a message
    // that is late but sent, and work that no door showed. A peer that has not ended its pass since
    // holds the verdict back. The last two: a peer takes the step that this worker sleeps for, or starts
    // the slow command that held replies wait behind, after the timer and before the look. Both ring only
    // those who stand in a line, so the worker stays in it until the check is over.
    void withhold() {
        auto& self = *io.self_;
        auto& stats = server.idle_stats(self.id());
        auto pass = [&](uint32_t work) {
            if (io.epoll_ && io.ep_.wait(0) == 1) io.ring_.drain_wake_fd();
            io.ring_.for_each_cqe([&](io_uring_cqe* e) {
                if (ur_kind(e->user_data) == UrKind::Wake) self.sig().wakes_recv++;
            });
            if (stats.audit_state() != IdleStats::Off) io.idle_audit_pass(stats, work, false);
        };
        auto peers = [&] {
            for (uint32_t i = 0; i < server.nthreads(); ++i)
                if (i != self.id()) server.thread(i).sig().iterations++;
        };
        auto& peer = server.thread((self.id() + 1) % server.nthreads());
        auto* const groups = server.wb_group_thread(self.id());
        assert(groups);
        wblat::Binding bound(groups);
        const auto watched = [&](unsigned id) -> uint64_t& { return groups->watched[id >> 6]; };
        const uint64_t peer_bit = uint64_t{1} << (peer.id() & 63);
        auto in_line = [&] {
            const auto& word = server.wb_group_thread(0)->routes.waiting_ios[self.id() >> 6];
            return server.step_sleepers().any() || (word.load() >> (self.id() & 63) & 1);
        };
        enum Case { Nothing, Silent, Late, Hidden, Cut, Step, Slow };
        for (Case what : {Nothing, Silent, Late, Hidden, Cut, Step, Slow}) {
            std::optional<StepSleep> step;
            std::optional<wblat::SlowWait> slow;
            if (what == Slow) watched(peer.id()) |= peer_bit;
            step.emplace(server.step_sleepers(), stats, self.id(), what == Step);
            self.arm_blocked();
            slow.emplace(groups, stats, self.id());
            assert(!io.idle_work_pending(nullptr));
            if (what == Silent || what == Late || what == Cut) {
                std::thread no_hint([&] {
                    LoopSignals sig{};
                    assert(self.post_task_quiet(0, {nullptr, 0, 0, nullptr}, sig));
                });
                no_hint.join();
            }
            int result;
            for (unsigned attempt = 1; ; ++attempt) {
                result = io.epoll_ ? io.ep_.wait_ns(1000) : io.ring_.submit_and_wait_ns(1, 1000);
                std::fprintf(stderr, "timer epoll=%d case=%d attempt=%u result=%d\n",
                             io.epoll_, what, attempt, result);
                if (result != -EINTR || attempt == 3) break;
                self.clear_blocked();
                self.arm_blocked();
            }
            assert(result == (io.epoll_ ? 0 : -ETIME));
            const uint64_t missing = stats.wakes_missing, unannounced = stats.work_unannounced;
            io.idle_timer_return(nullptr, UINT64_MAX);
            slow.reset();
            step.reset();           // the pass ends
            assert(self.parked());  // a producer still in its pass must send
            assert(in_line() == (what == Step || what == Slow));
            if (what == Step || what == Slow)
                std::thread([&] {
                    Ring mine;  // a ring belongs to the thread that made it
                    assert(mine.init(8));
                    peer.set_ring(&mine);
                    uint64_t owners[2] = {};
                    owners[self.id() >> 6] = uint64_t{1} << (self.id() & 63);
                    if (what == Step) server.ring_step_sleepers(peer.id(), owners);
                    else wblat::wake_slow_waiters(server, peer, mine);
                    assert(mine.submit_and_reap() >= 0);
                    peer.set_ring(nullptr);
                }).join();
            if (what == Nothing) {
                pass(0);
                io.idle_audit_pass(stats, 0, true);
            } else {
                for (int i = 0; i < 3; ++i) pass(1);
                // The message of the last two is sent already, and can end the check.
                assert(stats.audit_state() != IdleStats::Off || what == Step || what == Slow);
                if (what == Late) {
                    LoopSignals producer{};
                    send_wake(source, producer, self.ring());
                    assert(source.submit_and_reap() >= 0);
                }
                if (what == Cut) {  // a cut visit puts the bit back before the batch rings
                    self.task_notify_.restore(0, 1);
                    LoopSignals producer{};
                    self.flush_task_notify(0, source, producer);
                    assert(!producer.wakes_sent && self.task_notify_.take(0));
                }
                peers();
                for (int i = 0; i < 3; ++i) pass(1);
            }
            assert(stats.audit_state() == IdleStats::Off && !self.parked() && !in_line());
            watched(peer.id()) &= ~peer_bit;
            fused_owner_bells[self.id()].runnable.store(false);
            assert(stats.wakes_missing == missing + (what == Silent));
            assert(stats.work_unannounced == unannounced + (what == Hidden));
            if (what == Silent || what == Late || what == Cut) assert(self.drain_tasks_unmasked([](auto){}) == 1);
        }
        assert(stats.timer_returns == 7);
        std::puts("PASS timer returns: silent door and hidden work counted once, a late message and a taken step not");
    }
    // A writer sleeps because the census barrier refused it. The state that held the barrier ends on
    // another worker: that worker must wake the writer.
    void census() {
        auto& self = *io.self_;
        auto& peer = server.thread((self.id() + 1) % server.nthreads());
        assert(server.census_barrier_raise());
        self.arm_blocked();
        assert(!server.atomic_credit_wait_arm(self.id()));
        std::thread other([&] {
            Ring mine;  // a ring belongs to the thread that made it
            assert(mine.init(8));
            peer.set_ring(&mine);
            blocking_bind_executor(&server, &peer, &mine);
#if TOMO_STRICT_BUILD
            auto* reader = new MultiExecState;
            reader->server = &server;
            reader->census_barrier.store(true);
            destroy_multi_state(reader);
#else
            server.census_barrier_lower();
#endif
            blocking_bind_executor(nullptr, nullptr, nullptr);
            assert(mine.submit_and_reap() >= 0);
            peer.set_ring(nullptr);
        });
        other.join();
        pollfd bell{io.ring_.wake_fd(), POLLIN, 0};
        assert(io.epoll_ ? ::poll(&bell, 1, 0) == 1 : io.ring_.submit_and_wait_ns(1, 1000000) != -ETIME);
        take_wake();
        self.clear_blocked();
        assert(server.atomic_line_ready(self.id()));
        std::puts("PASS a census barrier that ends anywhere wakes the writer it refused");
    }
    void boundary() {
        auto& self = *io.self_;
        Client swapper(-1), waiting(-1);
        swapper.set_id(1);
        waiting.set_id(2);
        for (auto* c : {&swapper, &waiting}) {
            c->set_ifid_thread(self.id());
            self.add_client(c);
        }
        auto* wait = waiting.rob().acquire<false>();
        assert(wait && wait->push_arg(Slice("WAIT")) && wait->push_arg(Slice("1")) &&
               wait->push_arg(Slice("0")));
        wait->spec = command_lookup(wait->arg(0));
        wait->state.store(OpState::Issued);
        waiting.rob().publish();
        waiting.set_blocked(true);
        io.barrier_arm(&waiting, BarrierOwner::Wait);
        assert(io.deferred_timer_start(&waiting, 0, IoLoop::DeferredTimerKind::WaitZero, 0, 0, {}));
        assert(!server.database_boundary_begin(swapper, self.id(), 0));
        io.boundary_pass_begin();
        assert(io.database_control_pass());
        assert(server.boundary_acked(self.id(), BoundaryStage::DatabaseIoDrain));
        // Hold a remote ACK. An infinite local WAIT cannot obstruct our
        // own ACK or BLPOP, and each consumed dirty bell must re-arm.
        assert(server.boundary_stage() == BoundaryStage::DatabaseIoDrain);
        blocking();
        assert(!io.deferred_timer_pass(now_ns() / 1000000) && waiting.blocked());
        auto ack_peers = [&](BoundaryStage stage) {
            for (uint32_t i = 0; i < server.nthreads(); ++i)
                if (i != self.id()) server.boundary_ack(i, stage);
            assert(io.database_control_pass());
        };
        ack_peers(BoundaryStage::DatabaseIoDrain);
        assert(server.boundary_stage() == BoundaryStage::DatabaseExDrain);
        io.boundary_pass_begin();
        ack_peers(BoundaryStage::DatabaseExDrain);
        assert(server.boundary_stage() == BoundaryStage::DatabaseRun);
        assert(server.databases().swap(0, 1) && waiting.blocked());
        server.database_boundary_end(swapper, 0);
        assert(!server.database_boundary_active());
        assert(io.deferred_timer_cancel(&waiting));
        for (auto* c : {&swapper, &waiting}) self.remove_client(c);
        std::puts("PASS SWAPDB through both ACK stages with WAIT 1 0");
    }
    void blocking() {
        auto& self = *io.self_;
        auto& shard = server.shard(0);
        Client waiter(-1);
        waiter.set_id(8);
        auto* op = waiter.rob().acquire<false>();
        assert(op && op->push_arg(Slice("BLPOP")) && op->push_arg(Slice("absent")) &&
               op->push_arg(Slice("1")));
        op->spec = command_lookup(op->arg(0));
        op->state.store(OpState::Issued);
        waiter.rob().publish();
        auto* state = new BlockingState;
        state->server = &server;
        state->client = &waiter;
        state->op_id = 0;
        state->kind = BlockingKind::Blpop;
        state->active_tasks.store(1); // pin final IO offer for inspection
        wall_ms = now_realtime_ms();
        state->deadline_ms = now_realtime_ms() + 1;
        state->phase.store(BlockingPhase::Parked);
        BlockingKey key;
        key.key = "absent";
        key.hash = FlatStore::hash_key(Slice("absent"));
        key.shard = 0;
        state->keys.push_back(key);
        assert(blocking_registry_get(shard, true)->add(shard, *state, 0));
        assert(blocking_owner_deadline(self, state->deadline_ms + 9) == state->deadline_ms);
        const uint64_t t = 1000000000;
        assert(io.idle_deadline_ns(t) <= t + 1000000);
        for (int repeat = 0; repeat < 2; ++repeat) {
            self.arm_blocked();
            assert(!io.idle_work_pending(nullptr));
            shard.set_blocking_dirty();
            send_wake(source, self.sig(), self.ring());
            assert(source.submit_and_reap() >= 0);
            take_wake();
            assert(io.idle_work_pending(nullptr));
            self.clear_blocked();
            assert(blocking_owner_cycle(server, self, source, state->deadline_ms - 1, false));
            // C1p cannot serve a FIFO inside the database drain. It must
            // re-publish the debt. Consume that signal before re-arming.
            assert(server.database_waiters_held() && io.idle_work_pending(nullptr));
            assert(shard.take_blocking_dirty());
            assert(!shard.blocking_dirty_pending() && state->phase == BlockingPhase::Parked);
        }
        wall_ms = state->deadline_ms;
        assert(blocking_owner_cycle(server, self, source, state->deadline_ms, true));
        assert(state->phase == BlockingPhase::Completed && state->unblock_reply == 1);
        assert(!shard.has_blocking_waiters());
        blocking_state_release(state);
        wall_ms = -1;
        auto previous = std::signal(SIGTERM, [](int) { signal_doorbell_notify(); });
        assert(previous != SIG_ERR && std::raise(SIGTERM) == 0);
        assert(std::signal(SIGTERM, previous) != SIG_ERR && signal_doorbell_wait(0));
        if (io.epoll_) {
            assert(io.ep_.wait(0) == 1 && ur_kind(io.ep_.event(0).data.u64) == UrKind::Shutdown);
        } else {
            assert(io.ring_.submit_and_wait() >= 0);
            assert(io.ring_.for_each_cqe([](auto* c) {
                assert(ur_kind(c->user_data) == UrKind::Shutdown);
            }) == 1);
        }
        assert(server.boundary_stage() == BoundaryStage::DatabaseIoDrain);
        std::puts("PASS SIGTERM on a held SWAPDB boundary");
        std::puts("PASS dirty re-arm and BLPOP reached service at the deadline");
    }
    void expiry() {
        auto& shard = server.shard(0);
        constexpr int64_t cut = 10000;  // the next two ticks stay in the same radix digit
        wall_ms = cut;
        shard.set_cached_now_ms(cut);
        Op set;
        set.reset();
        for (auto s : {"SET", "ttl", "v", "PX", "1"})
            assert(set.push_arg(Slice(s, std::strlen(s))));
        set.hash = FlatStore::hash_key(set.arg(1));
        set.shard = 0;
        set.spec = command_lookup(set.arg(0));
        set.spec->handler(shard, set);
        assert(shard.store().expire_count());
        constexpr uint64_t t = 1000000000;
        auto service = [&](int64_t now) {
            ex.cached_now_ms_ = wall_ms = now;
            ExLoop::MaintenanceTurn turn(ex, false, false);
            return ex.spend_maintenance();
        };
        assert(io.idle_deadline_ns(t) == t + 1750000);
        service(cut + 1);
        assert(shard.store().expire_count() == 1 && shard.store().find_resident(set.hash, set.key()));
        assert(io.idle_deadline_ns(t) == t + 750000);
        wall_ms = cut + 2;
        assert(io.idle_deadline_ns(t) == t);
        assert(service(wall_ms) && !shard.store().expire_count() &&
               !shard.store().find_resident(set.hash, set.key()));
        std::puts("PASS idle TTL opportunity reached active expiry");
        // A key of the next hour, and somebody sets the wall clock: the sleeper hears of it and reads it again.
        shard.set_cached_now_ms(wall_ms);
        set.reset();
        for (auto s : {"SET", "ttl", "v", "PX", "3600000"})
            assert(set.push_arg(Slice(s, std::strlen(s))));
        set.hash = FlatStore::hash_key(set.arg(1));
        set.shard = 0;
        set.spec = command_lookup(set.arg(0));
        set.spec->handler(shard, set);
        auto& self = *io.self_;
        self.arm_blocked();
        const uint64_t asleep = io.idle_deadline_ns(t);
        assert(asleep > t + 50000000);
        wall_ms += 3600001;
        server.wake_for_clock();
        take_wake();
        assert(io.idle_deadline_ns(t) == t);
        self.clear_blocked();
        assert(service(wall_ms) && !shard.store().expire_count());
        wall_ms = -1;
        std::puts("PASS a set wall clock wakes a sleeper, and its key expires");
    }
};
}
int main() {
    assert(tomo::command_registry_init(false));
    for (bool epoll : {false, true}) {
        auto f = std::make_unique<tomo::CoreConcurrencyTest>();
        f->initialize(epoll);
        f->controls();
        f->inventory();
        f->withhold();
        f->census();
        f->boundary();
        f->expiry();
    }
}
