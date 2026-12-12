// Process boot, split worker lifetimes (tomokv-split only), signal publication and final shutdown.
// Main owns configuration storage, Server, listeners and guards through worker
// join. Recovery restores hash material before routing; listeners accept only
// after their owners load. Guards disarm signals before Server destruction.
//
// Fused startup lives in genthread.cc; separating
// their instantiations keeps this translation unit's optimization independent.
#include "core/boot_support.h"
#include "core/cfgfix.h"
#include <pthread.h>
#include <sched.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/server.h"
#include "base/alloc.h"
#include "core/io_loop.h"
#include "core/ex_loop.h"
#include "core/genthread.h"
#include "core/fused_boot_gate.h"
#include "core/signal_doorbell.h"
#include "core/shutdown_report.h"
#include "cmd/command.h"
#include "cmd/acl.h"
#include "net/unix_listener.h"
#include "persist/aof.h"

using namespace tomo;


// Explicitly instantiate reply_int<Op::Sink> in main.o for both database runtimes:
// WAIT no longer pulls it in. The linker keeps one weak definition for every caller
// (INCR and other integer replies); link order selects main.o's ordinarily inlined
// copy rather than xshard.o's differently inlined one.
template void tomo::reply_int<tomo::Op::Sink>(tomo::Op::Sink&&, long long);

// Signal-handler state. A handler may only touch lock-free atomics, so the thread table is a
// fixed array of atomics published through an atomic count: arm() fills the slots, then stores the
// count (release); the handler loads the count (acquire) and walks exactly that many entries. No
// vector, no reallocation, no torn size/data pair. Everything is cleared again before Server is
// destroyed, so a late signal finds nothing to poke instead of a dead object.
//
// Publication happens with SIGINT/SIGTERM blocked on this thread and the handlers are installed
// only afterwards. Until arm() returns, SIGINT/SIGTERM keep the default action (terminate), which
// is the right answer while Server::init is still allocating tables and no thread exists to stop
// rather than acknowledging a stop with no initialized target. disarm() installs
// SIG_IGN, so a signal after teardown cannot re-enter the handler.
static std::atomic<Server*> g_signal_server{nullptr};
static std::array<std::atomic<ThreadCtx*>, kMaxThreads> g_signal_threads{};
static std::atomic<uint32_t> g_signal_thread_count{0};
static std::atomic<bool> g_signal_armed{false};

static_assert(std::atomic<Server*>::is_always_lock_free);
static_assert(std::atomic<ThreadCtx*>::is_always_lock_free);
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<uint8_t>::is_always_lock_free);

// Async handler after arm's release publication; borrows only published live
// server/thread pointers. Requests a persisted stop while owners remain alive,
// or sets relaxed stop flags and rings the doorbell. SIGINT while a signal stop is
// pending or shutdown has begun (after SIGTERM, SIGINT or SHUTDOWN) exits immediately
// with status 1. No allocation, locks or waits are allowed here.
static void on_signal(int sig) {
    if (!g_signal_armed.load(std::memory_order_acquire)) return;
    if (Server* server = g_signal_server.load(std::memory_order_acquire)) {
        // Redis 7.4: SIGINT while a signal stop is already scheduled means "exit now" without
        // waiting for the save (exit status 1: not a clean shutdown). Only async-signal-safe
        // calls: two atomic loads, write(2) and _exit(2).
        if (sig == SIGINT && (server->signal_shutdown_pending() ||
                              server->shutting_down().load(std::memory_order_relaxed))) {
            static constexpr char kInsist[] = "You insist... exiting now.\n";
            (void)!::write(STDERR_FILENO, kInsist, sizeof(kInsist) - 1);
            ::_exit(1);
        }
        // Keep owners alive until the ordinary IO save path has persisted the final cut.
        // Wake the elected IO immediately, keeping all owners alive for its shutdown save.
        if (server->request_signal_shutdown(sig == SIGINT)) {
            server->debug_sleep_coordinator().interrupt();
            signal_doorbell_request_notify();
            return;
        }
        server->shutting_down().store(true, std::memory_order_relaxed);
        server->debug_sleep_coordinator().interrupt();
    }
    const uint32_t count = g_signal_thread_count.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < count; i++) {
        ThreadCtx* thread = g_signal_threads[i].load(std::memory_order_relaxed);
        if (thread) thread->stop_flag().store(true, std::memory_order_relaxed);
    }
    signal_doorbell_notify();
}

