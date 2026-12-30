// Process boot, signal publication and final shutdown.
// Main owns configuration storage, Server, listeners and guards through worker
// join. Recovery restores hash material before routing; listeners accept only
// after their owners load. Guards disarm signals before Server destruction.
//
// Fused startup lives in genthread.cc; separating
// their instantiations keeps this translation unit's optimization independent.
#include "core/descriptor_table.h"
#include "core/boot_support.h"
#include "core/hw_facts.h"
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

#define TOMO_B5_SOCKET
#define TOMO_B5_C1_IOV send_limits().vectors
#include "net/zc_calibrate.h"
#undef TOMO_B5_C1_IOV
#undef TOMO_B5_SOCKET
#include "core/server.h"
#include "base/alloc.h"
#include "core/io_loop.h"
#include "core/ex_loop.h"
#include "core/worker_budget.h"
#include "core/genthread.h"
#include "persist/boot_recovery.h"
#include "core/fused_boot_gate.h"
#include "core/signal_doorbell.h"
#include "core/shutdown_report.h"
#include "cmd/command.h"
#include "cmd/acl.h"
#include "net/unix_listener.h"
#include "persist/aof.h"

// One discovery implementation across both order engines and DB variants.
namespace tomokv_hw {
bool detect();
void read_ring(io_uring*, int cpu, bool deferred, int error);
void record_workers(unsigned count);
}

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
#if !defined(TOMO_ACCOUNTING_ABORT) && !defined(__SANITIZE_ADDRESS__) && \
    !defined(__SANITIZE_THREAD__)
    // A wrong figure does not stop a server that people use (src/base/accounting.h).
    tomokv_accounting::fatal = false;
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

    if (aof_check_requested(argc, argv)) return aof_check_main(argc, argv);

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
        std::fprintf(stderr,
                     "tomokv-strict always uses strict order; use tomokv for --strict-order 0\n");
        return 1;
    }
    if (!cfg.atomic) {
        std::fprintf(stderr, "tomokv-strict requires --atomic 1\n");
        return 1;
    }
#endif
#if TOMO_SINGLE_DATABASE
    if (tomokv_multidb_boot(cfg.databases)) return tomokv_multidb_main(argc, argv);
