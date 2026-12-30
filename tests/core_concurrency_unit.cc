// Deterministic, serverless regressions for src/core concurrency.
// No listener, executor loop, benchmark, sleeps, or probabilistic arming. The fixture has
// the gate's 16 shards / 6 IO + 2 EX geometry; LB also models up to 64 fused owners.
#include "tests/fixed_window.h"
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
#include <sys/resource.h>
#include <unistd.h>

#if defined(__SANITIZE_THREAD__)
// PrefixTable::change takes one lock per worker, always in the same order: up to 128, and the
// deadlock detector of TSan stops the process at 64. Races are still reported.
extern "C" const char* __tsan_default_options() { return "detect_deadlocks=0"; }
#endif

#include "src/core/io_loop.h"
#include "tests/v13_c3_world.h"
#include "src/core/shutdown_report.h"
#include "src/cmd/latency_tracking.h"

#if TOMO_STRICT_BUILD
// strict4gate: counts heap allocations made inside the owner's park/release bookkeeping
// (order::test_strict_alloc_scope); every other allocation passes straight to malloc.
// Every unaligned form is replaced as one family (malloc/free), so sanitizers never see a
// runtime operator new paired with this free; over-aligned forms stay the runtime's pair.
static std::atomic<uint64_t> g_strict4gate_scoped_allocs{0};
static void* strict4gate_allocate(std::size_t size) noexcept {
    if (tomo::order::test_strict_alloc_scope)
        g_strict4gate_scoped_allocs.fetch_add(1, std::memory_order_relaxed);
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
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return strict4gate_allocate(size);
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return strict4gate_allocate(size);
}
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

    template <bool Fused = true>
    struct Fixture {
        Server server;
        std::unique_ptr<ExLoop[]> loops;
        IoLoop io;
        uint32_t source = 0;
        uint32_t destination = Fused ? 1 : 7;
        uint32_t io_id = Fused ? 7 : 0;
        Fixture(bool load_balance = true, uint32_t thread_count = 8, uint32_t shard_count = 16,
                uint32_t databases = 1, uint32_t /*reserved*/ = 0, bool read_local = false,
                int32_t key_damping = -1, unsigned atomic = 1, bool strict_order = false)
            : loops(std::make_unique<ExLoop[]>(thread_count)) {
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
            {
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
            }
            require(server.placement_.total_threads() == thread_count, "all fused workers placed");
            Config config;
            config.atomic = atomic;
            config.strict_order = strict_order;
            config.shards = shard_count;
            config.databases = databases;
            config.read_local = read_local;
            config.thread_mode = ThreadMode::Fused;

            config.key_lb = config.client_lb = load_balance ? 1 : 0;
            require(key_damping == -1, "release fixture uses automatic key balancing");
            config.save.clear();
            require(server.init(config), "initialize in-memory fixture");
            fixed_window(server);
            require(server.nshards() == shard_count && server.nthreads() == thread_count,
                    "fixture geometry");
            for (uint32_t tid = 0; tid < thread_count; tid++) {
                ThreadCtx& thread = server.thread(tid);
                // No run_loop in this fixture. D-W5 scopes acquire an idle
                // participant and release it before the next owner turn.
                if (read_local) thread.publish_read_local_parked(server.read_local_epoch());
                require(thread.init_task_inbox_local_fused(), "initialize task lanes");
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
#ifdef TOMO_MDBQSBR_TEST
            io.strict_order_ = strict_order;
#endif
            io.srv_ = &server;
            io.self_ = &server.thread(io_id);
            io.lb_controller_armed_ = true;
        }
        void leave_read_local() {
            auto& reader = server.thread(io_id);
            reader.require_read_local_quiescent();
            reader.set_read_local_lane_active(false);
            reader.publish_read_local_parked(server.read_local_epoch());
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

#ifdef TOMO_STRICT5POLL_ONLY
#include "strict3gate_checks.inc"
#include "strict5poll_checks.inc"
#else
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
        // DB0 compiles the map reader out. Open the underlying client
        // lifetime scopes directly so both reciprocal fences really arm.
        using Scope =
            std::conditional_t<kSingleDatabase, Server::ClientWorkScope, Server::DatabaseWorkScope>;
        std::optional<Scope> first(std::in_place, f.server, f.io_id);
        std::optional<Scope> second(std::in_place, f.server, other);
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
        std::printf("ARMED close-cycle mode=%s reorder=%u: reciprocal IO epoch waits\n", "1s",
                    Reorder);
        std::fflush(stdout);
        struct sigaction action {
        }, previous{};
        action.sa_handler = close_cycle_timeout;
        sigemptyset(&action.sa_mask);
        require(sigaction(SIGALRM, &action, &previous) == 0, "install close-pass watchdog");
        alarm(5);  // PRE spins inside flush_ready; timeout is a loud FAIL, never success/skip.
        auto pass = [](IoLoop& io) {
            if constexpr (Reorder)
                io.r7_flush_ready<false, true, Fused, true>();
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
        close_cycle<true>();
        close_cycle<true, true>();
    }

    inline static ExLoop* ack_loop = nullptr;
    inline static bool ack_entered = false;
    static void after_ack() {
        ack_entered = true;
        require(ack_loop->srv_->lb_acked(ack_loop->self_->id()), "ExDrain acknowledgement visible");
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
        // Blocked, behind a scatter, ordinary: the owner's notice brings each of them back. One whose
        // replies are still to be served stays.
        for (unsigned kind = 0; kind != 4; ++kind) {
            const bool stays = kind == 3;
            Client client(-1);
            f.client(client);
            prepare(client, {Slice("GET"), Slice("continuation")}, f.server);
            client.rob().publish();
            client.set_recv_armed(true);
            client.set_wb_dormant();
            if (kind == 0) client.set_blocked(true);
            if (kind == 1) client.barrier_acquire(BarrierOwner::Scatter);
            if (kind == 3) {
                client.set_blocked(true);
                client.set_serve_pending(true);
            }
            f.io.mark_active(&client);
            require(client.wb_dormant() == (kind != 3) && client.in_active() &&
                        client.rob().at(0).state.load() != OpState::Done,
                    "dormant continuation owns an unfinished IO retry");
            if constexpr (Reorder)
                f.io.template r7_flush_ready<false, true, Fused, true>();
            else
                f.io.template flush_ready<false, true, Fused>();
            require(client.in_active() == stays && f.io.active_.size() == stays,
                    "a held connection leaves the walk unless it is still to be served");
            client.set_serve_pending(false);
            client.set_in_active(false);
            f.io.active_.v.clear();
        }
    }

    static void drain_ack() {
        dormant_continuation<true>();
        dormant_continuation<true, true>();
        Fixture f;
        auto& loop = f.loops[f.source];
        require(loop.srv_->shard_pulls(), "key controller armed before acknowledgement");
        auto owned = loop.self_->shards();
        f.server.lb_coordinator_ = f.io_id;
        f.server.lb_start_shard_drain();
        for (auto tid : f.server.placement().ifid_threads()) f.server.lb_ack(tid);
        require(f.server.lb_begin_ex_drain(), "producer barrier complete");
        ack_loop = &loop;
        ExLoop::test_after_drain_ack_ = after_ack;
        require(loop.owner_control_tail() != 0 && ack_entered, "mid-pass ExDrain fired");
        ExLoop::test_after_drain_ack_ = nullptr;
        loop.self_->shards() = owned;
        f.server.boundary_stage_.store(BoundaryStage::Idle, std::memory_order_release);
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
        require(!f.loops[f.source].owner_quiesced(), "published old-route task prevents EX ack");
        require(f.loops[f.source].drain_tasks(true) == 1, "old owner executes SET before move");
        for (uint32_t tid : f.server.placement().ex_threads()) {
            require(f.loops[tid].owner_quiesced(), "executor fully drained");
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
            require(f.server.lb_stage() == LbStage::ClientDrain && !f.server.lb_client_refused(),
                    "a move outlives passes in which its connection is not ready");
            f.server.lb_deadline_ns_.store(now_ns() - 1);
            require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::Idle &&
                        f.server.lb_client_refused() == 1,
                    "a busy move MUST end with its time");
            std::string error;
            require(!f.io.client_transfer_ready(&client, destination, error) &&
                        error == "connection has an unfinished executor completion",
                    "refusal never weakens the lifetime fence");
        }
        require(
            f.server.lb_policy_->stall.refused[static_cast<size_t>(LbStallReason::PassLimit)] == 1,
            "diagnostic names the time limit");
#ifdef TOMO_LB_STALL_DEBUG
        require(f.server.lb_policy_->stall.parked_passes >= 1 &&
                    f.server.lb_policy_->stall.parked_bytes_max >= sizeof(request) - 1,
                "debug accounting saw the actual parked input");
        std::string info;
        f.server.lb_stall_info(info);
        require(info.find("tomokv_lbstall_debug:1\r\n") != std::string::npos &&
                    info.find("tomokv_lbstall_pass_limit:1\r\n") != std::string::npos,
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
            "PASS LB busy client mode=%s destination_ack=%u arrivals=%u (refused by its deadline)\n",
            "1s", unsigned(DestinationAck), arrivals);
    }

    template <bool Fused>
    static void lb_idle_epoch() {
        Fixture<Fused> f;
        Client client(-1);
        f.client(client);
        f.io.self_->add_client(&client);
        command_client_connected(&client, "unit", "unit", false, 1);
        f.io.climon_track_client(&client);
        IoLoop target;
        target.srv_ = &f.server;
        target.self_ = &f.server.thread(1);
        require(target.prepare_client_transfer_capacity(1), "reserve idle destination");
        f.server.lb_epoch_.store(1);
        f.server.lb_client_move_ = {client.id(), f.io_id, 1, 1};
        f.server.lb_coordinator_ = f.io_id;
        f.server.lb_deadline_ns_.store(now_ns() + LbAutotune::kMoveTimeoutNs);
        f.server.lb_stage_.store(LbStage::ClientDrain, std::memory_order_release);
        f.server.lb_ack(1);
        {
            // An unrelated worker is between pass entry and its park. The
            // selected connection has never even dispatched an owner task.
            Server::ClientWorkScope peer(f.server, f.source);
            require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::ClientDrain &&
                        client.ifid_thread() == f.io_id && !f.server.lb_client_refused(),
                    "idle move waits for the observed peer epoch without transferring");
        }
        // No simultaneous quiet instant is required. A later odd epoch is safe.
        Server::ClientWorkScope next(f.server, f.source);
        // The connection is between its owners now, and the move goes on until the new one has it.
        require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::ClientMoving &&
                    client.ifid_thread() == 1 && !f.server.lb_client_refused(),
                "same idle request commits after its fence clears");
        require(target.self_->drain_client_transfers_unmasked([&](const ClientTransfer& t) {
            require(t.client == &client && t.source == f.io_id &&
                        command_client_migration_install(t.catalog) &&
                        target.client_routing_install(t.routing, t.client, t.source),
                    "destination receives selected catalog and route");
        }) == 1,
                "exactly one idle transfer");
        require(f.server.lb_stage() == LbStage::Idle && f.server.lb_client_moves() == 1,
                "the installation ends the move");
        // Every worker answers the fence of the old route.
        auto homes = std::make_unique<IoLoop[]>(f.server.nthreads());
        for (unsigned round = 0; round < 3; ++round)
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
                IoLoop& io = tid == f.io_id ? f.io : tid == 1 ? target : homes[tid];
                io.srv_ = &f.server;
                io.self_ = &f.server.thread(tid);
                io.pubsub_drain_events();
                io.pubsub_pass_flush();
            }
        command_client_disconnected(&client);
        std::printf("PASS LB idle peer epoch and owner transfer mode=%s\n", "1s");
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
        auto expires = [&](const char* message) {
            for (uint32_t pass = 0; pass < 4; pass++)
                require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::ClientDrain,
                        "pending drain cannot sleep between passes");
            f.server.lb_deadline_ns_.store(now_ns() - 1);
            require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::Idle &&
                        client.ifid_thread() == f.io_id,
                    message);
        };
        expires("destination acknowledgement wait ends with its time");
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
            expires("idle executor wait expires without moving");
        }
        require(f.io.client_transfer_ready(&client, 1, error), "ending the scope permits transfer");
        request(4);
        require(f.server.lb_client_move_started(client.id()), "quiescent candidate starts");
        require(!f.server.lb_refuse_stalled(4, LbStallReason::PassLimit) &&
                    f.server.lb_stage() == LbStage::ClientMoving,
                "bounded refusal cannot revoke an in-flight kernel-pointer handoff");
        f.server.lb_client_move_cancelled(client.id());
        require(
            f.server.lb_policy_->stall.refused[static_cast<size_t>(LbStallReason::PassLimit)] == 2,
            "both expired moves are counted");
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
            for (uint32_t pass = 0; pass < 4; pass++)
                require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::IoDrain,
                        "shard publication drain MUST survive more than three IO passes");
        }
        require(f.server.worker_of_shard(sid) == f.source && set.state == OpState::Issued,
                "publication fence preserves owner and queued SET");
        for (uint32_t tid : f.server.placement().ifid_threads()) f.server.lb_ack(tid);
        require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::ExDrain,
                "executor drain opens only after all producers publish");
        require(!f.loops[f.source].owner_quiesced() && !f.server.lb_all_ex_acked(),
                "real queued SET prevents executor quiescence");
        for (uint32_t pass = 0; pass < 4; pass++)
            require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::ExDrain,
                    "shard executor drain MUST survive more than three IO passes");
        require(f.server.worker_of_shard(sid) == f.source && set.state == OpState::Issued,
                "executor fence preserves owner and queued SET");
        require(!f.server.lb_timed_out() && f.server.lb_transition_refused_ == 0,
                "a shard drain outlives passes without progress");
        require(f.loops[f.source].drain_tasks(true) == 1, "original owner executes its queued SET");
        require(client.rob().drain([](Op&) {}) == 1, "queued SET retires exactly once");
        for (uint32_t tid : f.server.placement().ex_threads()) {
            require(f.loops[tid].owner_quiesced(), "executor is quiescent after its queued work");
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

    // rel123tix: without reorder only the coordinator's tail enforced the shard-drain deadline,
    // while IoDrain/ExDrain pause every IO's parse. A coordinator inside a long command (an
    // EVAL past its time limit, KEYS, a large DEL) froze all connections for that command's
    // whole length. Any IO tail now ends an expired drain; an unexpired one survives it.
    template <bool Fused>
    static void lb_shard_peer_timeout() {
        for (LbStage stage : {LbStage::IoDrain, LbStage::ExDrain}) {
            Fixture<Fused> f;
            const int32_t sid = f.sid();
            require(!f.server.held_owners(), "default shard move (no reorder held owners)");
            f.server.lb_epoch_.store(1);
            f.server.lb_coordinator_ = f.io_id == 0 ? 1 : 0;  // a busy peer coordinates
            f.server.lb_shard_moves_ = {
                {static_cast<uint32_t>(sid), f.source, f.destination, 1, 0}};
            f.server.lb_deadline_ns_.store(now_ns() + LbAutotune::kMoveTimeoutNs);
            f.server.lb_start_shard_drain();
            if (stage == LbStage::ExDrain) {
                for (uint32_t tid : f.server.placement().ifid_threads()) f.server.lb_ack(tid);
                require(f.server.lb_begin_ex_drain(), "coordinator opened the executor drain");
            }
            f.io.lb_pass_begin();
            require(f.io.lb_pause_id_ == UINT64_MAX && f.io.lb_control_pass() &&
                        f.server.lb_stage() == stage,
                    "a live shard drain pauses this IO and survives its tail");
            f.server.lb_deadline_ns_.store(now_ns() - 1);  // the coordinator never came back
            require(f.io.lb_control_pass() && f.server.lb_stage() == LbStage::Idle &&
                        f.server.lb_transition_refused_ == 1 &&
                        f.server.lb_policy_->stall.shard_timeouts == 1 &&
                        f.server.worker_of_shard(sid) == f.source &&
                        f.server.lb_bucket_moves() == 0,
                    "a non-coordinator IO ends an expired shard drain without moving the shard");
            f.io.lb_pass_begin();
            require(f.io.lb_pause_id_ == 0, "the next pass resumes this IO's parse");
        }
        std::printf("PASS LB expired shard drain ends at a peer IO tail mode=%s\n", "1s");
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
        lb_idle_epoch<true>();
        lb_continuous_arrivals<true, true>();
        lb_continuous_arrivals<true, false>();
        lb_destination_and_executor();
        lb_shard_progress<true>();
        lb_shard_peer_timeout<true>();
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
        LbFixture(uint32_t owners = Fused ? 8 : 2)
            : Fixture<Fused>(true, Fused ? owners : 8, Fused ? 2 * owners : 16) {
            require(this->server.shard_owner_count() == owners, "LB fixture owner count");
            this->server.cfg_.client_lb = 0;
        }
    };

    static constexpr std::array<uint32_t, 6> lb_owner_counts{2, 4, 8, 16, 32, 64};

    static void require_lb(bool ok, uint32_t owners, const char* message) {
        if (!ok) std::fprintf(stderr, "LB owners=%u: ", owners);
        require(ok, message);
    }

    // C3 consumes service cuts, not a periodic sample of bucket visits.
    // Exercise every old logical width with the production controller.
    static void lb_stationary_all() {
        for (unsigned n : lb_owner_counts) {
            pull_test::World w(n);
            for (unsigned step = 0; step < 4096; ++step) {
                w.time += w.dt;
                for (unsigned i = 0; i < n; ++i) w.demand(i, 4);
            }
            require(w.attempts.empty() && std::accumulate(w.bells.begin(), w.bells.end(), 0u) == 0,
                    "uniform busy owners never attract a pull");
        }
    }
    template <bool Fused>
    static void lb_hot(unsigned owners = 8, bool modest = false) {
        // One worker has work in both of its shards, all others sleep. One of the two goes to a sleeper, after a
        // gather of intervals that agree, and nobody is woken for the comparing. Nobody has measured a move
        // yet, so the first one has to earn an honest guess: 13 ms.
        pull_test::World w(owners);
        for (unsigned i = 1; i < owners; ++i) w.idle(i);
        for (unsigned i = 0; i < 4096 && w.attempts.empty(); ++i) {
            w.time += w.dt;
            w.demand(0, modest ? 8 : 3);
        }
        require(w.attempts.size() == 1 && w.attempts.front().from == 0 &&
                    w.owner(w.attempts.front().sid) == 0 && w.attempts.front().idle &&
                    std::accumulate(w.bells.begin(), w.bells.end(), 0u) == 0,
                "a sleeping peer gets a paid shard, and nobody was woken to compare");
        const unsigned taker = w.attempts.front().to, sid = w.attempts.front().sid;
        w.finish(true);
        require(w.owner(sid) == taker && w.ctl.counts(taker).moves == 1, "one adoption");
        // Each of the two has one loaded shard now: that one stays where it is.
        for (unsigned i = 0; i < 4096; ++i) {
            w.time += w.dt;
            w.demand(taker, 4, sid);
            w.demand(0, 4);
        }
        require(w.attempts.size() == 1,
                "a worker's one loaded shard does not move, and nothing comes back");
    }
    static void lb_hot_all() {
        for (unsigned n : lb_owner_counts) lb_hot<true>(n, true);
    }
    // The comparing asks nobody: no notice is armed for a peer and none has to be cancelled.
    static void lb_clearable() {
        pull_test::World w(2);
        w.idle(1);
        for (unsigned i = 0; i < 16; ++i) {
            w.time += w.dt;
            w.demand(0, 4);
            require(!w.ctl.ready(1) && !w.ctl.ready(0), "no notice for a comparison");
        }
        w.time += w.dt;
        w.demand(1, 4);
        require(w.attempts.empty() && !w.bells[0] && !w.bells[1], "nobody was woken");
    }
    static void lb_sampling_all() {
        for (unsigned n : lb_owner_counts) {
            pull::Account account(n, 1);
            for (unsigned sid = 0; sid < n; ++sid) account.slice(sid, sid + 1);
            require(account.data().owner_exact == n * (n + 1) / 2, "all shard service accounted");
            for (unsigned sid = 0; sid < n; ++sid)
                require(account.data().shards[sid].exact == sid + 1,
                        "service charged to correct shard");
        }
    }
    template <bool Fused>
    static void lb_lazy_gather() {
        // A decision needs a gather of intervals that agree: none before.
        pull_test::World w(8);
        w.idle(1);
        for (unsigned i = 0; i < rounds::width; ++i) {
            w.time += w.dt;
            w.demand(0, 4);
        }
        require(!w.ctl.counts(0).notices && !w.ctl.ready(1) && w.attempts.empty(),
                "no decision before a gather of intervals");
    }
    template <bool Fused>
    static void lb_no_move() {
        pull_test::World w(2);
        w.idle(1);
        for (unsigned i = 0; i < 4096; ++i) {
            w.time += w.dt;
            w.demand(0, 1, 0);
        }
        require(w.ctl.counts(0).levels && w.attempts.empty(), "indivisible work cannot pay");
    }
    template <bool Fused>
    static void lb_step_floor() {
        pull_test::World w(2);
        w.idle(1);
        w.time += w.dt;
        w.demand(0, 4);
        require(w.attempts.empty(), "first observation cannot qualify");
        for (unsigned i = 0; i < 4096 && w.attempts.empty(); ++i) {
            w.time += w.dt;
            w.demand(0, 4);
        }
        require(w.attempts.size() == 1 && w.attempts[0].gain >= 2 * w.attempts[0].price,
                "only a proposal that pays twice its price qualifies");
        w.finish(false);
        require(w.ctl.counts(1).refusals == 1 && w.owner(w.attempts[0].sid) == 0,
                "refusal retains custody");
    }

    template <bool Fused>
    static void lb_census_read_only() {
        LbFixture<Fused> f;
        Shard& physical = f.server.shard(f.sid());
        const std::string key = f.key(f.sid());
        const uint64_t hash = FlatStore::hash_key(slice(key));
        physical.set_cached_now_ms(1000);
        KvObj* object = kvobj_new_string(slice(key), Slice("expired-accounting-witness"), 1001);
        require(
            object && physical.store().insert(hash, object) == FlatStore::InsertResult::Inserted,
            "read-only fold planted a real expiring object");
        physical.set_cached_now_ms(1002);
        auto* account = f.server.fused_drain_budget(f.source).load_account();
        require(account, "C3 accounting armed");
        account->slice(f.sid(), 17);
        const uint64_t bytes = physical.store().object_bytes();
        const uint64_t expired = physical.stats().expired;
        require(physical.store().size() == 1 && physical.store().expire_count() == 1,
                "expiry window is armed before accounting (no skip)");
        account->request();
        require(physical.store().size() == 1 && physical.store().expire_count() == 1 &&
                    physical.store().object_bytes() == bytes &&
                    physical.stats().expired == expired &&
                    account->data().shards[f.sid()].exact == 17,
                "a census preserves objects, TTLs, bytes and owner sample counters");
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
                                "tomokv_clientlb_cross_domain_moves:17"}) {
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
                    legacy_schema ? "PRE" : "POST", "1s", databases);
    }

    static void deadcode2_info_all(bool legacy_schema = false) {
        for (uint32_t databases : {1u, 4u}) {
            deadcode2_info<true>(databases, legacy_schema);
        }
    }

    static void lb_signals() {
        deadcode2_info_all();
        lb_stationary_all();
        lb_hot_all();
        lb_clearable();
        lb_sampling_all();
        lb_lazy_gather<true>();
        lb_no_move<true>();
        lb_step_floor<true>();
        lb_census_read_only<true>();
    }