// Main-thread RAII owner of process SIGINT/SIGTERM handlers and the global
// borrowed Server/ThreadCtx table. Arm before launching workers; destroy after
// join but before Server. Release stores pair with handler acquire loads.
// Installation failure disarms and returns false. Disarm ignores sigaction
// errors; concurrent teardown with a still-running worker is not supported.
class ScopedSignalHandlers {
public:
    bool arm(Server& server) {
        if (server.nthreads() > kMaxThreads) return false;
        sigset_t blocked{}, previous{};
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGINT);
        sigaddset(&blocked, SIGTERM);
        if (::pthread_sigmask(SIG_BLOCK, &blocked, &previous) != 0) return false;

        for (uint32_t i = 0; i < server.nthreads(); i++)
            g_signal_threads[i].store(&server.thread(i), std::memory_order_relaxed);
        g_signal_server.store(&server, std::memory_order_release);
        g_signal_thread_count.store(server.nthreads(), std::memory_order_release);

        struct sigaction action {};
        action.sa_handler = on_signal;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESTART;
        const bool installed = ::sigaction(SIGINT, &action, nullptr) == 0 &&
                               ::sigaction(SIGTERM, &action, nullptr) == 0;
        if (installed) g_signal_armed.store(true, std::memory_order_release);
        (void)::pthread_sigmask(SIG_SETMASK, &previous, nullptr);
        if (!installed) disarm();
        return installed;
    }

    ~ScopedSignalHandlers() { disarm(); }

private:
    void disarm() {
        if (!g_signal_server.load(std::memory_order_relaxed) &&
            !g_signal_armed.load(std::memory_order_relaxed))
            return;
        struct sigaction ignore {};
        ignore.sa_handler = SIG_IGN;
        sigemptyset(&ignore.sa_mask);
        (void)::sigaction(SIGINT, &ignore, nullptr);
        (void)::sigaction(SIGTERM, &ignore, nullptr);
        g_signal_armed.store(false, std::memory_order_release);
        g_signal_thread_count.store(0, std::memory_order_release);
        g_signal_server.store(nullptr, std::memory_order_release);
        for (auto& thread : g_signal_threads) thread.store(nullptr, std::memory_order_relaxed);
    }
};

#if TOMO_SPLIT_BUILD
// Worker entry pins to a CPU from Topology's intersection with sched_getaffinity.
// A negative CPU leaves affinity unchanged. The setter's error is ignored, so
// callers must supply an allowed CPU; failure leaves the thread unpinned.
static void pin_to(int cpu) {
    if (cpu < 0) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}
#endif

