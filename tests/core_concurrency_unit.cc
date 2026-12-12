// Deterministic, serverless regressions for SURVIVING.md's src/core concurrency findings.
// No listener, executor loop, benchmark, sleeps, or probabilistic arming. The fixture has
// the gate's 16 shards / 6 IO + 2 EX geometry; LB also models up to 64 fused owners.
#include <atomic>
#include <chrono>
#include <csignal>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <sched.h>

#include "src/core/io_loop.h"
#include "src/core/shutdown_report.h"
#include "src/cmd/latency_tracking.h"

#if TOMO_STRICT_BUILD
// strict4gate: counts heap allocations made inside the owner's park/release bookkeeping
// (order::test_strict_alloc_scope); every other allocation passes straight to malloc.
// Every unaligned form is replaced as one family (malloc/free), so sanitizers never see a
// runtime operator new paired with this free; over-aligned forms stay the runtime's pair.
static std::atomic<uint64_t> g_strict4gate_scoped_allocs{0};
static void* strict4gate_allocate(std::size_t size) noexcept {
    if (tomo::order::test_strict_alloc_scope) g_strict4gate_scoped_allocs.fetch_add(1, std::memory_order_relaxed);
    return std::malloc(size ? size : 1);
}
void* operator new(std::size_t size) {
    if (void* p = strict4gate_allocate(size)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) {
    if (void* p = strict4gate_allocate(size)) return p;
    throw std::bad_alloc();
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return strict4gate_allocate(size); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return strict4gate_allocate(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
#endif

namespace tomo {
#if TOMO_STRICT_BUILD
extern std::atomic<uint32_t> debug_xread_hold, debug_xread_stage;
#endif
#ifdef TOMO_RLRELAX_TEST
// The release object set only emits fused traversal (split callers normally
// live in main.o). This fixture's broad/publication schedules also call split
// traversal. Emit it with this fixture's exact negative-control definitions.
template uint32_t IoLoop::visit_active_rotating<false, false, false>();
#endif
struct CoreConcurrencyTest {
    static void require(bool ok, const char* message) {
        if (!ok) {
            std::fprintf(stderr, "FAIL core concurrency: %s\n", message);
            // A negative control can fail while the executor is deliberately parked.
            // Do not run static condition-variable destructors with that waiter alive.
            std::_Exit(1);
        }
    }
    static Slice slice(const std::string& text) {
        return {text.data(), static_cast<uint32_t>(text.size())};
    }

    template <bool Fused = false>
    struct Fixture {
        Server server;
        std::unique_ptr<ExLoopT<Fused>[]> loops;
        IoLoop io;
        uint32_t source = Fused ? 0 : 6;
        uint32_t destination = Fused ? 1 : 7;
        uint32_t io_id = Fused ? 7 : 0;
        Fixture(bool load_balance = true, uint32_t thread_count = 8, uint32_t shard_count = 16,
                uint32_t databases = 1, uint32_t split_io = 6, bool read_local = false,
                int32_t key_damping = -1, unsigned atomic = 1, bool strict_order = false)
            : loops(std::make_unique<ExLoopT<Fused>[]>(thread_count)) {
            cpu_set_t cpus;
            CPU_ZERO(&cpus);
            require(sched_getaffinity(0, sizeof(cpus), &cpus) == 0, "affinity unavailable");
            std::string domain;
            std::vector<int> allowed;
            uint32_t count = 0;
            for (int cpu = 0; cpu < CPU_SETSIZE && count < 8; cpu++) {
                if (!CPU_ISSET(cpu, &cpus)) continue;
                if (count++) domain += '+';
                domain += std::to_string(cpu);
                allowed.push_back(cpu);
            }
            require(count == 8, "regression fixture requires eight allowed CPUs (no skip)");
            require(server.topo_.declare(domain.c_str()), "declare fixture topology");
            if constexpr (Fused) {
                // State-only logical owners may share an allowed CPU. No worker is started,
                // so 32/64-owner proofs need no wider affinity than the gate's eight CPUs.
                std::string place;
                for (uint32_t tid = 0; tid < thread_count; tid++) {
                    if (tid) place += ',';
                    place += "ifid@" + std::to_string(allowed[tid % allowed.size()]);
                }
                require(server.placement_.build_fused(server.topo_, place.c_str()),
                        "fused placement");
                io_id = thread_count - 1;
            } else {
                require(thread_count == 8, "split fixture retains gate geometry");
                require(
                    server.placement_.build_even(server.topo_, split_io, thread_count - split_io),
                    "split placement");
            }
            require(server.placement_.reserve_runtime_roles(thread_count),
                    "reserve placement roles");
            Config config;
            config.wb_policy = 1;  // State-only fixture: no kernel ring for policy-2 wakes.
            config.atomic = atomic;
            config.strict_order = strict_order;
            config.shards = shard_count;
            config.databases = databases;
            config.read_local = read_local;
            config.thread_mode = Fused ? ThreadMode::Fused : ThreadMode::Split;
            config.flip_auto = 0;
            config.key_lb = config.client_lb = load_balance ? 1 : 0;
            config.key_lb_damping = key_damping;
            config.save.clear();
            require(server.init(config), "initialize in-memory fixture");
            require(server.nshards() == shard_count && server.nthreads() == thread_count,
                    "fixture geometry");
            for (uint32_t tid = 0; tid < thread_count; tid++) {
                ThreadCtx& thread = server.thread(tid);
                require(Fused ? thread.init_task_inbox_local_fused()
                              : thread.init_task_inbox_local(server.placement().ifid_threads(),
                                                             server.placement().ex_threads()),
                        "initialize task lanes");
                auto& loop = loops[tid];
                loop.srv_ = &server;
                loop.self_ = &thread;
                loop.cached_now_ms_ = 1000;
                loop.lb_controller_armed_ = true;
                server.bind_owner_notify_pending(tid, &loop.notify_keyless_pending_);
                loop.refresh_live_config();
#if TOMO_STRICT_BUILD
                server.strict_iop().bind(tid, &loop.strict_wake_);
                loop.strict_bind_sleeper();  // as ExLoopT::init: the pre-sleep hook of Iop::prepare_park
#endif
            }
            io.strict_order_ = strict_order;
            io.srv_ = &server;
            io.self_ = &server.thread(io_id);
            io.lb_controller_armed_ = true;
        }
        uint32_t drain_owner() { return loops[source].drain_tasks(true); }
        int32_t sid() { return server.thread(source).shards().front()->id(); }
        std::string key(int32_t shard) {
            for (uint32_t i = 0; i < 100000; i++) {
                std::string name = "core-regression-" + std::to_string(i);
                if (server.router().shard_of(FlatStore::hash_key(slice(name))) == shard)
                    return name;
            }
            require(false, "could not synthesize shard key");
            return {};
        }
        void client(Client& client) {
            client.set_id(1);
            client.set_ifid_thread(io_id);
            client.set_wb_slot(server.thread(io_id).assign_wb_slot(&client));
        }
        void move(int32_t shard, bool range) {
            require(server.reserve_shard_capacity(destination, 1), "reserve incoming shard");
            Shard& physical = server.shard(shard);
            require(range ? server.transfer_bucket_range_quiesced(
                                physical.bucket_begin(), physical.bucket_end(), source, destination)
                          : server.transfer_shard_quiesced(shard, source, destination),
                    "ownership transfer must fire");
            require(server.worker_of_shard(shard) == destination, "destination owns shard");
        }
    };

    static Op& prepare(Client& client, std::initializer_list<Slice> args, Server& server) {
        Op* op = client.rob().acquire<false>();
        require(op != nullptr, "ROB acquisition");
        for (Slice arg : args) require(op->push_arg(arg), "append argument");
        op->spec = command_lookup(op->arg(0));
        require(op->spec != nullptr, "registered command");
        op->hash = FlatStore::hash_key(op->arg(1));
        op->shard = server.router().shard_of(op->hash);
        op->state.store(OpState::Issued, std::memory_order_release);
        return *op;
    }
    template <bool Fused>
    static std::string command(Fixture<Fused>& f, Client& client,
                               std::initializer_list<Slice> args) {
        Op& op = prepare(client, args, f.server);
        const uint64_t id = client.rob().dispatch_id();
        client.rob().publish();
        require(f.loops[f.server.worker_of_shard(op.shard)].execute(Task{&client, id, -1, nullptr}),
                "command execution");
        std::string reply;
        require(client.rob().drain(
                    [&](Op& done) { reply.assign(done.reply.data(), done.reply.size()); }) == 1,
                "command completed exactly once");
        return reply;
    }

#include "slowlog_completion_checks.inc"
#include "cmdtax_checks.inc"
#include "wave5_dispatch_checks.inc"

    static void watch_disconnect() {
        Fixture f;
        f.server.set_maxmemory_config(16 * 1024 * 1024, MaxmemoryPolicy::AllKeysLfu, 5);
        auto& owner = f.loops[f.source];
        owner.refresh_live_config();
        require(owner.maxmemory_enabled_, "positive maxmemory armed");
        const int32_t sid = f.sid();
        const std::string key = f.key(sid);
        Client client(-1);
        f.client(client);
        Op& op = prepare(client, {Slice("WATCH"), slice(key)}, f.server);
        // Logical WATCH pre-registers each possible physical alias so a later
        // swap can keep tracking an absent key. Assert the exact shard set.
        std::set<int32_t> expected;
        for (unsigned ns = 0; ns < f.server.cfg().databases; ++ns)
            expected.insert(
                f.server.router().shard_of(FlatStore::hash_key(Slice(key.data(), key.size(), ns))));
        MultiExecState* state = nullptr;
        require(multi_handle_io(f.server, client, op, f.io_id, state) == MultiIoAction::Dispatch &&
                    state && multi_dispatch_count(state) == expected.size(),
                "WATCH owner fragments prepared");
        std::set<int32_t> actual;
        for (unsigned i = 0; i < multi_dispatch_count(state); ++i)
            actual.insert(multi_dispatch_shard(state, i));
        require(actual == expected, "every physical WATCH alias has its owner");
        op.attach_multi_state(state);
        client.atomic_group_started();
        client.rob().publish();
        multi_dispatch_started(client, state);
        for (int32_t target : actual)
            require(f.loops[f.server.worker_of_shard(target)].execute(
                        multi_make_task(&client, 0, target, state)),
                    "WATCH alias executed");
        const auto drain_aliases = [&] {
            for (unsigned pass = 0; pass < 1000; ++pass) {
                bool pending = false;
                for (auto tid : f.server.placement().ex_threads()) {
                    f.loops[tid].service_multi_retries();
                    pending |= !f.loops[tid].multi_retries_.empty();
                }
                if (!pending) return;
            }
            require(false, "WATCH alias barriers failed to drain");
        };
        drain_aliases();
        std::vector<MultiExecState*> deferred;
        require(client.rob().drain([&](Op& done) { multi_retire(client, done, deferred); }) == 1,
                "WATCH replied successfully");
        require(deferred.empty() && f.server.shard(sid).has_watches(), "WATCH registration exists");
        require(!client.safe_to_release(), "watcher reference pins disconnected client");
        state = multi_prepare_close(f.server, client, f.io_id);
        require(state && multi_dispatch_count(state) == expected.size(),
                "disconnect cleanup prepared");
        multi_internal_dispatch_started(state);
        for (int32_t target : actual) {
            const Task cleanup = multi_make_task(nullptr, UINT64_MAX, target, state);
            require(multi_task_tagged(cleanup) && cleanup.client == nullptr,
                    "null tagged task armed");
            require(f.loops[f.server.worker_of_shard(target)].execute(cleanup),
                    "null tagged cleanup executed");
        }
        drain_aliases();
        for (int32_t target : actual)
            require(!f.server.shard(target).has_watches(), "cleanup removed physical alias");
        require(client.safe_to_release(), "cleanup removed watcher and released client");
    }

    inline static std::mutex pause_mutex;
    inline static std::condition_variable pause_cv;
    inline static bool done_hook_entered = false, done_hook_release = false;
    static void hold_done(Client*) {
        std::unique_lock lock(pause_mutex);
        done_hook_entered = true;
        pause_cv.notify_all();
        require(pause_cv.wait_for(lock, std::chrono::seconds(10), [] { return done_hook_release; }),
                "bounded Done hook release");
    }
    static void lifetime() {
        Fixture f;
        Client* client = new Client(-1);
        f.client(*client);
        f.server.client_accepted();
        const std::string key = f.key(f.sid());
        prepare(*client, {Slice("SET"), slice(key), Slice("new")}, f.server);
        client->rob().publish();
        ExLoop::test_after_done_ = hold_done;
        std::thread worker([&] {
            require(f.loops[f.source].execute(Task{client, 0, -1, nullptr}),
                    "paused executor completed");
        });
        {
            std::unique_lock lock(pause_mutex);
            require(
                pause_cv.wait_for(lock, std::chrono::seconds(10), [] { return done_hook_entered; }),
                "executor reached post-Done/pre-notification window");
        }
        require(client->rob().drain([](Op&) {}) == 1 && client->safe_to_release(),
                "IO backstop retired Done before notification");
        require(f.server.client_work_epoch(f.source) & 1, "executor lifetime scope is active");
        client->mark_closing();
        f.io.close_client(client);
        for (uint32_t i = 0; i < 4; i++) f.io.reap_dead();
        require(f.io.dead_next_.empty() && f.io.dead_ready_.empty() &&
                    f.server.live_clients() == 1 && !client->dead(),
                "close/reap held client across more than two IO iterations");
        {
            std::lock_guard lock(pause_mutex);
            done_hook_release = true;
        }
        pause_cv.notify_all();
        worker.join();
        ExLoop::test_after_done_ = nullptr;
        require(!(f.server.client_work_epoch(f.source) & 1), "executor tail finished");
        // Another pass can already be active: reclamation waits for the captured scope,
        // never for all executors to become idle simultaneously.
        Server::ClientWorkScope next_pass(f.server, f.source);
        f.io.close_client(client);
        require(f.server.live_clients() == 0 && f.io.dead_next_.size() == 1,
                "client released once captured executor scope ends");
        f.io.reap_dead();
        f.io.reap_dead();
        require(f.io.dead_ready_.empty(), "corpse reclaimed after channel grace");
    }

    static void close_cycle_timeout(int) {
        constexpr char message[] =
            "FAIL core concurrency: close pass did not return while peer epoch was held\n";
        const auto written = ::write(STDERR_FILENO, message, sizeof(message) - 1);
        (void)written;
        std::_Exit(1);
    }
    template <bool Fused, bool Reorder = false>
    static void close_cycle() {
        Fixture<Fused> f(false);
        IoLoop peer;
        peer.srv_ = &f.server;
        const uint32_t other = Fused ? 0 : 1;
        peer.self_ = &f.server.thread(other);
        unsigned empty_cq = 0;
        if constexpr (Fused) {
            f.io.fused_executor_ = &f.loops[f.io_id];
            peer.fused_executor_ = &f.loops[other];
            // The fused tail samples its CQ even with no work. Model an empty CQ
            // in memory; do not initialize a kernel ring or manufacture a completion.
            for (uint32_t tid : {f.io_id, other}) {
                auto& cq = f.loops[tid].ring_.raw()->cq;
                cq.khead = cq.ktail = &empty_cq;
            }
        }
        // Two IO passes own live map/client epochs while both connections close.
        // No listener, ring, clock-based arming or fake acknowledgement is needed.
        Client* clients[2];
        IoLoop* ios[] = {&f.io, &peer};
        for (unsigned i = 0; i < 2; ++i) {
            Client* c = clients[i] = new Client(-1);
            c->set_id(i + 1);
            c->set_ifid_thread(ios[i]->self_->id());
            c->set_wb_slot(ios[i]->self_->assign_wb_slot(c));
            c->mark_closing();
            f.server.client_accepted();
            ios[i]->mark_active(c);
        }
        std::optional<Server::DatabaseWorkScope> first(std::in_place, f.server, f.io_id);
        std::optional<Server::DatabaseWorkScope> second(std::in_place, f.server, other);
        require(
            (f.server.client_work_epoch(f.io_id) & 1) && (f.server.client_work_epoch(other) & 1),
            "both outer IO epochs armed");
        for (unsigned i = 0; i < 2; ++i) {
            require(clients[i]->safe_to_release() && !ios[i]->client_executor_quiesced(clients[i]),
                    "closing ROB is empty but peer epoch must still end");
            const uint32_t missing = ios[1 - i]->self_->id();
            require(ios[i]->client_work_fences_.at(clients[i]).epochs[missing] ==
                        f.server.client_work_epoch(missing),
                    "reciprocal close wait captured");
        }
        std::printf("ARMED close-cycle mode=%s reorder=%u: reciprocal IO epoch waits\n",
                    Fused ? "1s" : "2s", Reorder);
        std::fflush(stdout);
        struct sigaction action {
        }, previous{};
        action.sa_handler = close_cycle_timeout;
        sigemptyset(&action.sa_mask);
        require(sigaction(SIGALRM, &action, &previous) == 0, "install close-pass watchdog");
        alarm(5);  // PRE spins inside flush_ready; timeout is a loud FAIL, never success/skip.
        auto pass = [](IoLoop& io) {
            if constexpr (Reorder)
                io.r7_flush_ready<false, true, Fused>();
            else
                io.flush_ready<false, true, Fused>();
        };
        for (unsigned n = 0; n < 2; ++n) {
            for (auto* io : ios) pass(*io);
            require(f.server.live_clients() == 2 && !clients[0]->dead() && !clients[1]->dead(),
                    "bounded pass preserves both clients while peer scopes are live");
        }
        first.reset();
        pass(f.io);
        require(!clients[0]->dead(), "one ended epoch cannot waive the other peer");
        pass(peer);
        require(clients[1]->dead() && f.server.live_clients() == 1,
                "peer closes only after its captured epoch ends");
        second.reset();
        first.emplace(f.server, f.io_id);
        second.emplace(f.server, other);  // newer active epochs must not require global idle
        pass(f.io);
        require(clients[0]->dead() && f.server.live_clients() == 0,
                "next pass closes after captured epochs end, even with newer scopes active");
        for (auto* io : ios) {
            io->reap_dead();
            io->reap_dead();
            require(io->active_.size() == 0 && io->dead_ready_.empty() && io->dead_next_.empty(),
                    "both clients reclaimed after the normal corpse grace");
        }
        alarm(0);
        require(sigaction(SIGALRM, &previous, nullptr) == 0, "restore watchdog handler");
    }
    static void close_cycles() {
        close_cycle<false>();
        close_cycle<true>();
        close_cycle<true, true>();
    }

    inline static ExLoop* ack_loop = nullptr;
    inline static bool ack_entered = false;
    static void after_ack() {
        ack_entered = true;
        require(ack_loop->srv_->flip_acked(ack_loop->self_->id(), FlipStage::ExDrain),
                "ExDrain acknowledgement visible");
        require(ack_loop->lb_bytes_next_ms_ > ack_loop->cached_now_ms_,
                "due census finished BEFORE acknowledgement");
        // Model the coordinator replacing the vector at this exact safe point. Any
        // later census/shard walk in this tail now fails deterministically.
        ack_loop->self_->shards().assign(1, nullptr);
    }
    template <bool Fused, bool Reorder = false>
    static void dormant_continuation() {
        Fixture<Fused> f(false);
        unsigned empty_cq = 0;
        if constexpr (Fused) {
            f.io.fused_executor_ = &f.loops[f.io_id];
            auto& cq = f.loops[f.io_id].ring_.raw()->cq;
            cq.khead = cq.ktail = &empty_cq;
        }
        for (unsigned kind = 0; kind != 3; ++kind) {
            Client client(-1);
            f.client(client);
            prepare(client, {Slice("GET"), Slice("continuation")}, f.server);
            client.rob().publish();
            client.set_recv_armed(true);
            client.set_wb_dormant();
            if (kind == 0) client.set_blocked(true);
            if (kind == 1) client.barrier_acquire(BarrierOwner::Scatter);
            f.io.mark_active(&client);
            require(client.wb_dormant() && client.in_active() &&
                        client.rob().at(0).state.load() != OpState::Done,
                    "dormant continuation owns an unfinished IO retry");
            if constexpr (Reorder)
                f.io.template r7_flush_ready<false, true, Fused>();
            else
                f.io.template flush_ready<false, true, Fused>();
            require(client.in_active() == (kind != 2) && f.io.active_.size() == (kind != 2),
                    "WB dormancy retains blocked/barrier continuations, but parks ordinary waits");
            client.set_serve_pending(false);
            client.set_in_active(false);
            f.io.active_.v.clear();
        }
    }

    static void drain_ack() {
        dormant_continuation<false>();
        dormant_continuation<true>();
        dormant_continuation<true, true>();
        Fixture f;
        auto& loop = f.loops[f.source];
        loop.lb_sample_rate_ = f.server.lb_sample_rate();
        require(loop.lb_sample_rate_ && loop.lb_bytes_next_ms_ <= loop.cached_now_ms_,
                "census due on ordinary loop entry");
        auto owned = loop.self_->shards();
        f.server.flip_epoch_.store(1);
        f.server.flip_stage_.store(FlipStage::ExDrain, std::memory_order_release);
        ack_loop = &loop;
        ExLoop::test_after_drain_ack_ = after_ack;
        require(loop.owner_control_tail() != 0 && ack_entered, "mid-pass ExDrain fired");
        ExLoop::test_after_drain_ack_ = nullptr;
        loop.self_->shards() = owned;
        f.server.flip_stage_.store(FlipStage::Idle, std::memory_order_release);
    }

    static void route_order() {
        Fixture f;
        Client client(-1);
        f.client(client);
        const int32_t sid = f.sid();
        const std::string key = f.key(sid);
        require(command(f, client, {Slice("SET"), slice(key), Slice("old")}) == "+OK\r\n",
                "seed old value");
        Op& set = prepare(client, {Slice("SET"), slice(key), Slice("new")}, f.server);
        const uint32_t sampled_owner = f.server.worker_of_shard(set.shard);
        Task unpublished{&client, client.rob().dispatch_id(), -1, nullptr};
        require(sampled_owner == f.source && f.server.thread(sampled_owner).ex_inbound_quiesced(),
                "IO holds routed task while owner inbox is empty");
        f.server.lb_epoch_.store(1);
        f.server.lb_start_shard_drain();
        require(f.server.lb_stage() == LbStage::IoDrain && f.server.lb_dispatch_paused(),
                "producer barrier starts before executor barrier");
        for (uint32_t tid : f.server.placement().ifid_threads())
            if (tid != f.io_id) f.server.lb_ack(tid);
        require(!f.server.lb_begin_ex_drain(), "unpublished producer prevents ownership move");
        client.rob().publish();
        require(f.server.thread(sampled_owner)
                    .post_task_quiet(f.io_id, unpublished, f.server.thread(f.io_id).sig()),
                "publish old-route SET");
        f.server.lb_ack(f.io_id);
        require(f.server.lb_begin_ex_drain(), "all IO passed publication barrier");
        require(!f.loops[f.source].flip_quiesced(), "published old-route task prevents EX ack");
        require(f.loops[f.source].drain_tasks(true) == 1, "old owner executes SET before move");
        for (uint32_t tid : f.server.placement().ex_threads()) {
            require(f.loops[tid].flip_quiesced(), "executor fully drained");
            f.server.lb_ack(tid);
        }
        require(f.server.lb_all_ex_acked(), "both executor acknowledgements fired");
        f.move(sid, false);
        f.server.lb_stage_.store(LbStage::Idle, std::memory_order_release);
        require(client.rob().drain([](Op&) {}) == 1, "SET reply retired");
        require(command(f, client, {Slice("GET"), slice(key)}) == "$3\r\nnew\r\n",
                "following GET observes SET across ownership change");
    }

    template <bool Fused, bool DestinationAck>
    static void lb_continuous_arrivals() {
        Fixture<Fused> f;
        Client client(-1);
        f.client(client);
        // Drive the parser specialization used by stack3's active-client retry pass.
        // Arrivals enter the real buffer; no socket/ring or writeback loop is started.
        client.set_recv_armed(true);
        f.server.thread(f.io_id).clients().push_back(&client);
        command_client_connected(&client, "unit", "unit", false, 1);
        f.io.climon_track_client(&client);
        f.io.mark_active(&client);
        const uint32_t destination = Fused ? 0 : 1;
        f.server.lb_client_move_ = {client.id(), f.io_id, destination, 1};
        f.server.lb_coordinator_ = f.io_id;
        f.server.lb_epoch_.store(1);
        f.server.lb_deadline_ns_.store(now_ns() + LbAutotune::kMoveTimeoutNs);
        f.server.lb_stage_.store(LbStage::ClientDrain, std::memory_order_release);
        // This fixture begins at the next parse pass, after the preceding IO tail
        // observed ClientDrain. The real loop caches this ID at that tail.
        f.io.lb_pause_id_ = client.id();
        if constexpr (DestinationAck) f.server.lb_ack(destination);
        constexpr char request[] = "*1\r\n$4\r\nPING\r\n";
        uint32_t arrivals = 0;
        {
            // O1 removed v3's pending-IFID fence. Instead hold a real executor completion
            // after its reply retired: the ROB is empty but the Client lifetime fence is live.
            Op* completed = client.rob().acquire<false>();
            require(completed != nullptr, "publish completion before client drain");
            client.rob().publish();
            Server::ClientWorkScope unfinished(f.server, f.source);
            completed->state.store(OpState::Done, std::memory_order_release);
            require(client.rob().drain([](Op&) {}) == 1, "retire reply before executor scope ends");
            for (unsigned pass = 0; pass < 4 && f.server.lb_stage() == LbStage::ClientDrain;
                 pass++) {
                std::memcpy(client.rbuf() + client.rlen(), request, sizeof(request) - 1);
                client.commit_read(sizeof(request) - 1);
                arrivals++;
                require(f.io.template parse_and_dispatch < false,
                        Fused ? kGenthreadIfidBatchOps
                              : 0 > (&client) == IoLoop::DispatchResult::Progress,
                        "production parser visits held input");
                require(client.rpos() == 0 && client.rob().quiesced() && client.in_active() &&
                            client.migration_protocol_idle(),
                        "LB holds already-read input with EMPTY ROB on the active client");
                std::string error;
                require(!f.io.client_transfer_ready(&client, destination, error) &&
                            error == "connection has an unfinished executor completion",
                        "readiness rejects the actual outstanding executor lifetime fence");
                (void)f.io.lb_control_pass();
            }
            require(!f.server.lb_timed_out(), "pass bound fires before five-second guard");
            require(f.server.lb_stage() == LbStage::Idle && f.server.lb_client_refused() == 1,
                    "busy move MUST be refused within four passes of continuous arrivals");
            require(arrivals == 1,
                    "busy move refuses on the FIRST tail, even without destination ACK");
            std::string error;
            require(!f.io.client_transfer_ready(&client, destination, error) &&
                        error == "connection has an unfinished executor completion",
                    "refusal never weakens the lifetime fence");
        }
        require(
            f.server.lb_policy_->stall.refused[static_cast<size_t>(LbStallReason::Executor)] == 1,
            "diagnostic identifies the outstanding executor predicate");
#ifdef TOMO_LB_STALL_DEBUG
        require(f.server.lb_policy_->stall.parked_passes >= 1 &&
                    f.server.lb_policy_->stall.parked_bytes_max >= sizeof(request) - 1,
                "debug accounting saw the actual parked input");
        std::string info;
        f.server.lb_stall_info(info);
        require(info.find("tomokv_lbstall_debug:1\r\n") != std::string::npos &&
                    info.find("tomokv_lbstall_executor:1\r\n") != std::string::npos,
                "INFO exposes the armed diagnostic and refusing predicate");
#endif
        require(f.io.template parse_and_dispatch < false,
                Fused ? kGenthreadIfidBatchOps
                      : 0 > (&client) == IoLoop::DispatchResult::Progress &&
                            client.rpos() == client.rlen(),
                "refusal resumes the SAME buffered frames");
        uint32_t replies = 0;
        client.rob().drain([&](Op& op) {
            require(op.reply_code_ == static_cast<uint8_t>(ReplyCode::Pong) ||
                        std::string(op.reply.data(), op.reply.size()) == "+PONG\r\n",
                    "held request has its correct ordered reply");
            replies++;
        });
        require(replies == arrivals, "every held frame answered exactly once");
        client.set_recv_armed(false);
        command_client_disconnected(&client);
        f.server.thread(f.io_id).clients().clear();
        std::printf(
            "PASS LB busy client mode=%s destination_ack=%u arrivals=%u (first-tail refusal)\n",
            Fused ? "1s" : "2s", unsigned(DestinationAck), arrivals);
    }

    static void lb_destination_and_executor() {
        Fixture f;
        Client client(-1);
        f.client(client);
        f.server.thread(f.io_id).clients().push_back(&client);
        command_client_connected(&client, "unit", "unit", false, 1);
        f.io.climon_track_client(&client);
        auto request = [&](uint64_t epoch) {
            f.server.lb_epoch_.store(epoch);
            f.server.lb_client_move_ = {client.id(), f.io_id, 1, 1};
            f.server.lb_coordinator_ = f.io_id;
            f.server.lb_deadline_ns_.store(now_ns() + LbAutotune::kMoveTimeoutNs);
            f.server.lb_stage_.store(LbStage::ClientDrain, std::memory_order_release);
        };
        request(1);
        std::string error;
        require(f.io.client_transfer_ready(&client, 1, error), "idle client is a valid candidate");
        // Destination never acknowledges. Even a ready source must get its traffic back.
        for (uint32_t pass = 1; pass <= LbStallState::kPassLimit; pass++) {
            require(f.io.lb_control_pass() != 0, "pending drain cannot sleep between passes");
            require((f.server.lb_stage() == LbStage::Idle) == (pass == LbStallState::kPassLimit),
                    "destination acknowledgement wait has an exact pass bound");
        }
        request(2);
        Op* completed = client.rob().acquire<false>();
        require(completed != nullptr, "publish a fresh completion to reset the lifetime snapshot");
        client.rob().publish();
        {
            Server::ClientWorkScope unfinished(f.server, f.source);
            completed->state.store(OpState::Done, std::memory_order_release);
            require(client.rob().drain([](Op&) {}) == 1,
                    "retire Done while its executor still holds Client");
            require(client.migration_protocol_idle(), "executor-only fence with empty ROB");
            require(!f.io.client_transfer_ready(&client, 1, error),
                    "unfinished scope really armed");
            require(f.io.lb_control_pass() != 0 && f.server.lb_stage() == LbStage::Idle,
                    "unfinished executor refuses move without waiving its lifetime fence");
        }
        require(f.io.client_transfer_ready(&client, 1, error), "ending the scope permits transfer");
        request(3);
        require(f.server.lb_client_move_started(client.id(), 1), "quiescent candidate starts");
        require(!f.server.lb_refuse_stalled(3, LbStallReason::PassLimit) &&
                    f.server.lb_stage() == LbStage::ClientMoving,
                "bounded refusal cannot revoke an in-flight kernel-pointer handoff");
        f.server.lb_client_move_cancelled(client.id());
        require(
            f.server.lb_policy_->stall.refused[static_cast<size_t>(LbStallReason::Executor)] == 1,
            "executor-only refusal has its own diagnostic");
        command_client_disconnected(&client);
        f.server.thread(f.io_id).clients().clear();
    }

    template <bool Fused>
    static void lb_shard_progress() {
        Fixture<Fused> f;
        Client client(-1);
        f.client(client);
        const int32_t sid = f.sid();
        const std::string key = f.key(sid);
        Op& set = prepare(client, {Slice("SET"), slice(key), Slice("held")}, f.server);
        const Task task{&client, client.rob().dispatch_id(), -1, nullptr};
        client.rob().publish();
        require(f.server.thread(f.source).post_task_quiet(f.io_id, task, f.io.self_->sig()),
                "publish real old-route SET");
        f.server.lb_epoch_.store(1);
        f.server.lb_coordinator_ = f.io_id == 0 ? 1 : 0;
        f.server.lb_shard_moves_ = {{static_cast<uint32_t>(sid), f.source, f.destination, 1, 0}};
        f.server.lb_deadline_ns_.store(now_ns() + LbAutotune::kMoveTimeoutNs);
        f.server.lb_start_shard_drain();
        // A fast IO can visit many tails before a peer publishes its old-route tasks.
        // Neither that IO nor the coordinator may cancel a shard move at the CLIENT bound.
        for (bool coordinator : {false, true}) {
            if (coordinator) f.server.lb_coordinator_ = f.io_id;
            for (uint32_t pass = 0; pass <= LbStallState::kPassLimit; pass++)
                require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::IoDrain,
                        "shard publication drain MUST survive more than three IO passes");
        }
        require(f.server.worker_of_shard(sid) == f.source && set.state == OpState::Issued,
                "publication fence preserves owner and queued SET");
        for (uint32_t tid : f.server.placement().ifid_threads()) f.server.lb_ack(tid);
        require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::ExDrain,
                "executor drain opens only after all producers publish");
        require(!f.loops[f.source].flip_quiesced() && !f.server.lb_all_ex_acked(),
                "real queued SET prevents executor quiescence");
        for (uint32_t pass = 0; pass <= LbStallState::kPassLimit; pass++)
            require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::ExDrain,
                    "shard executor drain MUST survive more than three IO passes");
        require(f.server.worker_of_shard(sid) == f.source && set.state == OpState::Issued,
                "executor fence preserves owner and queued SET");
        require(!f.server.lb_timed_out() && f.server.lb_transition_refused_ == 0 &&
                    f.server.lb_policy_->stall.owners[f.io_id].passes == 0,
                "shard drains consume no client pass budget or refusal cooldown");
        require(f.loops[f.source].drain_tasks(true) == 1, "original owner executes its queued SET");
        require(client.rob().drain([](Op&) {}) == 1, "queued SET retires exactly once");
        for (uint32_t tid : f.server.placement().ex_threads()) {
            require(f.loops[tid].flip_quiesced(), "executor is quiescent after its queued work");
            f.server.lb_ack(tid);
        }
        require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::Idle &&
                    f.server.worker_of_shard(sid) == f.destination &&
                    f.server.lb_bucket_moves() == 1,
                "same busy shard plan commits after both drains finish");
        require(command(f, client, {Slice("GET"), slice(key)}) == "$4\r\nheld\r\n",
                "RYOW survives a committed shard move");
        // Restore v4's shard policy, including its final timeout guard.
        f.server.lb_epoch_.store(2);
        f.server.lb_deadline_ns_.store(now_ns() - 1);
        f.server.lb_start_shard_drain();
        require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::Idle &&
                    f.server.worker_of_shard(sid) == f.destination &&
                    f.server.lb_transition_refused_ == 1 && f.server.lb_bucket_moves() == 1,
                "expired shard drain still uses the existing timeout guard");
    }

    static void lb_commit_refusal_race() {
        Fixture f;
        const uint32_t sid = static_cast<uint32_t>(f.sid());
        require(f.server.reserve_shard_capacity(f.destination, 1), "pre-reserve test transfer");
        f.server.lb_epoch_.store(1);
        f.server.lb_shard_moves_ = {{sid, f.source, f.destination, 1, 0}};
        f.server.lb_stage_.store(LbStage::ExDrain, std::memory_order_release);
        for (uint32_t tid : f.server.placement().ex_threads()) f.server.lb_ack(tid);
        std::atomic<uint32_t> entered{0};
        bool committed = false, refused = false;
        auto barrier = [&] {
            entered.fetch_add(1);
            while (entered.load() < 2) std::this_thread::yield();
        };
        std::thread mover([&] {
            barrier();
            committed = f.server.lb_commit_shard_plan(1);
        });
        std::thread canceller([&] {
            barrier();
            refused = f.server.lb_refuse_stalled(1, LbStallReason::PassLimit);
        });
        mover.join();
        canceller.join();
        require(committed != refused && f.server.lb_stage() == LbStage::Idle,
                "commit and bounded refusal have exactly one winner");
        require(f.server.worker_of_shard(sid) == (committed ? f.destination : f.source),
                "dispatch resumes only after the winning ownership decision");
        require(!f.server.lb_refuse_stalled(0, LbStallReason::PassLimit),
                "stale movement cannot cancel another epoch");
    }

    static void lb_stalls() {
        lb_continuous_arrivals<true, true>();
        lb_continuous_arrivals<true, false>();
        lb_continuous_arrivals<false, true>();
        lb_continuous_arrivals<false, false>();
        lb_destination_and_executor();
        lb_shard_progress<false>();
        lb_shard_progress<true>();
        lb_commit_refusal_race();
        Fixture off(false);
        require(!off.server.lb_policy_, "LB=0 allocates no policy or stall accounting");
        for (unsigned pass = 0; pass < 8; pass++)
            require(off.io.lb_control_pass() == 0 && !off.server.lb_policy_,
                    "stable control tails allocate and account nothing");
    }

    // Feed production counters, clock windows, admission, planner and drain/commit directly.
    // These are deterministic signal inputs, not a server or a load generator.
    template <bool Fused>
    struct LbFixture : Fixture<Fused> {
        uint64_t clock_ms = now_ns() / 1000000;
        std::vector<uint32_t> visits;
        LbFixture(uint32_t owners = Fused ? 8 : 2)
            : Fixture<Fused>(true, Fused ? owners : 8, Fused ? 2 * owners : 16),
              visits(this->server.nshards(), 1000) {
            require(this->server.placement().ex_threads().size() == owners &&
                        this->server.shard_owner_count() == owners,
                    "LB fixture owner count");
            this->server.cfg_.client_lb = 0;
            this->server.lb_policy_->last_fold_ns = clock_ms * 1000000;
            this->server.lb_policy_->bucket_fold_ns = clock_ms * 1000000;
        }
        bool tick(bool hot_admission_only = false) {
            clock_ms += LbAutotune::kTickMs;
            for (uint32_t sid = 0; sid < visits.size(); sid++) {
                Shard& physical = this->server.shard(sid);
                physical.stats().ops +=
                    hot_admission_only
                        ? (this->server.worker_of_shard(sid) == this->source ? 10000 : 1000)
                        : visits[sid];
                // Two buckets per shard make the dominant-bucket veto independent of the
                // indivisible-shard/no-improvement case (neither bucket exceeds half).
                physical.note_lb_sample(physical.bucket_begin(), visits[sid] / 2);
                physical.note_lb_sample(physical.bucket_begin() + 1, visits[sid] - visits[sid] / 2);
            }
            return this->server.lb_controller_tick(this->io_id, clock_ms) &&
                   this->server.lb_consume_plan(this->io_id);
        }
        void commit() {
            auto& server = this->server;
            require(server.lb_stage() == LbStage::IoDrain, "key plan enters IO publication drain");
            for (uint32_t tid : server.placement().ifid_threads()) server.lb_ack(tid);
            require(server.lb_begin_ex_drain(), "key plan waits for every IO acknowledgement");
            for (uint32_t tid : server.placement().ex_threads()) server.lb_ack(tid);
            require(server.lb_commit_shard_plan(clock_ms), "admitted key plan commits a real move");
        }
        void small_residual() {
            // Every owner has 10000 visits except source (10200). Its 100-visit shard is
            // movable and strictly improves spread. Removing the floor must therefore
            // produce a move; a set of equal indivisible shards would be a vacuous control.
            for (uint32_t owner : this->server.placement().ex_threads()) {
                std::vector<uint32_t> owned;
                for (uint32_t sid = 0; sid < visits.size(); sid++)
                    if (this->server.worker_of_shard(sid) == owner) owned.push_back(sid);
                uint32_t total = 10000;
                if (owner == this->source) {
                    visits[owned.back()] = 100;
                    owned.pop_back();
                    total = 10100;
                }
                for (uint32_t i = 0; i < owned.size(); i++)
                    visits[owned[i]] = total / owned.size() + (i < total % owned.size());
            }
        }
        void balanced_owner_loads() {
            // Every owner starts at 10000 visits, including one 1250-visit movable shard.
            for (uint32_t owner : this->server.placement().ex_threads()) {
                const auto& owned = this->server.thread(owner).shards();
                require(owned.size() >= 2, "modest-imbalance witness needs a movable shard");
                visits[owned.front()->id()] = 1250;
                const uint32_t rest = owned.size() - 1;
                for (uint32_t i = 0; i < rest; i++)
                    visits[owned[i + 1]->id()] = 8750 / rest + (i < 8750 % rest);
            }
        }
        void modest_imbalance() {
            // +12.5% on source and -12.5% on destination, unchanged total at every M.
            // Moving source's 1250-visit shard to destination eliminates the 25% span.
            visits[this->server.thread(this->source).shards().back()->id()] += 1250;
            visits[this->server.thread(this->destination).shards().back()->id()] -= 1250;
        }
        double demand_spread() {
            std::vector<uint64_t> loads(this->server.nthreads());
            for (uint32_t sid = 0; sid < visits.size(); sid++)
                loads[this->server.worker_of_shard(sid)] += visits[sid];
            uint64_t lo = UINT64_MAX, hi = 0;
            for (uint32_t owner : this->server.placement().ex_threads()) {
                lo = std::min(lo, loads[owner]);
                hi = std::max(hi, loads[owner]);
            }
            return hi - lo;
        }
    };

    static constexpr std::array<uint32_t, 6> lb_owner_counts{2, 4, 8, 16, 32, 64};

    static void require_lb(bool ok, uint32_t owners, const char* message) {
        if (!ok) std::fprintf(stderr, "LB owners=%u: ", owners);
        require(ok, message);
    }

    static void lb_floor() {
        for (uint32_t owners : lb_owner_counts) {
            const double pairs = double(owners) * (owners - 1) / 2;
            const double expected =
                100 * std::sqrt((4 + 2 * std::log(pairs)) * 2 / LbAutotune::kSamplesPerDecision);
            LbAutotune::QuietJitter noise;
            for (uint32_t tick = 0; tick < 256; tick++) {
                noise.observe(1.0);
                require(noise.band(owners) + 1e-12 >= expected,
                        "LB band never falls below the independently derived sampling floor");
            }
            require(noise.windows > LbAutotune::kDecisionTicks && noise.jitter == 0,
                    "stationary adjacent-window jitter really collapsed to zero");
        }
        LbAutotune policy;
        require(policy.cooldown_ms() >= LbAutotune::kWindowMs,
                "cooldown covers a complete fresh decision window");
    }

    template <bool Fused>
    static void lb_stationary(uint32_t owners = Fused ? 8 : 2) {
        LbFixture<Fused> f(owners);
        f.small_residual();
        for (uint32_t tick = 0; tick < 96; tick++)
            require(!f.tick(),
                    "stationary residual yields no move through and after stabilization");
        require(f.server.lb_policy_->key_jitter.previous > 0 &&
                    f.server.lb_policy_->key_jitter.jitter < 1e-9 &&
                    f.server.lb_policy_->key_jitter.windows > LbAutotune::kDecisionTicks,
                "stationary test armed nonzero imbalance with fully decayed jitter");
        require(f.server.lb_bucket_moves() == 0 && f.server.lb_bucket_gathers() == 0,
                "stationary residual moves nothing and gathers no buckets");
    }

    template <bool Fused>
    static void lb_hot(uint32_t owners = Fused ? 8 : 2, bool modest = false) {
        LbFixture<Fused> f(owners);
        if (modest) f.balanced_owner_loads();
        for (uint32_t tick = 0; tick < 96; tick++) require(!f.tick(), "prime stationary hot test");
        if (modest)
            f.modest_imbalance();
        else
            f.visits[f.sid()] += 8000;
        const double before = f.demand_spread();
        require(before > 0, "hot-shard test armed a real owner imbalance");
        bool planned = false;
        // Three ticks fill/sustain the cheap window; a deferred detailed fold may contain
        // the old stationary history. Two further decision windows must find the hot shard.
        for (uint32_t tick = 0; tick < 3 * LbAutotune::kDecisionTicks && !planned; tick++)
            planned = f.tick();
        require_lb(planned && f.server.lb_bucket_gathers() > 0 && !f.server.lb_shard_moves_.empty(),
                   owners, "induced hot shard fires within nine ticks after stationary warmup");
        f.commit();
        require(f.server.lb_bucket_moves() > 0, "hot-shard proof committed actual ownership moves");
        require_lb(f.demand_spread() < before, owners,
                   "hot-shard move improves actual owner spread");
        if (modest)
            require_lb(f.demand_spread() == 0, owners,
                       "modest imbalance is eliminated by one move");
        // Keep the induced workload fixed by physical shard; let further beneficial plans
        // finish, then require a zero-move stationary suffix.
        for (uint32_t tick = 0; tick < 96; tick++)
            if (f.tick()) f.commit();
        const uint64_t settled_moves = f.server.lb_bucket_moves();
        for (uint32_t tick = 0; tick < 48; tick++)
            require(!f.tick(), "fixed hot-shard workload stops moving after stabilization");
        require(f.server.lb_bucket_moves() == settled_moves, "stationary suffix has zero moves");
    }

    static void lb_stationary_all() {
        lb_stationary<false>();
        for (uint32_t owners : lb_owner_counts) lb_stationary<true>(owners);
    }

    static void lb_hot_all() {
        lb_hot<false>();
        lb_hot<true>();  // preserve the original large-hot-shard assertions
        for (uint32_t owners : {8u, 32u, 64u}) lb_hot<true>(owners, true);
    }

    static void lb_clearable() {
        for (uint32_t owners : lb_owner_counts) {
            LbFixture<true> f(owners);
            f.balanced_owner_loads();
            for (uint32_t tick = 0; tick < 96; tick++)
                require(!f.tick(), "prime clearable-floor test");
            f.modest_imbalance();
            require(f.demand_spread() == 2500,
                    "clearable-floor witness has exactly 25% owner spread");
            for (uint32_t tick = 0; tick < 9 && !f.server.lb_bucket_gathers(); tick++)
                if (f.tick()) f.commit();
            require_lb(f.server.lb_bucket_gathers() > 0, owners,
                       "25% owner imbalance clears admission within nine ticks");
            const auto& noise = f.server.lb_policy_->key_jitter;
            require_lb(
                std::abs(noise.previous - 25.0) < 1e-9 && noise.band(owners) < 25.0, owners,
                "production admission observes the stated realistic imbalance above its floor");
        }
    }

    template <bool Fused>
    static void lb_sampling(uint32_t owners = Fused ? 8 : 2) {
        LbFixture<Fused> f(owners);
        f.balanced_owner_loads();
        require(!f.tick(), "sample-budget witness starts balanced");
        // 10000 visits per owner per second, 30000 per decision: ceil(30000/4096)=8.
        // This checks the production fold's wiring, not just the standalone budget formula.
        require_lb(f.server.lb_policy_->sample_rate.load() == 8, owners,
                   "live owner count preserves per-owner sample resolution");
        std::fill(f.visits.begin(), f.visits.end(), 0);
        f.tick();
        require(f.server.lb_policy_->sample_rate.load() == 1, "sparse traffic samples every visit");
    }

    static void lb_sampling_all() {
        lb_sampling<false>();  // two actual owners, eight total threads
        for (uint32_t owners : lb_owner_counts) lb_sampling<true>(owners);
    }

    template <bool Fused>
    static void lb_lazy_gather() {
        LbFixture<Fused> f;
        const auto before_samples = f.server.lb_bucket_last_samples_;
        const auto before_weights = f.server.lb_bucket_weight_;
        for (uint32_t tick = 0; tick < 96; tick++) {
            require(!f.tick(), "balanced tick plans no move");
            require(f.server.lb_bucket_gathers() == 0 &&
                        f.server.lb_bucket_last_samples_ == before_samples &&
                        f.server.lb_bucket_weight_ == before_weights,
                    "tick without admission performs no full-bucket gather or fold");
        }
        f.visits[f.sid()] += 8000;
        for (uint32_t tick = 0; tick < 9 && !f.server.lb_bucket_gathers(); tick++) {
            if (f.tick()) f.commit();
        }
        require(
            f.server.lb_bucket_gathers() > 0 && f.server.lb_bucket_last_samples_ != before_samples,
            "gather witness and sample fold both fire on admitted evidence");
    }

    template <bool Fused>
    static void lb_no_move() {
        LbFixture<Fused> f;
        std::fill(f.visits.begin(), f.visits.end(), 0);
        f.visits[f.sid()] = 10000;  // one indivisible shard; relocating it cannot improve spread
        for (uint32_t tick = 0; tick < 9 && !f.server.lb_bucket_gathers(); tick++)
            require(!f.tick(), "indivisible load cannot produce a beneficial move");
        const uint64_t gathered = f.server.lb_bucket_gathers();
        require(gathered > 0 && f.server.lb_bucket_hot_streak_ == 0,
                "no-move plan consumes its admission streak");
        for (uint32_t tick = 1; tick < LbAutotune::kDecisionTicks; tick++)
            require(!f.tick() && f.server.lb_bucket_gathers() == gathered,
                    "no-move plan must earn fresh sustained admission");
        require(!f.tick() && f.server.lb_bucket_gathers() == gathered + 1,
                "fresh sustain still reconsiders an indivisible load");
    }

    template <bool Fused>
    static void lb_step_floor() {
        LbFixture<Fused> f;
        f.small_residual();
        for (uint32_t tick = 0; tick < 12; tick++)
            require(!f.tick(true), "per-step planner respects the same floored band as admission");
        require(f.server.lb_bucket_gathers() > 0,
                "step-floor proof reached the detailed planner with sub-floor sampled spread");
    }

    template <bool Fused>
    static void lb_fold_read_only() {
        LbFixture<Fused> f;
        Shard& physical = f.server.shard(f.sid());
        const std::string key = f.key(f.sid());
        const uint64_t hash = FlatStore::hash_key(slice(key));
        physical.set_cached_now_ms(1000, 0);
        KvObj* object = kvobj_new_string(slice(key), Slice("expired-accounting-witness"), 1001);
        require(
            object && physical.store().insert(hash, object) == FlatStore::InsertResult::Inserted,
            "read-only fold planted a real expiring object");
        physical.set_cached_now_ms(1002, 0);
        physical.note_lb_sample(hash, 17);
        const uint64_t bytes = physical.store().object_bytes();
        const uint64_t expired = physical.stats().expired;
        require(physical.store().size() == 1 && physical.store().expire_count() == 1,
                "expiry window is armed before accounting (no skip)");
        f.server.lb_fold_signals(f.clock_ms * 1000000 + 1000000000);
        require(physical.lb_scan_bucket_bytes(1 << 20), "owner accounting completed its full walk");
        require(physical.lb_bucket_bytes(bucket_of(hash)) > 0,
                "accounting callback actually visited the expired object");
        std::vector<WeightedLbItem> items;
        f.server.lb_gather_key_evidence(items, f.clock_ms + 1000, 0);
        require(f.server.lb_bucket_gathers() == 1 && items.size() == f.server.nshards(),
                "read-only proof executed full detailed gather");
        require(physical.store().size() == 1 && physical.store().expire_count() == 1 &&
                    physical.store().object_bytes() == bytes &&
                    physical.stats().expired == expired &&
                    physical.lb_bucket_samples(bucket_of(hash)) == 17,
                "fold and census preserve objects, TTLs, bytes and owner sample counters");
        require(physical.store().find(hash, slice(key)) == nullptr &&
                    physical.store().size() == 0 && physical.stats().expired == expired + 1,
                "ordinary owner lookup expires the witness, proving the hazardous state was real");
    }

    template <bool Fused>
    static void deadcode2_info(uint32_t databases, bool legacy_schema = false) {
        Fixture<Fused> f(false, 8, 16, databases);
        f.server.cfg_.enable_debug_command = DebugCommandMode::Yes;
        f.server.lb_client_moves_.store(11);
        f.server.lb_client_refused_.store(13);
        f.server.lb_client_cross_domain_moves_.store(17);
        f.server.lb_client_weight_spread_current_.store(19 * 1024);
        f.server.lb_client_weight_spread_before_.store(23 * 1024);
        f.server.lb_client_weight_spread_after_.store(29 * 1024);
#if TOMO_SPLIT_BUILD
        f.server.flipctl_.rate_surge_triggers_ = 31;
        f.server.flipctl_.rate_collapse_triggers_ = 37;
#endif
        for (uint32_t tid = 0; tid < 8; ++tid) {
            auto& sig = f.server.thread(tid).sig();
            sig.ops = tid < 6 ? 4 : 5;
            sig.busy_ns = tid < 6 ? 400 : 1500;
        }
        command_bind_server(&f.server);
        Op info;
        info.push_arg(Slice("INFO"));
        info.push_arg(Slice("ALL"));
        command_lookup(Slice("INFO"))->handler(f.server.shard(0), info);
        const std::string body(info.reply.data(), info.reply.size());
        for (const char* row : {"tomokv_clientlb_moves:11", "tomokv_clientlb_refused:13",
                                "tomokv_clientlb_cross_domain_moves:17",
                                "tomokv_clientlb_weight_spread_current:19.000",
                                "tomokv_clientlb_weight_spread_before:23.000",
                                "tomokv_clientlb_weight_spread_after:29.000"}) {
            std::string key(row);
            if (legacy_schema)
                key.replace(0, std::strlen("tomokv_clientlb_"), "tomokv_keylb_client_");
            const std::string wire = std::string("\r\n") + key + "\r\n";
            const size_t at = body.find(wire);
            require(at != std::string::npos && body.find(wire, at + 1) == std::string::npos,
                    "deadcode2 INFO: exactly one client counter with its seeded value");
        }
        if (!legacy_schema) {
            for (const char* removed : {"tomokv_keylb_client_", "lb_ratio_star_io_frac:",
                                        "flipctl_surge_triggers:", "flipctl_collapse_triggers:"})
                require(body.find(removed) == std::string::npos,
                        "deadcode2 INFO: retired publication");
        } else {
            require(body.find("tomokv_clientlb_moves:") == std::string::npos,
                    "deadcode2 PAD: PRE client schema only");
            if constexpr (!Fused)
                require(body.find("lb_ratio_star_io_frac:0.2500\r\n") != std::string::npos &&
                            body.find("flipctl_surge_triggers:31\r\n") != std::string::npos &&
                            body.find("flipctl_collapse_triggers:37\r\n") != std::string::npos,
                        "deadcode2 PAD: actual PRE ratio and duplicate trigger values");
        }
        if constexpr (!Fused) {
            require(body.find("flipctl_rate_surge_triggers:31\r\n") != std::string::npos &&
                        body.find("flipctl_rate_collapse_triggers:37\r\n") != std::string::npos,
                    "deadcode2 INFO: canonical flip trigger counters retain their values");
        }
        Op debug;
        debug.push_arg(Slice("DEBUG"));
        debug.push_arg(Slice("LBSIGNALS"));
        command_lookup(Slice("DEBUG"))->handler(f.server.shard(0), debug);
        const std::string derived(debug.reply.data(), debug.reply.size());
        require(derived.find("derived ") != std::string::npos &&
                    derived.find("owner_threads ") != std::string::npos &&
                    ((legacy_schema && !Fused)
                         ? derived.find(
                               "ratio_star_io_frac 0.250000 ratio_star_io 2 ratio_star_ex 6") !=
                               std::string::npos
                         : derived.find("ratio_star") == std::string::npos),
                "deadcode2 DEBUG: actual topology and requested diagnostic schema");
        command_bind_server(nullptr);
        std::printf("PASS deadcode2 INFO/DEBUG schema=%s mode=%s databases=%u\n",
                    legacy_schema ? "PRE" : "POST", Fused ? "1s" : "2s", databases);
    }

    static void deadcode2_info_all(bool legacy_schema = false) {
        for (uint32_t databases : {1u, 4u}) {
            deadcode2_info<false>(databases, legacy_schema);
            deadcode2_info<true>(databases, legacy_schema);
        }
    }

    static void lb_signals() {
        deadcode2_info_all();
        lb_floor();
        lb_stationary_all();
        lb_hot_all();
        lb_clearable();
        lb_sampling_all();
        lb_lazy_gather<false>();
        lb_lazy_gather<true>();
        lb_no_move<false>();
        lb_no_move<true>();
        lb_step_floor<false>();
        lb_step_floor<true>();
        lb_fold_read_only<false>();
        lb_fold_read_only<true>();
    }