#include "signalacct_core_checks.inc"
    // Drains owner session work through the real executors; wave14 and the block11 checks use it.
    static void drain_owner_sessions(Fixture<true>& f) {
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
        require(false, "session owner work did not drain");
    }
#include "wave13_checks.inc"
#include "wave14_checks.inc"
#include "lanefull_checks.inc"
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
        // An old value that fits one frame is put aside at once, and the write goes on; the task
        // does not wait for the file writer.
        require(owner.snapshot_backlogs_[sid].empty() && store.snapshot_preimages() == 1,
                "current owner put the old value aside and ran the write");
        require(owner.service_snapshot_backlogs(32) == 0, "no snapshot backlog is left");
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
            typename ExLoop::NotifyBatchScope scope(&loop);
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
        std::printf("PASS deadfused notify %s: 32 held, 33rd flushes, tail published\n", "1s");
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
#endif  // TOMO_STRICT5POLL_ONLY
};
}  // namespace tomo

#ifndef TOMO_CORE_CONCURRENCY_EMBED
template tomo::IoLoop::DispatchResult tomo::IoLoop::parse_and_dispatch<true, 0>(tomo::Client*);

// The frame of one row can hold many whole servers. With the address sanitizer that is more than the usual 8 MB
// of stack, and a program gets its stack when it starts. So it starts once more with a larger one.
static void take_a_large_stack(char** argv) {
    rlimit stack{};
    if (getrlimit(RLIMIT_STACK, &stack)) return;
    const rlim_t enough = std::min<rlim_t>(64 << 20, stack.rlim_max);
    if (stack.rlim_cur >= enough) return;
    stack.rlim_cur = enough;
    if (!setrlimit(RLIMIT_STACK, &stack)) execv("/proc/self/exe", argv);
}