// Entry contract for both compiled database variants below: run on the main
// thread before workers exist; own configuration backing storage, Server and
// guards until join. Recovery plans precede shard loading; load/boot mutexes
// publish setup before serving and workers release-publish ready roles.
// Returns 1 for reported setup/activation failures, 0 for help or clean stop.
// Server::init allocation failure is handled; other allocation exceptions are
// not translated here. Boot waits can block until workers report or stop.
#if TOMO_SINGLE_DATABASE
int tomokv_multidb_main(int argc, char** argv);
// One boot decision; the kind-A artifact can force the legacy representation
// here without rewriting or relinking any instruction-path code.
__attribute__((noipa)) bool tomokv_multidb_boot(uint32_t databases) { return databases > 1; }
int main(int argc, char** argv) {
#elif defined(TOMO_DUAL_DATABASE)
int tomokv_multidb_main(int argc, char** argv) {
#else
int main(int argc, char** argv) {
#endif
    // Phase 1: establish teardown order, seed hashes and parse configuration.
    // Declared before every other automatic: once armed on a clean runtime shutdown, this emits
    // only after all later-declared objects (including server/loops/listeners/signals) destruct.
    ShutdownReportFinalLine final_shutdown_line;

    // Initialize hash material before any key is hashed. Only a complete
    // getrandom read replaces the defaults; failure or a short read leaves
    // those deterministic defaults in place and does not prevent boot.
    {
        uint64_t hash_material[3] = {};
        if (getrandom(hash_material, sizeof(hash_material), 0) == sizeof(hash_material)) {
            g_hash_seed = hash_material[0];
            g_sip_k0 = hash_material[1];
            g_sip_k1 = hash_material[2];
        }
    }

    Config cfg;
    ConfigParseState parse_state;
    parse_state.quiet_compatibility_warnings = true;
    std::vector<std::string> token_store;  // owns conf-file tokens; Config keeps views into it
    std::vector<const char*> cli_tokens;

    // Redis-style optional first argument: ./tomokv tomokv.conf. Flags override that file.
    const char* conf_path = nullptr;
    for (int i = 1; i < argc; i++) {
        if (i == 1 && argv[i][0] != '-') {
            conf_path = argv[i];
        } else {
            cli_tokens.push_back(argv[i]);
        }
    }
    cfg.conf_path = conf_path;  // retained for CONFIG REWRITE; points into argv, which outlives us
    if (conf_path) {
        std::vector<size_t> conf_line_ends;
        std::vector<ConfigFileLine> conf_lines;
        if (!load_conf_file(conf_path, token_store, &conf_line_ends, &conf_lines)) return 1;
        const int rc =
            parse_config_file(token_store, conf_line_ends, cfg, parse_state, argv[0], &conf_lines);
        if (rc != kConfigParsed) {
            return rc == kConfigHelp ? 0 : 1;
        }
    }
    // CLI parses second so flags override the file.
    {
        const int rc = parse_config_args(cli_tokens, cfg, parse_state, 2, argv[0]);
        if (rc != kConfigParsed) return rc == kConfigHelp ? 0 : 1;
    }
    if (validate_config(cfg) != kConfigParsed) return 1;
#if TOMO_STRICT_BUILD
    if (!cfg.strict_order) {
        std::fprintf(stderr, "tomokv-strict always uses strict order; use tomokv for --strict-order 0\n");
        return 1;
    }
    if (!cfg.atomic) {
        std::fprintf(stderr, "tomokv-strict requires --atomic 1\n");
        return 1;
    }
    if (cfg.thread_mode != ThreadMode::Fused) {
        std::fprintf(stderr, "tomokv-strict requires --thread-mode 1s; --thread-mode 2s is unsupported\n");
        return 1;
    }
#endif
#if TOMO_SINGLE_DATABASE
    if (tomokv_multidb_boot(cfg.databases)) return tomokv_multidb_main(argc, argv);
#endif
#ifdef TOMO_TORNREG_OFF
    std::fprintf(stderr, "torn-read protection compiled out: measurement control, not a product build\n");
#endif
    cfg_report_compatibility_warnings(cfg);
    // Phase 2: resolve process, transport, command registry and placement state.
    if (!cfgfix_process_boot(cfg)) return 1;
    if (!reorder_available()) cfg.reorder = 0;
    // Latch the engine before constructing any Ring. All rings must agree on
    // the doorbell mechanism. No worker exists yet, so this plain store needs
    // no cross-thread synchronization.
    if (cfg.net_io == NetIoEngine::Epoll) {
        g_ring_epoll_mode = true;
        std::fprintf(stderr, "--net-io epoll: using syscall persistence (no io_uring ring)\n");
    }
    std::unique_ptr<TlsContext> tls_context;
    if (cfg.tls_port) {
        std::string tls_error;
        tls_context = TlsContext::create(cfg, tls_error);
        if (!tls_context) {
            std::fprintf(stderr, "TLS configuration failed: %s\n", tls_error.c_str());
            return 1;
        }
    }
    if (!command_registry_init(cfg.tls_port != 0, !thread_mode_split(cfg.thread_mode),
                               Server::read_local_enabled(cfg))) {
        std::fprintf(stderr, "command registry init failed\n");
        return 1;
    }

    Server srv;
    if (!srv.prepare_boot(cfg)) {
        std::fprintf(stderr, "placement/geometry resolution failed\n");
        return 1;
    }

    ring_read_test_hook();
    if (cfg.net_io != NetIoEngine::Epoll) {
        std::vector<int> ring_cpus;
        if (cfg.pin_threads)
            for (const auto& thread : srv.placement().threads())
                ring_cpus.push_back(thread.cpu);
        unsigned failed_worker = 0;
        const char* failed_role = nullptr;
        if (!ring_reserve_boot(srv.placement().total_threads(),
                               !thread_mode_split(cfg.thread_mode),
                               failed_worker, failed_role,
                               cfg.pin_threads ? ring_cpus.data() : nullptr)) {
            cfg_process_sidecar(cfg).configured_uring_fallback = true;
            cfg.net_io = NetIoEngine::Epoll;
            g_ring_epoll_mode = true;
            std::fprintf(stderr,
                         "WARNING: io_uring worker %u %s ring failed: errno=%d (%s); "
                         "server is running on epoll (syscall persistence)\n",
                         failed_worker, failed_role, g_ring_boot_errno,
                         std::strerror(g_ring_boot_errno));
        }
    }

    // Phase 3: select recovery input and restore its hash material before routing.
    std::unique_ptr<SnapshotLoadPlan> aof_base_plan;
    std::vector<std::unique_ptr<AofReplayPlan>> aof_plans;
    if (cfg.appendonly) {
        std::string warning, error;
        if (!aof_read_recovery(cfg, cfg.shards, aof_base_plan, aof_plans, warning, error)) {
            std::fprintf(stderr, "AOF load plan failed: %s\n", error.c_str());
            return 1;
        }
        if (!warning.empty()) std::fprintf(stderr, "AOF warning: %s\n", warning.c_str());
        if (aof_base_plan) {
            g_hash_kind = static_cast<HashKind>(aof_base_plan->hash_kind);
            g_hash_seed = aof_base_plan->hash_seed;
            g_sip_k0 = aof_base_plan->sip_k0;
            g_sip_k1 = aof_base_plan->sip_k1;
        } else if (!aof_plans.empty()) {
            const AofReplayPlan& plan = *aof_plans.front();
            g_hash_kind = static_cast<HashKind>(plan.hash_kind);
            g_hash_seed = plan.hash_seed;
            g_sip_k0 = plan.sip_k0;
            g_sip_k1 = plan.sip_k1;
        }
    }

    std::unique_ptr<SnapshotLoadPlan> load_plan;
    if (!aof_base_plan && aof_plans.empty()) {
        // The recovery input derives from the configured persistence destination. AOF recovery
        // keeps precedence; a missing dump boots empty, while an unreadable/corrupt dump fails.
        // Path construction and filesystem work remain entirely behind this boot-only gate.
        const std::string load_path = std::string(cfg.dir) + "/" + cfg.dbfilename;
        struct stat dump_stat;
        if (::stat(load_path.c_str(), &dump_stat) == 0) {
            std::string error;
            load_plan = snapshot_read_plan(load_path.c_str(), cfg.shards, error);
            if (!load_plan) {
                std::fprintf(stderr, "snapshot load plan failed: %s\n", error.c_str());
                return 1;
            }
            if (cfg.appendonly && !AofManager::seed_snapshot(cfg, load_path, *load_plan, error)) {
                std::fprintf(stderr, "AOF snapshot import failed: %s\n", error.c_str());
                return 1;
            }
        } else if (errno != ENOENT) {
            std::fprintf(stderr, "snapshot stat failed for '%s': %s\n", load_path.c_str(),
                         std::strerror(errno));
            return 1;
        }
    }
    if (load_plan) {
        // The router consumes the keyed hash, so its key material is part of the persisted format.
        // Restore it before Server::init builds shard ownership and before any loaded key is hashed.
        g_hash_kind = static_cast<HashKind>(load_plan->hash_kind);
        g_hash_seed = load_plan->hash_seed;
        g_sip_k0 = load_plan->sip_k0;
        g_sip_k1 = load_plan->sip_k1;
    }

    // Phase 4: validate allocation assumptions and initialize storage and ACLs.
    std::signal(SIGPIPE, SIG_IGN);  // send() errors arrive as -EPIPE on the CQE instead
    // Arm SIGINT/SIGTERM later, once their target thread contexts exist.

    if (!good_size_matches_allocator()) {
        std::fprintf(stderr, "good_size() disagrees with the allocator's size classes\n");
        return 1;
    }
    if (!FlatStore::pointer_encoding_supported()) {
        std::fprintf(stderr,
                     "fatal: FlatStore requires KvObj allocations below 2^48; "
                     "this virtual-address layout is unsupported\n");
        return 1;
    }
    const AofReplayPlan* active_aof_plan = aof_plans.empty() ? nullptr : aof_plans.back().get();
    try {
        if (!srv.init(cfg, active_aof_plan)) {
            std::fprintf(stderr, "server init failed\n");
            return 1;
        }
    } catch (const std::bad_alloc&) {
        std::fprintf(stderr, "server init failed: out of memory allocating shard tables\n");
        return 1;
    }
    srv.set_loading(true);
    command_bind_server(&srv);
    {
        std::string acl_error;
        if (!acl_initialize(srv, cfg, acl_error)) {
            std::fprintf(stderr, "%s\n", acl_error.c_str());
            return 1;
        }
    }

    // Phase 5: own the Unix pathname, arm signal delivery and select the runtime.
    // LateUnixListener owns the pathname and any untransferred fd. open() refuses a
    // socket with a live listener (and connect errors other than ECONNREFUSED); it
    // unlinks a stale socket or a non-socket entry before bind. Open only after the selected
    // runtime's load barrier so clients cannot connect before shard recovery.
    LateUnixListener unix_listener(cfg.unixsocket);
    SignalDoorbell signal_doorbell;
    if (!signal_doorbell.init()) {
        std::perror("eventfd shutdown doorbell");
        return 1;
    }
    ScopedSignalHandlers signal_handlers;
    if (!signal_handlers.arm(srv)) {
        std::perror("install signal handlers");
        return 1;
    }

    // Fused (1s) is the only runtime of the default build; split (2s) is tomokv-split's.
    if (!thread_mode_split(cfg.thread_mode)) {
        srv.topo().dump(stdout);
        return run_fused_server_selected(srv, aof_base_plan.get(), aof_plans, load_plan.get(),
                                         tls_context.get(), unix_listener, final_shutdown_line);
    }
#if TOMO_SPLIT_BUILD

    srv.topo().dump(stdout);
    print_boot_presentation(srv);

    // Placement decides every cpu directly. Pinning is relative to the process's ALLOWED set by
    // construction because both discovery and --place validation intersect with sched affinity.
    const uint32_t nthreads = srv.nthreads();
    std::vector<std::thread> pool;
    std::vector<IoLoop> ios(nthreads);
    std::vector<ExLoop> exs(nthreads);
    // Split owners always enter the ordinary executor, including after FLIP.
    std::mutex load_mu;
    std::condition_variable load_cv;
    uint32_t loaders_done = 0;
    bool load_ok = true;
    std::string load_error;
    // An io thread that fails to provision after the listeners were probed cannot report through
    // load_ok (that barrier has passed); it stops every thread and records the failure here so
    // the exit status says what happened instead of a silent 0.
    std::atomic<bool> io_boot_failed{false};
    FusedBootGate io_boot(static_cast<uint32_t>(srv.placement().ifid_threads().size()));
    auto activation_failed = [&] {
        io_boot_failed.store(true, std::memory_order_relaxed);
        io_boot.stop();
        for (uint32_t i = 0; i < nthreads; i++)
            srv.thread(i).stop_flag().store(true, std::memory_order_relaxed);
    };

    auto pin_for = [&](uint32_t tid) {
        if (cfg.pin_threads) pin_to(srv.placement().cpu_of_thread(tid));
    };
    auto report_graceful_shutdown = [&] {
        srv.snapshot().cancel_after_join(srv);
        // All owners and readers are quiescent. Release pending-entry references before IoLoop
        // destruction, then return their deferred ScatterState arenas to the correct IO-owned
        // pools. Server normally outlives those pools, so leaving this to FlatStore destructors
        // would leak the retained arenas.
        IoLoop::shutdown_release_abandoned_script_pins(srv);
        for (uint32_t sid = 0; sid < srv.nshards(); sid++)
            srv.shard(static_cast<int32_t>(sid)).store().atomic_shutdown_release_records();
        for (IoLoop& io : ios) io.reap_atomic_deferred();
        ShutdownReport report = collect_shutdown_report(srv, ios);
        print_shutdown_report_human(report);
        final_shutdown_line.arm(std::move(report));
        acl_shutdown();
    };

    // Phase 6: launch split owners with both role endpoints provisioned.
    // Owners must have rings before IO can dispatch or hand off clients; a
    // doorbell sent to an absent ring cannot wake the peer to consume its work.
    for (uint32_t tid : srv.placement().ex_threads())
        // Runs on physical worker tid, owning its persistence/ring guards across
        // role changes. Publishes load outcome under load_mu; main joins before
        // arrays die. Setup failure reports once and unwinds on this issuer.
        pool.emplace_back([&, tid] {
            DatabaseMap::WorkerLifetime database_worker(srv.databases(), tid);
            IoLoop::ShutdownOnIssuer shutdown_io{ios[tid]};
            SnapshotManager::WorkerLifetime snapshot_worker(srv.snapshot(), srv.thread(tid));
            AofManager::WorkerLifetime persistence_worker(srv.aof(), tid);
            pin_for(tid);
            ThreadCtx& self = srv.thread(tid);
            self.latch_placement(srv.topo());  // after pinning: sched_getcpu is only now truthful
            bind_thread_arena();               // per-worker jemalloc arena; no-op without it
            bool ok = self.init_task_inbox_local(srv.placement().ifid_threads(),
                                                 srv.placement().ex_threads());
            if (ok) ok = exs[tid].init(&srv, &self);
            std::string local_error;
            if (ok && aof_base_plan)
                ok = snapshot_load_owned(*aof_base_plan, srv, self, local_error);
            if (ok && !aof_plans.empty()) {
                for (const auto& plan : aof_plans) {
                    if (!aof_load_owned(*plan, srv, self, local_error)) {
                        ok = false;
                        break;
                    }
                }
            } else if (ok && load_plan) {
                ok = snapshot_load_owned(*load_plan, srv, self, local_error);
            }
            // Provision the opposite loop before runtime mutation is possible. Dormant IO creates
            // its ring/epoll/WB state but no listener and does not bind AOF, so boot loading still
            // happens before any connection can arrive and before the initial AOF writer exists.
            if (ok)
                ok = ios[tid].init(&srv, &self, cfg.bind_addr, cfg.port, -1, tls_context.get(),
                                   true);
            if (ok) multi_bind_retry_lane(srv, tid);
            if (ok)
                self.bind_io_role_hooks(
                    &ios[tid],
                    [](void* p) { return static_cast<IoLoop*>(p)->prepare_activation(); },
                    [](void* p) { static_cast<IoLoop*>(p)->cancel_prepared_activation(); });
            if (ok)
                self.bind_client_registration_hooks(
                    [](void* p, Client* client) {
                        return static_cast<IoLoop*>(p)->prepare_client_registration(client);
                    },
                    [](void* p, Client* client) {
                        static_cast<IoLoop*>(p)->cancel_client_registration(client);
                    });
            if (ok)
                self.bind_client_capacity_hook([](void* p, uint32_t incoming) {
                    return static_cast<IoLoop*>(p)->prepare_client_transfer_capacity(incoming);
                });
            {
                std::lock_guard<std::mutex> lock(load_mu);
                if (!ok) {
                    load_ok = false;
                    if (load_error.empty())
                        load_error =
                            local_error.empty() ? "executor initialization failed" : local_error;
                }
                loaders_done++;
            }
            load_cv.notify_one();
            if (!ok) return;
            for (;;) {
                if (self.stop_flag().load(std::memory_order_relaxed)) break;
                const Role role = self.role();
                if (role == Role::Ex) {
                    exs[tid].activate();
                    self.publish_ready_role(Role::Ex);
                    exs[tid].run();
                    self.publish_ready_role(Role::Idle);
                } else if (role == Role::Ifid) {
                    if (!ios[tid].activate()) {
                        activation_failed();
                        break;
                    }
                    self.publish_ready_role(Role::Ifid);
                    ios[tid].run();
                    self.publish_ready_role(Role::Idle);
                    if (!self.stop_flag().load(std::memory_order_relaxed)) ios[tid].deactivate();
                } else {
                    srv.databases().quiescent(srv, tid);
                    std::this_thread::yield();
                }
            }
        });

    // Phase 7: wait for every owner to finish decoding its recovery sections.
    // Main reads the recovery bytes; owners deserialize their own shards.
    // No TCP listener exists until every owner reports success under load_mu.
    {
        std::unique_lock<std::mutex> lock(load_mu);
        load_cv.wait(lock, [&] {
            return loaders_done == static_cast<uint32_t>(srv.placement().ex_threads().size());
        });
    }
    if (!load_ok) {
        for (uint32_t i = 0; i < nthreads; i++) srv.thread(i).stop_flag().store(true);
        srv.databases().join_workers(srv, pool);
        if (srv.shutting_down().load(std::memory_order_relaxed)) {
            srv.set_loading(false);
            report_graceful_shutdown();
            return 0;
        }
        std::fprintf(stderr, "persistence load failed: %s\n", load_error.c_str());
        return 1;
    }
    srv.set_loading(false);
    if (srv.shutting_down().load(std::memory_order_relaxed)) {
        for (uint32_t i = 0; i < nthreads; i++)
            srv.thread(i).stop_flag().store(true, std::memory_order_relaxed);
        srv.databases().join_workers(srv, pool);
        report_graceful_shutdown();
        return 0;
    }

    // Phase 8: probe TCP/TLS and bind the Unix pathname after successful recovery.
    // Each IO thread subsequently opens its own SO_REUSEPORT listener.
    if (!probe_boot_listener(cfg, cfg.port, false, make_exclusive_boot_listener)) {
        std::perror("bind");
        for (uint32_t i = 0; i < nthreads; i++) srv.thread(i).stop_flag().store(true);
        srv.databases().join_workers(srv, pool);
        return 1;
    }
    if (!probe_boot_listener(cfg, cfg.tls_port, true, make_exclusive_boot_listener)) {
        std::perror("bind tls-port");
        for (uint32_t i = 0; i < nthreads; i++) srv.thread(i).stop_flag().store(true);
        srv.databases().join_workers(srv, pool);
        return 1;
    }
    std::string unix_error;
    if (!unix_listener.open(cfg.tcp_backlog, unix_error, cfg.unixsocketperm)) {
        std::fprintf(stderr, "%s\n", unix_error.c_str());
        for (uint32_t i = 0; i < nthreads; i++) srv.thread(i).stop_flag().store(true);
        srv.databases().join_workers(srv, pool);
        return 1;
    }

    // Phase 9: launch IO workers, transfer the Unix fd and synchronize activation.
    const uint32_t unix_owner = srv.unix_owner_tid();
    uint32_t io_boot_slot = 0;
    for (uint32_t tid : srv.placement().ifid_threads())
        // Runs on physical worker tid with one boot slot. Owns its DatabaseMap,
        // IoLoop-issuer, snapshot and AOF worker guards across role changes, borrowing
        // its loop and any transferred listener until join. The boot mutex publishes
        // setup/readiness; failure records the slot and stops all workers.
        pool.emplace_back([&, tid, slot = io_boot_slot++] {
            DatabaseMap::WorkerLifetime database_worker(srv.databases(), tid);
            IoLoop::ShutdownOnIssuer shutdown_io{ios[tid]};
            SnapshotManager::WorkerLifetime snapshot_worker(srv.snapshot(), srv.thread(tid));
            AofManager::WorkerLifetime persistence_worker(srv.aof(), tid);
            pin_for(tid);
            ThreadCtx& self = srv.thread(tid);
            self.latch_placement(srv.topo());
            bind_thread_arena();
            auto boot_failed = [&](const char* what) {
                std::fprintf(stderr, "%s failed on t%u\n", what, tid);
                io_boot.give_up(slot, what);
                activation_failed();
            };
            if (!self.init_task_inbox_local(srv.placement().ifid_threads(),
                                            srv.placement().ex_threads())) {
                boot_failed("task inbox initialization");
                return;
            }
            // Provision dormant EX first; active IO then republishes its own ring as the current
            // role endpoint. No runtime conversion can fail later for lack of a ring. A failure
            // here must not let the thread vanish silently: the join below waits for it, and the
            // other threads would keep serving with one reuseport listener missing.
            if (!exs[tid].init(&srv, &self, true)) {
                boot_failed("executor loop provisioning");
                return;
            }
            // Dormant, exactly like the executor pool above: the SO_REUSEPORT listeners and the
            // AOF writer binding are opened by activate() in the role loop below instead of here,
            // which is what leaves the loop cold enough to accept the transferred unix fd.
            if (!ios[tid].init(&srv, &self, cfg.bind_addr, cfg.port, -1, tls_context.get(), true)) {
                boot_failed("io loop provisioning");
                return;
            }
            if (tid == unix_owner && unix_listener.fd() >= 0) {
                if (!ios[tid].attach_listener(unix_listener.fd())) {
                    boot_failed("unix listener attach");
                    return;
                }
                (void)unix_listener.release_fd();
            }
            multi_bind_retry_lane(srv, tid);
            self.bind_io_role_hooks(
                &ios[tid], [](void* p) { return static_cast<IoLoop*>(p)->prepare_activation(); },
                [](void* p) { static_cast<IoLoop*>(p)->cancel_prepared_activation(); });
            self.bind_client_registration_hooks(
                [](void* p, Client* client) {
                    return static_cast<IoLoop*>(p)->prepare_client_registration(client);
                },
                [](void* p, Client* client) {
                    static_cast<IoLoop*>(p)->cancel_client_registration(client);
                });
            self.bind_client_capacity_hook([](void* p, uint32_t incoming) {
                return static_cast<IoLoop*>(p)->prepare_client_transfer_capacity(incoming);
            });
            if (!io_boot.arrive_loaded(slot, true, {}) ||
                !io_boot.wait_until_ready(slot, self.stop_flag()))
                return;
            if (!ios[tid].activate()) {
                boot_failed("io listener activation");
                return;
            }
            if (!io_boot.arrive_ready(slot) || !io_boot.wait_until_running(slot, self.stop_flag()))
                return;
            for (;;) {
                if (self.stop_flag().load(std::memory_order_relaxed)) break;
                const Role role = self.role();
                if (role == Role::Ifid) {
                    if (!ios[tid].activate()) {
                        activation_failed();
                        break;
                    }
                    self.publish_ready_role(Role::Ifid);
                    ios[tid].run();
                    self.publish_ready_role(Role::Idle);
                    if (!self.stop_flag().load(std::memory_order_relaxed)) ios[tid].deactivate();
                } else if (role == Role::Ex) {
                    exs[tid].activate();
                    self.publish_ready_role(Role::Ex);
                    exs[tid].run();
                    self.publish_ready_role(Role::Idle);
                } else {
                    srv.databases().quiescent(srv, tid);
                    std::this_thread::yield();
                }
            }
        });

    // Phase 10: publish readiness only after all IO workers activate, then monitor.
    if (!io_boot.wait_loaded(srv.shutting_down()) || !io_boot.advance_ready(srv.shutting_down()) ||
        !io_boot.wait_ready(srv.shutting_down()) || !io_boot.advance_running(srv.shutting_down())) {
        for (uint32_t i = 0; i < nthreads; i++)
            srv.thread(i).stop_flag().store(true, std::memory_order_relaxed);
        io_boot.stop();
        srv.databases().join_workers(srv, pool);
        const std::string error = io_boot.error();
        if (!error.empty()) std::fprintf(stderr, "io boot failed: %s\n", error.c_str());
        const bool interrupted = srv.shutting_down().load(std::memory_order_relaxed);
        if (interrupted) report_graceful_shutdown();
        return interrupted && !io_boot_failed.load(std::memory_order_relaxed) ? 0 : 1;
    }
    print_ready_listeners(cfg, unix_listener.bound());
    cfgfix_process_ready();

    // Main runs both controllers while the workers serve requests.
    srv.monitor_controllers();

    // Phase 11: join every worker and capture the report before loop destruction.
    srv.databases().join_workers(srv, pool);
    report_graceful_shutdown();
    return io_boot_failed.load(std::memory_order_relaxed) ? 1 : 0;
#else
    __builtin_unreachable();
#endif
}

// The default entry's validation relocation is wrapped by strict_boot_link.py.
// Export the resolved-field offsets and parser status constants without pulling
// Config (and its inline global initializers) into the cold helper. This leaves
// the original default translation unit's code and inline budget unchanged.
#if TOMO_SINGLE_DATABASE && !TOMO_STRICT_BUILD
extern "C" {
// Keep the boot descriptor out of the existing anonymous constant pool.
extern const uint32_t tomokv_strict_boot_fields[] [[gnu::section(".strictboot")]] = {
    offsetof(Config, strict_order), offsetof(Config, atomic), kConfigParsed, kConfigError};
}
#endif