#endif
#ifdef TOMO_TORNREG_OFF
    std::fprintf(stderr,
                 "torn-read protection compiled out: measurement control, not a product build\n");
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
    if (!command_registry_init(cfg.tls_port != 0, true, Server::read_local_enabled(cfg))) {
        std::fprintf(stderr, "command registry init failed\n");
        return 1;
    }

    if (!hw::detect()) {
        std::fprintf(stderr, "incompatible vector ISA, CPU affinity or memory alignment\n");
        return 1;
    }
    // Tests put a tree of their own in the place of /proc and /sys to change the free memory.
    output_limit::boot(hw::facts(), std::getenv("TOMO_TEST_MEMORY_ROOT"));
    output_limit::shortage.served = true;
    zeroed_here_boot(hw::facts().cache_bytes(2));
    // Phase 3: discover the authoritative generation before resolving auto shards.
    auto recovery = std::make_unique<BootRecovery>();
    std::string recovery_error;
    if (!recovery->discover(cfg, recovery_error)) {
        std::fprintf(stderr, "%s\n", recovery_error.c_str());
        return 1;
    }
    Server srv;
    zc::startup(cfg, tomokv_hw::facts());
    const auto& facts = hw::facts();
    // A worker for each CPU, no more than the quota gives time for and the memory feeds.
    ReadLocalFootprint local;
    if (Server::read_local_enabled(cfg))
        local = {ReadLocalDeferredQueue::initial_bytes() + sizeof(ReadLocalThreadState),
                 sizeof(ReadLocalStoreState), cfg.shards};
    const uint32_t fed = workers_fed(facts.memory_ceiling.value_or(UINT64_MAX), cfg.maxclients,
                                     facts.page_bytes, cfg.net_io != NetIoEngine::Epoll, local);
    if (!srv.prepare_boot(cfg, facts.placement,
                          std::min<double>(facts.cpu_quota.value_or(fed), fed))) {
        std::fprintf(stderr, "placement/geometry resolution failed\n");
        return 1;
    }
    // A pinned worker has its CPU for itself, or nearly. Where a quota or the memory leaves CPUs without a worker, the
    // machine is shared, and which of its CPUs are free only the kernel knows. Whoever chose here would choose what
    // every other server on the machine chooses: the first ones, all of them the same. So these workers float.
    if (!cfg.place && shares_cpus(facts.cpu_quota, fed, facts.usable.size()))
        cfg.pin_threads = false;
    std::fprintf(
        stderr,
        "placement: affinity=%zu eligible=%zu workers=%u pinned=%s quota=%s memory feeds=%u L3=%s\n",
        facts.affinity.size(), facts.usable.size(), srv.placement().total_threads(),
        cfg.pin_threads ? "yes" : "no",
        facts.cpu_quota ? std::to_string(*facts.cpu_quota).c_str() : "unlimited/unknown", fed,
        facts.locality_known() ? "known" : "unknown");
    for (const auto& node : facts.nodes) {
        unsigned count = 0;
        for (const auto& t : srv.placement().threads())
            count += std::binary_search(node.cpus.begin(), node.cpus.end(), t.cpu);
        if (count) std::fprintf(stderr, "placement: NUMA node %d workers=%u\n", node.id, count);
    }

    // A test hook: it makes ring creation fail, which switches the server to epoll. Like the other
    // hooks it needs --enable-debug-command, so that no stray environment variable can do that.
    if (cfg.enable_debug_command != DebugCommandMode::No) ring_read_test_hook();
    if (cfg.net_io != NetIoEngine::Epoll) {
        std::vector<int> ring_cpus;
        if (cfg.pin_threads)
            for (const auto& thread : srv.placement().threads()) ring_cpus.push_back(thread.cpu);
        unsigned failed_worker = 0;
        const char* failed_role = nullptr;
        if (!ring_reserve_boot(srv.placement().total_threads(), failed_worker, failed_role,
                               cfg.pin_threads ? ring_cpus.data() : nullptr, cfg.maxclients)) {
            if (!g_ring_boot_fallback) {
                std::fprintf(stderr, "ring reservation t%u cpu=%d %s: errno=%d (%s)\n",
                             failed_worker, srv.placement().cpu_of_thread(failed_worker),
                             failed_role, g_ring_boot_errno, std::strerror(g_ring_boot_errno));
                return 1;
            }
            cfg_process_sidecar(cfg).configured_uring_fallback = true;
            cfg.net_io = NetIoEngine::Epoll;
            g_ring_epoll_mode = true;
            std::fprintf(stderr,
                         "WARNING: io_uring worker %u %s ring failed: errno=%d (%s); "
                         "server is running on epoll (syscall persistence)\n",
                         failed_worker, failed_role, g_ring_boot_errno,
                         std::strerror(g_ring_boot_errno));
        } else if (g_ring_boot_reduced_rings) {
            std::fprintf(stderr, "WARNING: reduced capacity on %u io_uring rings\n",
                         g_ring_boot_reduced_rings);
        }
    }

    // Observe the kernel results before any worker can claim its reservation.
    hw::record_workers(srv.placement().total_threads());
    if (g_boot_rings.rings.empty()) hw::read_ring(nullptr, -1, false, g_ring_boot_errno);
    for (auto* slot : g_boot_rings.rings)
        hw::read_ring(&slot->ring, slot->cpu, slot->deferred, g_ring_boot_errno);

    // Phase 4: validate allocation assumptions and initialize storage and ACLs.
    std::signal(SIGPIPE, SIG_IGN);  // send() errors arrive as -EPIPE on the CQE instead
    std::signal(SIGHUP, SIG_IGN);   // a terminal that hangs up does not end the server, as in Redis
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
    const AofReplayPlan* active_aof_plan =
        recovery->increments.empty() ? nullptr : recovery->increments.back().get();
    try {
        if (!srv.init(cfg, active_aof_plan, &recovery->manifest)) {
            std::fprintf(stderr, "server init failed\n");
            return 1;
        }
    } catch (const std::bad_alloc&) {
        std::fprintf(stderr, "server init failed: out of memory allocating shard tables\n");
        return 1;
    }
    // While this is the only thread.
    (void)descriptor_table_reserve(srv.descriptors_for(srv.maxclients()));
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

    srv.topo().dump(stdout);
    const int result = run_fused_server_selected(srv, recovery, tls_context.get(), unix_listener,
                                                 final_shutdown_line);
    // Workers are joined: a log that failed or did not drain is not a clean stop.
    return result ? result : srv.aof().failed();

    __builtin_unreachable();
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