#include "signalacct_core_checks.inc"
// Drains owner session work through the real executors; flipfix6 and the block11 checks use it.
static void flipfix6_owner_drain(Fixture<false>& f) {
    for (unsigned pass = 0; pass < 1000; ++pass) {
        bool pending = false;
        for (auto tid : f.server.placement().ex_threads()) {
            f.loops[tid].service_multi_retries();
            f.loops[tid].atomic_cleanup_cycle(256);
            pending |= !f.loops[tid].multi_retries_.empty();
        }
        multi_owner_reap_entry(f.io);
        if (!pending && f.io.multi_deferred_.empty()) return;
    }
    require(false, "flipfix6 owner work did not drain");
}
// splitout: FLIP's checks (controller, maneuver, close pin, report) need the split build
// (TOMO_SPLIT_BUILD=1); the default and strict configurations compile FLIP out.
#if TOMO_SPLIT_BUILD
#include "flip_close_checks.inc"
#include "flipsettle_checks.inc"
#endif
#include "lanefull_checks.inc"
#if TOMO_SPLIT_BUILD
#include "flipreport_checks.inc"
#include "flipfix_checks.inc"
#include "flipfix5_checks.inc"
#include "flipfix6_checks.inc"
#include "flipfix7_checks.inc"
#include "wave13_checks.inc"
#include "wave14_checks.inc"
#endif
#include "stallfix_checks.inc"
#include "closefence_checks.inc"
#include "block11_checks.inc"
#include "block11_snapshot_checks.inc"
#include "snapstall11_checks.inc"
#include "snapstall12_checks.inc"
#include "collapse11_checks.inc"
#include "hot8hang11_checks.inc"
#include "hang12_checks.inc"
#include "rlorder_checks.inc"
#include "strict_order_checks.inc"
#include "strictplumb_checks.inc"
#include "strict3gate_checks.inc"
#include "strict3fix_core_checks.inc"
#include "strict4gate_checks.inc"
#include "strict3mget_core_checks.inc"
#include "strict4fix_checks.inc"
#include "lat16_checks.inc"
#include "pool20_checks.inc"
#include "strict5poll_checks.inc"
#include "strict14_r2io_helper.inc"
#include "mkoptfix_checks.inc"
#include "mkoptfix2_checks.inc"
#include "strict7starve_checks.inc"
#include "strict14_checks.inc"
#include "rl12_broad_checks.inc"
#include "rlxshard_checks.inc"
#include "rlhash_core_checks.inc"

    static void snapshot_forward() {
        Fixture f;
        Client client(-1);
        f.client(client);
        const int32_t sid = f.sid();
        const std::string key = f.key(sid);
        require(command(f, client, {Slice("SET"), slice(key), Slice("before-cut")}) == "+OK\r\n",
                "seed snapshot preimage");
        prepare(client, {Slice("SET"), slice(key), Slice("after-cut")}, f.server);
        Task stale{&client, client.rob().dispatch_id(), -1, nullptr};
        client.rob().publish();
        f.move(sid, false);
        FlatStore& store = f.server.shard(sid).store();
        require(store.snapshot_prepare(1, 1000) == FlatStore::SnapshotWriteResult::Ready &&
                    store.snapshot_mark(sid, 1000),
                "snapshot capture active after move");
        auto& old = f.loops[f.source];
        old.snapshot_backlogs_.resize(16);
        old.schedule_snapshot_task(stale);
        require(old.snapshot_backlogs_[sid].empty() && store.snapshot_preimages() == 0,
                "former owner neither captures foreign preimage nor retains foreign backlog");
        std::vector<Task> forwarded;
        f.server.thread(f.destination).drain_tasks_unmasked([&](const Task& task) {
            forwarded.push_back(task);
        });
        require(forwarded.size() == 1 && forwarded[0].op_id == stale.op_id,
                "stale task forwarded exactly once");
        auto& owner = f.loops[f.destination];
        owner.snapshot_backlogs_.resize(16);
        owner.schedule_snapshot_task(forwarded[0]);
        require(owner.snapshot_backlogs_[sid].size() == 1 && store.snapshot_preimages() == 1,
                "current owner entered Pending preimage backlog");
        // Complete the active preimage without walking any other slot.
        store.snapshot_progress(1 << 20, 0);
        require(owner.service_snapshot_backlogs(32) == 1 && owner.snapshot_backlogs_[sid].empty(),
                "current owner services and completes its snapshot backlog");
        require(client.rob().drain([](Op&) {}) == 1, "forwarded SET completes");
        store.snapshot_cancel();
        require(command(f, client, {Slice("GET"), slice(key)}) == "$9\r\nafter-cut\r\n",
                "forwarded snapshot write visible");
    }

    template <bool Fused>
    static void transfer_config(bool range) {
        Fixture<Fused> f;
        const int32_t sid = f.sid();
        auto& old = f.loops[f.source];
        auto& owner = f.loops[f.destination];
        f.server.set_maxmemory_config(16, MaxmemoryPolicy::NoEviction, 7);
        owner.refresh_live_config();
        require(owner.live_config_version_ != old.live_config_version_ &&
                    !f.server.shard(sid).store().maxmemory_enabled(),
                "source store retains V while destination cached V+1");
        const uint64_t version = owner.live_config_version_;
        f.move(sid, range);
        require(owner.live_config_version_ == version, "destination version unchanged by move");
        owner.refresh_live_config();
        require(f.server.shard(sid).store().maxmemory_enabled(),
                "incoming store enabled maxmemory");
        Client client(-1);
        f.client(client);
        const std::string key = f.key(sid);
        const std::string reply =
            command(f, client, {Slice("SET"), slice(key), Slice("too-large")});
        require(reply.find("OOM") != std::string::npos && f.server.shard(sid).store().size() == 0,
                "incoming store enforces the published memory limit");
    }
    template <bool Fused>
    static void transfer_notify(bool range) {
        Fixture<Fused> f;
        const int32_t sid = f.sid();
        auto& old = f.loops[f.source];
        auto& owner = f.loops[f.destination];
        f.server.shard(sid).bind_notify_pending(&old.notify_keyless_pending_);
        f.move(sid, range);
        // Simulate the first resumed task before either loop has reached its rebind tail.
        old.notify_keyless_pending_ = owner.notify_keyless_pending_ = false;
        f.server.shard(sid).notify_output_created();
        require(owner.notify_keyless_pending_ && !old.notify_keyless_pending_,
                "moved shard hints its new owner before any resumed control pass");
    }
    template <bool Fused>
    static void deadfused_notify(bool early_flush = false) {
        Fixture<Fused> f(false);
        auto& loop = f.loops[f.source];
        std::array<std::unique_ptr<Client>, 33> clients;
        for (auto& client : clients) {
            client = std::make_unique<Client>(-1);
            f.client(*client);
        }
        auto& ready = f.server.thread(f.io_id).ready();
        require(!ready.any(), "notification fixture starts empty");
        {
            typename ExLoopT<Fused>::NotifyBatchScope scope(&loop);
            for (unsigned i = 0; i < 32; ++i) {
                loop.notify_sender(clients[i].get());
                if (early_flush && i == 15) loop.flush_notify_batch();
                require(loop.notify_batch_n_ == i + 1 && !ready.any(),
                        "32 notifications fit without an overflow flush");
            }
            // A deliberately oversized batch must exercise the overflow path: no skip,
            // no out-of-bounds write, and the 33rd record waits for the scope boundary.
            loop.notify_sender(clients[32].get());
            require(loop.notify_batch_n_ == 1 && ready.take(0) == UINT32_MAX,
                    "33rd notification flushes exactly the first 32 records");
        }
        require(loop.notify_batch_n_ == 0 && ready.take(0) == (uint64_t{1} << 32) && !ready.any(),
                "scope exit publishes the remaining notification exactly once");
        std::printf("PASS deadfused notify %s: 32 held, 33rd flushes, tail published\n",
                    Fused ? "1s" : "2s");
    }

    static void deadfused_info_pad() {
        for (uint32_t databases : {1u, 2u}) {
            Fixture<true> f(false, 8, 16, databases, 6, true);
            command_bind_server(&f.server);
            Op op;
            op.push_arg(Slice("INFO"));
            op.push_arg(Slice("STATS"));
            command_lookup(Slice("INFO"))->handler(f.server.shard(0), op);
            const std::string body(op.reply.data(), op.reply.size());
            const std::string row = "read_local_mget_generation_retries:0\r\n";
            const size_t at = body.find(row);
            require(at != std::string::npos && body.find(row, at + 1) == std::string::npos,
                    "PAD-A restores exactly one PRE zero retry INFO row");
            command_bind_server(nullptr);
        }
        std::puts("PASS deadfused PAD-A: PRE INFO row restored for both database counts");
    }
};
}  // namespace tomo