int main(int argc, char** argv) {
    take_a_large_stack(argv);
    using T = tomo::CoreConcurrencyTest;
    T::require(argc == 2, "select one regression row");
    const std::string row = argv[1];
    const bool rlkey = row == "rlrelax" || row.starts_with("rlrelax-") ||
                       row.starts_with("strictorder") || row.starts_with("rl12");
    T::require(tomo::command_registry_init(false, rlkey, rlkey), "command registry initialization");
    // Only schedules for cut-slot pressure borrow the strict FIFO in a default build.
    if (row == "stallfix" || row == "block11" || row.starts_with("hang12"))
        tomo::ScatterArenaPool::snapshot_window = tomo::ScatterArenaPool::kStrictSnapshotWindow;
#if defined(TOMO_STRICT5POLL_ONLY)
    T::strict5poll_all(row);
#elif defined(TOMO_LANEFULL_ONLY)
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
        T::slowlog_completion<true>();
        T::wave5_dispatch_defer<true>();
    } else if (row == "wave5-dispatch") {
        T::wave5_dispatch_defer<true>();
    } else if (row == "slowlog-completion") {
        T::slowlog_completion<true>();
    } else if (row == "slowlog-completion-negative")
        T::slowlog_completion<true>(true);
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
        // snapstall11 drain bound: a non-shutdown snapshot's cut drain gives up, 1s.
        T::snapstall11_drain_bound<true>();
    } else if (row == "snapstall11" || row.starts_with("snapstall11-")) {
        // chaos11 N3: background snapshot + same-connection atomic MSET cycle, 1s, 1 and
        // 16 databases; snapstall11-1s-db<1|16> selects one variant.
        bool ran = false;
        for (unsigned db : {1u, 16u}) {
            const std::string name =
                std::string("snapstall11-") + "1s" + "-db" + std::to_string(db);
            if (row != "snapstall11" && row != name) continue;
            ran = true;
            T::snapstall11_cycle<true>(db);
        }
        T::require(ran, "select snapstall11 or snapstall11-1s-db<1|16>");
    } else if (row == "snapstall12" || row.starts_with("snapstall12-")) {
        // A save's cut drain beside an EXEC refused at either of the two windows.
        bool ran = false;
        for (unsigned db : {1u, 16u})
            for (unsigned atomic : {0u, 1u}) {
                const std::string name = std::string("snapstall12-") + "1s" + "-db" +
                                         std::to_string(db) + "-a" + std::to_string(atomic);
                if (row != "snapstall12" && row != name) continue;
                ran = true;
                T::snapstall12_pending_exec<true>(db, atomic, true);
#if !TOMO_STRICT_BUILD
                T::snapstall12_pending_exec<true>(db, atomic, false);
#endif
            }
        T::require(ran, "select snapstall12 or snapstall12-1s-db<1|16>-a<0|1>");
    } else if (row.starts_with("collapse11-hunt-")) {
        // collapse11 evidence (not a gate row): collapse11-hunt-1s[-<iterations>] counts
        // arenas left referenced by lost decrements of a shared owner counter on hardware.
        const bool fused = row.starts_with("collapse11-hunt-1s");
        T::require(fused, "select collapse11-hunt-1s[-<iterations>]");
        const std::string tail = row.substr(std::strlen("collapse11-hunt-1s"));
        const unsigned iterations = tail.size() > 1 && tail[0] == '-'
                                        ? static_cast<unsigned>(std::stoul(tail.substr(1)))
                                        : 20000u;
        T::collapse11_hunt<true>(1, iterations);
    } else if (row == "collapse11" || row.starts_with("collapse11-")) {
        // collapse11: MVCC cleanup by two owners after one of a group's shards moved, 1s,
        // 1 and 16 databases; collapse11-1s-db<1|16> selects one variant.
        bool ran = false;
        for (unsigned db : {1u, 16u}) {
            const std::string name = std::string("collapse11-") + "1s" + "-db" + std::to_string(db);
            if (row != "collapse11" && row != name) continue;
            ran = true;
            T::collapse11_shard_move<true>(db);
        }
        T::require(ran, "select collapse11 or collapse11-1s-db<1|16>");
    } else if (row == "hang12" || row.starts_with("hang12-")) {
        // hang12: a read-local lowering of an already-published MGET joined the plain-cut FIFO
        // under its connection's next frame id and outlived its admission at the head; frame and
        // lane waiters, plain and reordered demotion entries; hang12-<frame|lane>-<plain|r7>
        // selects one variant. hang12-head-<room|gate>-<plain|r7>: a frame queued at the FIFO head
        // while the lowering has room, and with the lane at its parse gate (part 2, audit F3).
        bool ran = false;
        for (bool frame : {true, false})
            for (bool r7 : {false, true}) {
                const std::string name =
                    std::string("hang12-") + (frame ? "frame" : "lane") + (r7 ? "-r7" : "-plain");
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
        T::require(ran,
                   "select hang12, hang12-<frame|lane>-<plain|r7> or "
                   "hang12-head-<room|gate>-<plain|r7>");
    }
#if !TOMO_STRICT_BUILD
    else if (row == "strict7starve-admission") {
        T::strict7starve_admission();
    }
#endif
    else if (row == "strict3gate" || row.starts_with("strict3gate-")) {
        T::strict3gate_all(row);
    }
    // FIN18: the read-cut floor bookkeeping rows run in both engines' fixtures (lat16_checks.inc).
    else if (row == "lat16-floor" || row.starts_with("lat16-floor-")) {
        T::lat16_floor_all(row);
    }
    // POOL20: one IO, several pools, one floor slot (pool20_checks.inc; strict fixtures only).
    else if (row == "pool20-floor" || row.starts_with("pool20-floor-")) {
        T::pool20_floor_all(row);
    }
#if TOMO_STRICT_BUILD
    else if (row == "strict3fix") {
        T::strict3fix_core();
    } else if (row.starts_with("strict3fix-nc-")) {
        T::strict3fix_nc(row);
    } else if (row == "strict4gate") {
        T::strict4gate_core();
    } else if (row.starts_with("strict4gate-nc-")) {
        T::strict4gate_nc(row);
    } else if (row == "strict4fix" || row.starts_with("strict4fix-")) {
        T::strict4fix_core(row);
    } else if (row == "strict5poll" || row.starts_with("strict5poll-")) {
        T::strict5poll_all(row);
    } else if (row == "mkoptfix" || row.starts_with("mkoptfix-")) {
        T::mkoptfix_all(row);
    } else if (row == "mkoptfix2" || row.starts_with("mkoptfix2-")) {
        T::mkoptfix2_all(row);
    } else if (row == "strict7starve" || row.starts_with("strict7starve-")) {
        T::strict7starve_all(row);
    } else if (row.starts_with("strict14-")) {
        T::strict14_all(row);
    } else if (row == "strict3mget" || row.starts_with("strict3mget-")) {
        T::strict3mget_core(row);
    } else if (row == "strictplumb") {
        T::strictplumb_all();
    }
#endif
    else if (row == "rl12strictfix" || row.starts_with("rl12strictfix-")) {
        T::rl12strictfix_all(row);
    } else if (row == "rl12partial") {
        for (const char* name : {"suffix", "refusal", "tombstones", "compact"})
            for (const char* arm : {"plain", "r7"})
                for (uint32_t size : {100u, 4096u})
                    T::rlorder_cycle(std::string("partial-") + name, arm, size);
    } else if (row == "rl12pub" || row.starts_with("rl12pub-")) {
        T::rl12pub_all(row);
    } else if (row == "rl12broad2" || row.starts_with("rl12broad2-")) {
        T::rl12_broad2_all(row);
    } else if (row == "rl12broad" || row.starts_with("rl12broad-")) {
        T::rl12_broad_all(row);
    } else if (row == "rlrelax" || row.starts_with("rlrelax-")) {
        bool ran = false;
        for (const char* klass : {"owner-read", "owner-read-mget", "own-write", "exec-demote",
                                  "exec-demote-rev", "owner-read-second", "write-demotes-read",
                                  "control-other-key", "owner-read-same", "owner-read-second-same",
                                  "exec-demote-same", "write-then-read", "mget-same", "hash-same"})
            for (const char* arm : {"plain", "r7"})
                for (uint32_t size : {100u, 4096u}) {
                    const std::string name =
                        "rlrelax-" + std::string(klass) + "-" + arm + "-" + std::to_string(size);
                    if (row != "rlrelax" && row != name) continue;
                    ran = true;
                    T::rlorder_cycle(klass, arm, size);
                }
        T::require(ran, "select rlrelax or an exact rlrelax variant");
    } else if (row == "strictorder" || row.starts_with("strictorder-")) {
        T::strict_order_all(row);
    } else if (row == "rlorder" || row.starts_with("rlorder-")) {
        // rlorder: same-key order is required; disjoint reads can execute out of order.
        // rlorder-<class>-<plain|r7|rl0>-<value bytes> selects one variant (see rlorder_checks.inc).
        bool ran = false;
        for (const char* klass :
             {"owner-read", "owner-read-mget", "own-write", "exec-demote", "exec-demote-rev",
              "owner-read-second", "write-demotes-read", "control-other-key"})
            for (const char* arm : {"plain", "r7", "rl0"})
                for (uint32_t size : {100u, 4096u}) {
                    const std::string k = klass;
                    if (size != 100 && !k.starts_with("exec-demote")) continue;
                    const std::string name =
                        "rlorder-" + k + "-" + arm + "-" + std::to_string(size);
                    if (row != "rlorder" && row != name) continue;
                    ran = true;
                    T::rlorder_cycle(k, arm, size);
                }
        T::require(ran, "select rlorder or rlorder-<class>-<plain|r7|rl0>-<bytes>");
    } else if (row == "rlxshard" || row.starts_with("rlxshard-")) {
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
    } else if (row == "hot8hang11" || row.starts_with("hot8hang11-")) {
        // hot8hang11: a boundary service runs a connection's younger bare MSET part ahead of its
        // older one; the two groups then wait for each other forever. 1s, 1 and 16
        // databases; hot8hang11-1s-db<1|16> selects one variant.
        bool ran = false;
        for (unsigned db : {1u, 16u}) {
            const std::string name = std::string("hot8hang11-") + "1s" + "-db" + std::to_string(db);
            if (row != "hot8hang11" && row != name) continue;
            ran = true;
            T::hot8hang11_cycle<true>(db);
        }
        T::require(ran, "select hot8hang11 or hot8hang11-1s-db<1|16>");
    } else if (row == "drain") {
        T::drain_ack();
        for (unsigned db : {1u, 16u})
            for (unsigned atomic : {0u, 1u}) {
                T::wave13_flush_unpublished(db, atomic);
                T::wave14_placed_exec(db, atomic);
            }
    } else if (row == "route") {
        T::route_order();
        T::lb_stalls();
        T::lb_signals();
        T::lanefull_all();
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
    else if (row == "signalacct-report-1s") {
        T::signalacct_report<true>();
        return 0;
    } else if (row == "lbfix")
        T::lb_signals();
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
        T::lb_lazy_gather<true>();
    } else if (row == "lbfix-no-move") {
        T::lb_no_move<true>();
    } else if (row == "lbfix-step") {
        T::lb_step_floor<true>();
    } else if (row == "lbfix-read-only") {
        T::lb_census_read_only<true>();
    } else if (row == "lbstall")
        T::lb_stalls();
    else if (row == "lbshard-peer-timeout") {
        T::lb_shard_peer_timeout<true>();
    } else if (row == "lbshard") {
        T::lb_shard_progress<true>();
    } else if (row == "snapshot")
        T::snapshot_forward();
    else if (row == "config") {
        for (bool range : {false, true}) {
            T::transfer_config<true>(range);
        }
    } else if (row == "notify") {
        for (bool range : {false, true}) {
            T::transfer_notify<true>(range);
        }
    } else
        T::require(false, "unknown regression row");
#endif
    std::printf("PASS core concurrency %s (state assertions fired)\n", argv[1]);
}

#endif  // TOMO_CORE_CONCURRENCY_EMBED