#ifndef TOMO_CORE_CONCURRENCY_EMBED
template tomo::IoLoop::DispatchResult tomo::IoLoop::parse_and_dispatch<true, 0>(tomo::Client*);

int main(int argc, char** argv) {
    using T = tomo::CoreConcurrencyTest;
    T::require(argc == 2, "select one regression row");
    const std::string row = argv[1];
    const bool rlkey = row == "rlrelax" || row.starts_with("rlrelax-") || row.starts_with("strictorder") || row.starts_with("rl12");
    T::require(tomo::command_registry_init(false, rlkey, rlkey), "command registry initialization");
#ifdef TOMO_LANEFULL_ONLY
    if (row == "lanefull")
        T::lanefull_all();
    else if (row == "deadcode2-info-pre")
        T::deadcode2_info_all(true);
    else if (row == "deadcode2-info")
        T::deadcode2_info_all();
    else if (row == "lanefull-info")
        T::lanefull_info_all();
    else if (row == "lanefull-info-pre")
        T::lanefull_info_all(true);
    else
        T::require(false, "select lanefull or lanefull-info");
#else
    if (row == "watch")
        T::watch_disconnect();
    else if (row == "lifetime") {
        T::lifetime();
        T::close_cycles();
#if TOMO_SPLIT_BUILD
        T::flip_close();
#endif
        T::slowlog_completion<false>();
        T::slowlog_completion<true>();
        T::wave5_dispatch_defer<false>();
        T::wave5_dispatch_defer<true>();
    } else if (row == "wave5-dispatch") {
        T::wave5_dispatch_defer<false>();
        T::wave5_dispatch_defer<true>();
    } else if (row == "slowlog-completion") {
        T::slowlog_completion<false>();
        T::slowlog_completion<true>();
    } else if (row == "slowlog-completion-negative")
        T::slowlog_completion<false>(true);
#if TOMO_SPLIT_BUILD
    else if (row == "flip-close")
        T::flip_close();
    else if (row == "flipfix-plan") {
        T::flipfix_plan_lifetime();
        T::flipfix_plan_race();
    } else if (row == "flipfix-plan-race")
        T::flipfix_plan_race();
    else if (row == "flipfix-plan-lifetime")
        T::flipfix_plan_lifetime();
    else if (row == "flipfix-fingerprint")
        T::flipfix_fingerprint();
    else if (row == "flipfix5")
        T::flipfix5_all();
    else if (row == "flipfix7") {
        for (unsigned db : {1u, 16u}) {
            T::flipfix7_readiness(db);
            T::flipfix7_output(db);
            T::flipfix7_borrow(db);
            T::flipfix7_coordinator(db);
            for (unsigned atomic : {0u, 1u}) T::flipfix7_blocked(db, atomic);
        }
    } else if (row == "flipfix6-watch") {
        T::flipfix6_watch(1);
        T::flipfix6_watch(16);
    } else if (row == "flipfix6") {
        for (auto db : {1u, 16u}) {
            T::flipfix6_watch(db);
            for (auto atomic : {0u, 1u}) {
                T::wave13_flush_unpublished(db, atomic);
                T::wave14_placed_exec_flip(db, atomic);
                for (bool converting : {false, true})
                    T::flipfix6_s2(db, atomic, converting, false, true);
            }
            for (auto atomic : {0u, 1u})
                for (bool converting : {false, true})
                    for (bool watch_pending : {false, true})
                        T::flipfix6_s2(db, atomic, converting, watch_pending);
            for (bool converting : {false, true}) T::flipfix6_close_fence(db, converting);
        }
    }
    // Negative controls: the pre-flipfix5 live-epoch test must replay (FAIL) or abort.
    else if (row == "flipfix5-planted")
        T::flipfix5_ex(tomo::FlipStage::ExInstall, true, false);
    else if (row == "flipfix5-planted-abort")
        T::flipfix5_ex(tomo::FlipStage::ExInstall, true, true);
    else if (row == "flipfix5-planted-boundary")
        T::flipfix5_ex(tomo::FlipStage::DatabaseExDrain, true, false);
    else if (row == "flipfix5-planted-io")
        T::flipfix5_io(true);
    else if (row == "flipfix5-planted-late-token")
        T::flipfix5_ex(tomo::FlipStage::ExInstall, false, false, true, true);
#endif
    else if (row == "close-cycle")
        T::close_cycles();
    else if (row == "stallfix") {
        T::stallfix_lb();
        T::stallfix_ack_and_timeout();
        T::stallfix_client_ack();
        T::stallfix_cut_fifo();
    } else if (row == "stallfix-planted")
        T::stallfix_lb(true);
    else if (row == "block11") {
        T::block11_resume_cut_fifo(1);
        T::block11_resume_cut_fifo(16);
    } else if (row == "block11-snapshot" || row.starts_with("block11-snapshot-")) {
        // One pattern (block11-snapshot-0..3) or all four, each in 1/16 databases and atomic 0/1.
        const bool one = row != "block11-snapshot";
        const unsigned only = one ? static_cast<unsigned>(row.back() - '0') : 0;
        T::require(!one || only < 4, "select block11-snapshot or block11-snapshot-0..3");
        for (unsigned pattern = one ? only : 0; pattern < (one ? only + 1 : 4); ++pattern)
            for (unsigned db : {1u, 16u})
                for (unsigned atomic : {0u, 1u}) T::block11_snapshot_order(db, atomic, pattern);
    } else if (row == "snapstall11-drain") {
        // snapstall11 drain bound: a non-shutdown snapshot's cut drain gives up, 2s and 1s.
        T::snapstall11_drain_bound<false>();
        T::snapstall11_drain_bound<true>();
    } else if (row == "snapstall11" || row.starts_with("snapstall11-")) {
        // chaos11 N3: background snapshot + same-connection atomic MSET cycle, 2s and 1s, 1 and
        // 16 databases; snapstall11-<2s|1s>-db<1|16> selects one variant.
        bool ran = false;
        for (unsigned db : {1u, 16u})
            for (bool fused : {false, true}) {
                const std::string name = std::string("snapstall11-") + (fused ? "1s" : "2s") +
                                         "-db" + std::to_string(db);
                if (row != "snapstall11" && row != name) continue;
                ran = true;
                if (fused)
                    T::snapstall11_cycle<true>(db);
                else
                    T::snapstall11_cycle<false>(db);
            }
        T::require(ran, "select snapstall11 or snapstall11-<2s|1s>-db<1|16>");
    } else if (row == "snapstall12" || row.starts_with("snapstall12-")) {
        // int4v O8: a save's cut drain vs an admitted EXEC that publication refused, 2s and 1s,
        // 1 and 16 databases, atomic 0 and 1; snapstall12-<2s|1s>-db<1|16>-a<0|1> selects one.
        bool ran = false;
        for (unsigned db : {1u, 16u})
            for (unsigned atomic : {0u, 1u})
                for (bool fused : {false, true}) {
                    const std::string name = std::string("snapstall12-") + (fused ? "1s" : "2s") +
                                             "-db" + std::to_string(db) + "-a" +
                                             std::to_string(atomic);
                    if (row != "snapstall12" && row != name) continue;
                    ran = true;
                    if (fused)
                        T::snapstall12_pending_exec<true>(db, atomic);
                    else
                        T::snapstall12_pending_exec<false>(db, atomic);
                }
        T::require(ran, "select snapstall12 or snapstall12-<2s|1s>-db<1|16>-a<0|1>");
    } else if (row.starts_with("collapse11-hunt-")) {
        // collapse11 evidence (not a gate row): collapse11-hunt-<2s|1s>[-<iterations>] counts
        // arenas left referenced by lost decrements of a shared owner counter on hardware.
        const bool fused = row.starts_with("collapse11-hunt-1s");
        T::require(fused || row.starts_with("collapse11-hunt-2s"),
                   "select collapse11-hunt-<2s|1s>[-<iterations>]");
        const std::string tail = row.substr(std::strlen("collapse11-hunt-2s"));
        const unsigned iterations =
            tail.size() > 1 && tail[0] == '-' ? static_cast<unsigned>(std::stoul(tail.substr(1)))
                                              : 20000u;
        if (fused)
            T::collapse11_hunt<true>(1, iterations);
        else
            T::collapse11_hunt<false>(1, iterations);
    } else if (row == "collapse11" || row.starts_with("collapse11-")) {
        // collapse11: MVCC cleanup by two owners after one of a group's shards moved, 2s and 1s,
        // 1 and 16 databases; collapse11-<2s|1s>-db<1|16> selects one variant.
        bool ran = false;
        for (unsigned db : {1u, 16u})
            for (bool fused : {false, true}) {
                const std::string name = std::string("collapse11-") + (fused ? "1s" : "2s") +
                                         "-db" + std::to_string(db);
                if (row != "collapse11" && row != name) continue;
                ran = true;
                if (fused)
                    T::collapse11_shard_move<true>(db);
                else
                    T::collapse11_shard_move<false>(db);
            }
        T::require(ran, "select collapse11 or collapse11-<2s|1s>-db<1|16>");
    }
    else if (row == "hang12" || row.starts_with("hang12-")) {
        // hang12: a read-local lowering of an already-published MGET joined the plain-cut FIFO
        // under its connection's next frame id and outlived its admission at the head; frame and
        // lane waiters, plain and reordered demotion entries; hang12-<frame|lane>-<plain|r7>
        // selects one variant. hang12-head-<room|gate>-<plain|r7>: a frame queued at the FIFO head
        // while the lowering has room, and with the lane at its parse gate (part 2, audit F3).
        bool ran = false;
        for (bool frame : {true, false})
            for (bool r7 : {false, true}) {
                const std::string name = std::string("hang12-") + (frame ? "frame" : "lane") +
                                         (r7 ? "-r7" : "-plain");
                if (row != "hang12" && row != name) continue;
                ran = true;
                T::hang12_cycle(frame, r7);
            }
        for (bool gate : {false, true})
            for (bool r7 : {false, true}) {
                const std::string name = std::string("hang12-head-") + (gate ? "gate" : "room") +
                                         (r7 ? "-r7" : "-plain");
                if (row != "hang12" && row != name) continue;
                ran = true;
                T::hang12_head(gate, r7);
            }
        T::require(ran, "select hang12, hang12-<frame|lane>-<plain|r7> or "
                        "hang12-head-<room|gate>-<plain|r7>");
    }
    else if (row == "strict3gate" || row.starts_with("strict3gate-")) {
        T::strict3gate_all(row);
    }
    // FIN18: the read-cut floor bookkeeping rows run in both engines' fixtures (lat16_checks.inc).
    else if (row == "lat16-floor" || row.starts_with("lat16-floor-")) { T::lat16_floor_all(row); }
    // POOL20: one IO, several pools, one floor slot (pool20_checks.inc; strict fixtures only).
    else if (row == "pool20-floor" || row.starts_with("pool20-floor-")) { T::pool20_floor_all(row); }
#if TOMO_STRICT_BUILD
    else if (row == "strict3fix") { T::strict3fix_core(); }
    else if (row.starts_with("strict3fix-nc-")) { T::strict3fix_nc(row); }
    else if (row == "strict4gate") { T::strict4gate_core(); }
    else if (row.starts_with("strict4gate-nc-")) { T::strict4gate_nc(row); }
    else if (row == "strict4fix" || row.starts_with("strict4fix-")) { T::strict4fix_core(row); }
    else if (row == "strict5poll" || row.starts_with("strict5poll-")) { T::strict5poll_all(row); }
    else if (row == "mkoptfix" || row.starts_with("mkoptfix-")) { T::mkoptfix_all(row); }
    else if (row == "mkoptfix2" || row.starts_with("mkoptfix2-")) { T::mkoptfix2_all(row); }
    else if (row == "strict7starve" || row.starts_with("strict7starve-")) { T::strict7starve_all(row); }
    else if (row.starts_with("strict14-")) { T::strict14_all(row); }
    else if (row == "strict3mget" || row.starts_with("strict3mget-")) {
        T::strict3mget_core(row);
    }
    else if (row == "strictplumb") {
        T::strictplumb_all();
    }
#endif
    else if (row == "rl12strictfix" || row.starts_with("rl12strictfix-")) {
        T::rl12strictfix_all(row);
    }
    else if (row == "rl12partial") {
        for (const char* name : {"suffix", "refusal", "tombstones", "compact"})
            for (const char* arm : {"plain", "r7"})
                for (uint32_t size : {100u, 4096u})
                    T::rlorder_cycle(std::string("partial-") + name, arm, size);
    }
    else if (row == "rl12pub" || row.starts_with("rl12pub-")) {
        T::rl12pub_all(row);
    }
    else if (row == "rl12broad2" || row.starts_with("rl12broad2-")) {
        T::rl12_broad2_all(row);
    }
    else if (row == "rl12broad" || row.starts_with("rl12broad-")) {
        T::rl12_broad_all(row);
    }
    else if (row == "rlrelax" || row.starts_with("rlrelax-")) {
        bool ran = false;
        for (const char* klass : {"owner-read", "owner-read-mget", "own-write", "exec-demote",
                                  "exec-demote-rev", "owner-read-second", "write-demotes-read",
                                  "control-other-key", "owner-read-same", "owner-read-second-same",
                                  "exec-demote-same", "write-then-read", "mget-same", "hash-same"})
            for (const char* arm : {"plain", "r7"})
                for (uint32_t size : {100u, 4096u}) {
                    const std::string name = "rlrelax-" + std::string(klass) + "-" + arm + "-" + std::to_string(size);
                    if (row != "rlrelax" && row != name) continue;
                    ran = true;
                    T::rlorder_cycle(klass, arm, size);
                }
        T::require(ran, "select rlrelax or an exact rlrelax variant");
    }
    else if (row == "strictorder" || row.starts_with("strictorder-")) {
        T::strict_order_all(row);
    }
    else if (row == "rlorder" || row.starts_with("rlorder-")) {
        // rlorder: same-key order is required; disjoint reads can execute out of order.
        // rlorder-<class>-<plain|r7|rl0>-<value bytes> selects one variant (see rlorder_checks.inc).
        bool ran = false;
        for (const char* klass : {"owner-read", "owner-read-mget", "own-write", "exec-demote",
                                  "exec-demote-rev", "owner-read-second", "write-demotes-read",
                                  "control-other-key"})
            for (const char* arm : {"plain", "r7", "rl0"})
                for (uint32_t size : {100u, 4096u}) {
                    const std::string k = klass;
                    if (size != 100 && !k.starts_with("exec-demote")) continue;
                    const std::string name = "rlorder-" + k + "-" + arm + "-" + std::to_string(size);
                    if (row != "rlorder" && row != name) continue;
                    ran = true;
                    T::rlorder_cycle(k, arm, size);
                }
        T::require(ran, "select rlorder or rlorder-<class>-<plain|r7|rl0>-<bytes>");
    }
    else if (row == "rlxshard" || row.starts_with("rlxshard-")) {
        // rlxshard: the reviewer's forced cross-shard read-local schedule (rlxshard_checks.inc).
        // rlxshard runs every variant and the row verdict (incl. the vacuity rule);
        // rlxshard-<prefix> runs the variants whose name starts with it (one exact name: one).
        bool ran = false;
        T::rlxshard_for_each([&](bool mirrored, const std::string& arm, const std::string& sched,
                                 bool cx, bool cy, const std::string& hold, bool rotating) {
            const std::string name = T::rlxshard_name(mirrored, arm, sched, cx, cy, hold, rotating);
            if (row != "rlxshard" && !name.starts_with(row)) return;
            ran = true;
            T::rlxshard_cycle(mirrored, arm, sched, cx, cy, hold, rotating);
        });
        T::require(ran, "select rlxshard or rlxshard-<variant prefix>");
        T::rlxshard_verdict(row == "rlxshard");
    }
    else if (row == "hot8hang11" || row.starts_with("hot8hang11-")) {
        // hot8hang11: a boundary service runs a connection's younger bare MSET part ahead of its
        // older one; the two groups then wait for each other forever. 2s and 1s, 1 and 16
        // databases; hot8hang11-<2s|1s>-db<1|16> selects one variant.
        bool ran = false;
        for (unsigned db : {1u, 16u})
            for (bool fused : {false, true}) {
                const std::string name = std::string("hot8hang11-") + (fused ? "1s" : "2s") +
                                         "-db" + std::to_string(db);
                if (row != "hot8hang11" && row != name) continue;
                ran = true;
                if (fused)
                    T::hot8hang11_cycle<true>(db);
                else
                    T::hot8hang11_cycle<false>(db);
            }
        T::require(ran, "select hot8hang11 or hot8hang11-<2s|1s>-db<1|16>");
    }
    else if (row == "drain")
        T::drain_ack();
    else if (row == "route") {
        T::route_order();
        T::lb_stalls();
        T::lb_signals();
#if TOMO_SPLIT_BUILD
        T::signalacct();
        T::flipsettle_all();
#endif
        T::lanefull_all();
#if TOMO_SPLIT_BUILD
        T::flipreport_all();
#endif
    } else if (row == "deadfused-notify" || row == "deadfused-notify-control") {
        const bool broken = row == "deadfused-notify-control";
        T::deadfused_notify<false>(broken);
        T::deadfused_notify<true>(broken);
    } else if (row == "deadfused-info-pad")
        T::deadfused_info_pad();
    else if (row == "lanefull")
        T::lanefull_all();
    else if (row == "deadcode2-info-pre")
        T::deadcode2_info_all(true);
    else if (row == "deadcode2-info")
        T::deadcode2_info_all();
    else if (row == "lanefull-info")
        T::lanefull_info_all();
    else if (row == "lanefull-info-pre")
        T::lanefull_info_all(true);
#if TOMO_SPLIT_BUILD
    else if (row == "flipreport")
        T::flipreport_all();
    else if (row == "flipreport-wire")
        T::flipreport_all(true);
    else if (row == "flipsettle")
        T::flipsettle_all();
    else if (row.starts_with("flipsettle-"))
        T::flipsettle(row.c_str() + 11);
#endif
    else if (row == "signalacct-report-2s") {
        T::signalacct_report<false>();
        return 0;
    } else if (row == "signalacct-report-1s") {
        T::signalacct_report<true>();
        return 0;
    }
#if TOMO_SPLIT_BUILD
    else if (row == "signalacct-post")
        T::signalacct_physical(false, true);
    else if (row == "signalacct")
        T::signalacct();
#endif
    else if (row == "lbfix")
        T::lb_signals();
    else if (row == "lbfix-floor")
        T::lb_floor();
    else if (row == "lbfix-stationary")
        T::lb_stationary_all();
    else if (row == "lbfix-hot")
        T::lb_hot_all();
    else if (row == "lbfix-hot-8")
        T::lb_hot<true>(8, true);
    else if (row == "lbfix-hot-32")
        T::lb_hot<true>(32, true);
    else if (row == "lbfix-hot-64")
        T::lb_hot<true>(64, true);
    else if (row == "lbfix-clearable")
        T::lb_clearable();
    else if (row == "lbfix-sampling")
        T::lb_sampling_all();
    else if (row == "lbfix-gather") {
        T::lb_lazy_gather<false>();
        T::lb_lazy_gather<true>();
    } else if (row == "lbfix-no-move") {
        T::lb_no_move<false>();
        T::lb_no_move<true>();
    } else if (row == "lbfix-step") {
        T::lb_step_floor<false>();
        T::lb_step_floor<true>();
    } else if (row == "lbfix-read-only") {
        T::lb_fold_read_only<false>();
        T::lb_fold_read_only<true>();
    } else if (row == "lbstall")
        T::lb_stalls();
    else if (row == "lbshard") {
        T::lb_shard_progress<false>();
        T::lb_shard_progress<true>();
    } else if (row == "snapshot")
        T::snapshot_forward();
    else if (row == "config") {
        for (bool range : {false, true}) {
            T::transfer_config<false>(range);
            T::transfer_config<true>(range);
        }
    } else if (row == "notify") {
        for (bool range : {false, true}) {
            T::transfer_notify<false>(range);
            T::transfer_notify<true>(range);
        }
    } else
        T::require(false, "unknown regression row");
#endif
    std::printf("PASS core concurrency %s (state assertions fired)\n", argv[1]);
}

#endif  // TOMO_CORE_CONCURRENCY_EMBED
