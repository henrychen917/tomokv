// Process-wide ownership, routing, configuration publication and control-plane state.
// Included by main.cc, IO/executor loops and command implementations; no fixed inclusion
// point. Server owns worker/shard allocations and their shared coordination objects.
//
// Per-command statistics belong to single-writer Shard::Stats/LoopSignals: a per-command
// counter in shared state would write a shared cache line on the hot path. Shared
// atomic state also exists for admission, commit publication and client lifetime; its
// ordering is documented at the methods below. Router owns bucket routes; shard_owner_
// is its derived shard-level dispatch map.
//
// Shard moves require executing, deferred, group and pinned-read work to drain. The
// store's per-owner bindings move in the same quiesced critical section as ownership,
// and destination routes publish after that edge. An IO can still enqueue via an old
// route; tasks and borrow releases recheck ownership and forward before store access.
#pragma once
#include "../base/test_point.h"
#include "../cmd/debug_sleep.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <ctime>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include "cfgfix.h"
#include "../net/zc_calibrate.h"
#include "client_budget.h"
#include "strict_order.h"
#if TOMO_STRICT_BUILD
#include "order_watermark.h"
#endif
#include "reorder_learn.h"
#include "idle_policy.h"
#include "main_wait.h"
#include "step_wait.h"
#include "memory_left.h"
#include "exec1s.h"
#include <new>
#include <sys/resource.h>
#include <unordered_map>
#include <vector>
#include "shard.h"
#include "thread.h"
#include "reorder_held.h"
#include "time_share.h"
#include "handoff.h"
#include "signalacct.h"
#include "weighted_lb.h"
#include "placement.h"
#include "config.h"  // struct Config: every runtime knob, one home
#include "live_config.h"
#include "atomic_admission.h"
#include "orthog.h"
#include "../base/topology.h"
#include "../net/conn.h"  // kRobWindow: one source of truth for the window size
#include "../net/wb.h"
#include "../cmd/command.h"
#include "../cmd/set_prebuild.h"
#include "../cmd/multi.h"
#include "../cmd/multidb.h"
#include "../snapshot/snapshot.h"
#include "climon_mask.h"
#include "../persist/aof.h"

#ifdef TOMO_RL_CACHE_DEBUG
#include <cstdio>
#endif

#include "shard_read_floors.h"

namespace tomo {
struct ScatterMemory;
bool xshard_wb_queued(const Op&, uint64_t owners_lo, uint64_t owners_hi);
struct alignas(64) WbByteRow {
    std::atomic<uint64_t> reasons[static_cast<unsigned>(wb_rule::Reason::Count)]{};
};
// Single physical worker writes each row; DEBUG readers use relaxed snapshots.
struct alignas(64) RlDrainCounters {
    std::atomic<uint64_t> turns{0}, carry{0}, carry_max{0}, pressure_episodes{0};
    std::atomic<uint64_t> boundaries{0}, boundary_entries{0}, boundary_max{0};
    std::atomic<uint64_t> parser_drains{0}, parser_entries{0};
    std::atomic<uint64_t> key_admits{0}, key_kept{0}, key_drain_admits{0};

    // Each row has one physical worker writer. Keep counter traffic on the cold edges.
    [[gnu::cold, gnu::noinline]] void note_key_admit() {
        key_admits.store(key_admits.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    [[gnu::cold, gnu::noinline]] void note_key_kept(uint32_t n) {
        key_kept.store(key_kept.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
    }
    [[gnu::cold, gnu::noinline]] void note_key_drain_admit() {
        key_drain_admits.store(key_drain_admits.load(std::memory_order_relaxed) + 1,
                               std::memory_order_relaxed);
    }
};
static_assert(sizeof(RlDrainCounters) == 128);

enum class BoundaryStage : uint8_t {
    Idle = 0,
    DatabaseIoDrain,
    DatabaseExDrain,
    DatabaseRun,
    // Only with blocked clients: their registrations follow the new map (cmd/blocking.h).
    DatabaseMove,
    DatabasePlace,
    DatabaseServe,
};

enum class LbStage : uint8_t {
    Idle = 0,
    ExDrain,
    ClientDrain,
    ClientMoving,
    IoDrain,
    PlanReady,  // a move is being written down; dispatch remains open
    Handoff,    // one shard between two running workers; core/handoff.h holds the state
};

// Value-only move plan: physical shard id plus source/destination worker ids.
// The controller owns the plan until its stage publication transfers it to the coordinator.
struct LbShardMove {
    uint32_t sid = UINT32_MAX;
    uint32_t source = UINT32_MAX;
    uint32_t destination = UINT32_MAX;
    double weight = 0;
    uint64_t bytes = 0;
};

// Value-only client move record, published by the controller. Readers hold LbClientRead
// while using the record; ids do not themselves keep a Client allocation alive.
struct LbClientMove {
    uint64_t id = 0;
    uint32_t source = UINT32_MAX;
    uint32_t destination = UINT32_MAX;
    double weight = 0;
};

struct ScriptTimeState {
    // One reader cell and one failure counter per worker. The last slot is the cold
    // registration/serverless context. No command-path process-wide counter.
    static constexpr unsigned slots = kMaxThreads + 1;
    std::atomic<int64_t> limits[slots]{};
    // 16-ns aligned monotonic start | live(1), written(2), kill(4), function body(8)
    std::atomic<uint64_t> active[slots]{};
    std::atomic<uint64_t> busy_passes[slots]{};
    std::atomic<uint64_t> busy_replies[slots]{};
    std::atomic<uint64_t> kills[slots]{};
    std::atomic<uint64_t> refused[slots]{};
    std::atomic<uint64_t> shutdown_unwinds[slots]{};
    // FUNCTION STATS running_script: the command of a long FCALL/FCALL_RO, copied by its owner
    // at its first count hook. Cold on both sides; `start` ties the copy to the activation word.
    struct RunningCommand {
        std::mutex mu;
        uint64_t start = 0;
        std::vector<std::string> argv;
    };
    RunningCommand running[slots];
    // Activations past busy-reply-threshold, process-wide. Low 32 bits count EVAL
    // bodies, high 32 bits function bodies. Written only when an activation crosses the threshold
    // and when that activation ends; every IO parse pass reads it (zero while no script is busy).
    alignas(64) std::atomic<uint64_t> busy_global{0};
    char busy_global_pad[56] = {};
};

// SCRIPT KILL kills EVAL bodies, FUNCTION KILL function bodies (Redis scriptKill's is_eval);
// Any is the kind-blind form kept for serverless fixtures.
enum class ScriptKillKind : uint8_t { Any, Eval, Function };

#include "local_access.inc"

// Optional epoch state owned by Server only while read-local is boot-enabled. Workers
// use seq_cst loads/increments to order retirement stamps and rotation publications.
// The state is never resized after boot; allocation failure makes init return false.
struct ReadLocalServerState {
    std::atomic<LocalAccessLog*> logs[kMaxThreads]{};
    std::atomic<bool> started{false};
    ~ReadLocalServerState() {
        for (auto& log : logs) delete log.load(std::memory_order_relaxed);
    }
    // Owners write it when they retire, readers look at it when they open a window.
    alignas(64) std::atomic<uint64_t> epoch{1};
    // Per reader, the owners that wait for it to leave. It looks when it closes a window, so
    // each reader's words share a line with nobody else's.
    struct alignas(64) Waiters {
        std::atomic<uint64_t> owner[NotifyMask::kWords]{};
    } waiters[kMaxThreads];
    // What an owner sleeps on when it has to wait in the middle of a command.
    std::atomic<uint32_t> bells[kMaxThreads]{};
};

// Slots are indexed by the thread id the caller passes, normally its own. Updates use
// fetch_add RMWs, so correctness does not require a single writer per slot. A group can
// open and close on different workers. Snapshot/placement drains scan all closes before opens.
// Release counter updates plus the group's published open flag and acquire scan prevent
// a false zero from observing a close without its matching open. Cache-line spacing
// is fixed; the slots own no allocation or blocking operation.
struct alignas(64) AtomicApplySlot {
    std::atomic<uint64_t> opened{0};
    std::atomic<uint64_t> closed{0};
};
static_assert(sizeof(AtomicApplySlot) == 64);
static_assert(alignof(AtomicApplySlot) == 64);

struct BlockingKey;
void blocking_notes_left(BlockingKey* notes) __attribute__((weak));  // blocking.inc
struct ListenerState;
bool listener_reserve(/* TOMO_TOOL_BIND Server */ Server&, std::string&);

// The worker whose thread calls this, or null (cmd/blocking.inc).
const ThreadCtx* blocking_bound_executor();

// Owns shards, physical worker contexts and shared managers for one server lifetime.
// Boot prepares topology and initializes storage before workers use it. Afterwards,
// private owner state is accessed only by its physical worker or a quiesced transfer
// coordinator; shared fields use their stated atomics/mutexes. CONFIG writers serialize
// mailbox publication, and shape_transition_mu_ serializes control admission/commit.
// Acquire routes identify a current or preceding owner; executors forward stale work.
// Workers/managers must stop before owned storage is destroyed. Initializers/planners
// return false for checked failures, some allocations throw, and broken ownership
// invariants abort. Channel callers retry, spin or reserve capacity first; an impossible
// client-transfer push failure aborts. post_pubsub_event always queues its event and its
// bool only assigns the wake marker, so false must not cause a duplicate post (see ThreadCtx).
class Server {
    friend struct FusedDrainTest;
    friend class IoLoop;
    friend struct ListenerState;
    friend bool listener_reserve(Server&, std::string&);
    friend bool cfgfix_rebind(Server&, uint32_t, uint16_t, const std::string&, std::string&, int,
                              std::optional<AppendFsyncPolicy>, bool cut);
    friend struct CoreConcurrencyTest;
    friend struct AtomicSurvivorsTest;
    friend struct LbPlannerTest;

public:
    // Done releases the ROB slot while executor code may still be notifying the Client's
    // IO, so ROB quiescence alone does not end Client use. This physical-worker RAII scope
    // borrows its Server epoch. An odd release-published
    // epoch permits Client pointer use; the matching even epoch ends that scope. Nested
    // scopes preserve the outer scope, and acquire readers fence close/client migration.
    // Server must outlive the guard; one physical worker writes each cache-line slot.
    // No allocation or waiting occurs here: reclamation callers wait for even/progressed
    // epochs. A parked guard must hold no Client pointer until resume opens a fresh scope.
    class ClientWorkScope {
    public:
        [[gnu::always_inline]] ClientWorkScope(Server& server, uint32_t tid)
            : epoch_(server.client_work_[tid].epoch) {
            const uint64_t before = epoch_.load(std::memory_order_relaxed);
            outer_ = !(before & 1);
            if (outer_) {
                end_ = before + 2;
                epoch_.store(before + 1, std::memory_order_release);
            }
        }
        [[gnu::always_inline]] ~ClientWorkScope() {
            if (outer_) epoch_.store(end_, std::memory_order_release);
        }
        // A parked thread holds no Client pointer. A loop whose outermost scope spans its
        // blocking wait ends the scope for the wait (even epoch) and opens a fresh one after
        // (new odd epoch), so close and client-LB fences never wait for a park to time out.
        void park() {
            if (outer_) epoch_.store(end_, std::memory_order_release);
        }
        void resume() {
            if (!outer_) return;
            epoch_.store(end_ + 1, std::memory_order_release);
            end_ += 2;
        }
        ClientWorkScope(const ClientWorkScope&) = delete;
        ClientWorkScope& operator=(const ClientWorkScope&) = delete;

    private:
        std::atomic<uint64_t>& epoch_;
        uint64_t end_ = 0;
        bool outer_ = false;
    };
    uint64_t client_work_epoch(uint32_t tid) const {
        return client_work_[tid].epoch.load(std::memory_order_acquire);
    }
    // One IO writer per slot; INFO aggregates without a process-wide hot counter.
    void note_close_fence_wait(uint32_t tid) {
        auto& slot = client_work_[tid];
        slot.close_waits.store(slot.close_waits.load(std::memory_order_relaxed) + 1,
                               std::memory_order_relaxed);
    }
    void note_close_fence_elapsed(uint32_t tid, uint64_t us) {
        auto& value = client_work_[tid].close_wait_max_us;
        if (us > value.load(std::memory_order_relaxed)) value.store(us, std::memory_order_relaxed);
    }
    uint64_t close_fence_waits() const {
        uint64_t total = 0;
        for (uint32_t tid = 0; tid < nthreads(); ++tid)
            total += client_work_[tid].close_waits.load(std::memory_order_relaxed);
        return total;
    }
    uint64_t close_fence_wait_max_us() const {
        uint64_t longest = 0;
        for (uint32_t tid = 0; tid < nthreads(); ++tid)
            longest = std::max(longest,
                               client_work_[tid].close_wait_max_us.load(std::memory_order_relaxed));
        return longest;
    }
    // Wrap each physical IO/owner pass, including idle callbacks, in a map-reader region.
    // Borrow Server/worker state; safe_point services pending database reclamation before
    // entering ClientWorkScope. park releases the pointer scope across a blocking wait,
    // and resume reopens it. The single-database production variant performs no work.
    // The wrapper adds no allocation or independent failure/back-pressure handling;
    // Server lifetime and ClientWorkScope's no-pointer-while-parked rule still apply.
    class DatabaseWorkScope {
    public:
#if TOMO_SINGLE_DATABASE && !defined(TOMO_MDBQSBR_DB0_NEGATIVE)
        DatabaseWorkScope(Server&, uint32_t) {}
        void park() {}
        void resume() {}
#else
#ifdef TOMO_MDBQSBR_TEST
        DatabaseWorkScope(Server& server, uint32_t tid) {
            safe_point(server, tid);
            if (DatabaseMapTestHooks::fault != DatabaseMapTestHooks::OmitIo)
                work_.emplace(server, tid);
        }
        void park() {
            if (work_) work_->park();
        }
        void resume() {
            if (work_) work_->resume();
        }
#else
        DatabaseWorkScope(Server& server, uint32_t tid) : work_(safe_point(server, tid), tid) {}
        // The whole pass is a map-reader region, but the blocking wait reads no map and holds
        // no Client: publish it as outside the client-work scope (ClientWorkScope::park).
        void park() { work_.park(); }
        void resume() { work_.resume(); }
#endif
    private:
        static Server& safe_point(Server& server, uint32_t tid) {
            if (__builtin_expect(server.databases_.reclamation_pending(), false))
                server.databases_.quiescent(server, tid);
            return server;
        }
#ifdef TOMO_MDBQSBR_TEST
        std::optional<ClientWorkScope> work_;
#else
        ClientWorkScope work_;
#endif
#endif
    };
    static constexpr uint64_t kAtomicEnabledBit = uint64_t{1} << 63;

    Server() = default;
    // The hash-view ceiling is split among the shards: it bounds an optional cache per shard.
    // `maxmemory` is not split: it is one budget from which stores hold leases (memory_budget()).
    static constexpr uint64_t memory_share(uint64_t total, uint32_t count, uint32_t id) {
        return total / count + (id < total % count);
    }
    uint64_t view_share(uint32_t id) const { return memory_share(view_ceiling_, nshards(), id); }
    MemoryBudget& memory_budget() { return memory_budget_; }
    // The budget needs a turn of every owner: to give back headroom, or to evict. The count comes first,
    // then the look at who sleeps. Returns 1 if `from` had answered all asks before this one.
    uint64_t ask_for_memory(uint32_t from, uint64_t seen) {
        const uint64_t before = memory_asks_.fetch_add(1, std::memory_order_seq_cst);
        for (uint32_t tid = 0; tid < nthreads(); ++tid)
            if (tid != from) interrupt_parked(tid);
        return before == seen;
    }
    uint64_t memory_asks() const { return memory_asks_.load(std::memory_order_seq_cst); }
    const MemoryBudget& memory_budget() const { return memory_budget_; }
    uint64_t view_ceiling() const { return view_ceiling_; }
    uint64_t physical_memory() const { return physical_memory_; }
    static uint64_t detect_physical_memory();
    static uint64_t detect_cpu_cache(uint32_t workers);
    struct PressureTotals {
        uint64_t ceiling = 0, headroom = 0, debt = 0;
        uint64_t directory = 0, physical = 0, live = 0, reserved = 0, shed = 0, refused = 0;
        uint64_t limit = 0;
        uint64_t cached = 0, retained = 0, objects = 0, keys = 0;
        uint64_t extra() const { return physical + cached + retained; }
    };
    PressureTotals pressure_totals() const;
    // What all stores use and what of it the policy may evict, from the figures they published
    // (memory_look in store/memory_budget.h). `self`: the worker that asks.
    MemoryLook memory_look(uint32_t self, bool trusting) const;
    DatabaseMap& databases() { return databases_; }
    const DatabaseMap& databases() const { return databases_; }
    bool database_boundary_begin(Client& client, uint32_t owner, uint64_t op_id);
    void database_boundary_end(Client& client, uint64_t op_id);
    bool database_boundary_active() const {
        const auto stage = boundary_stage();
        return stage >= BoundaryStage::DatabaseIoDrain && stage <= BoundaryStage::DatabaseServe;
    }
    // A boundary serves no parked waiter before its last step, which looks at all of them. An owner
    // that has to pass one by keeps its shard marked, because an abandoned boundary has no last
    // step. One load, so that an owner cannot see the end of a boundary as part of it.
    // DEBUG RELOAD and LOADAOF are such boundaries with one database, too.
    bool database_waiters_held() const {
        const auto stage = boundary_stage();
        return stage >= BoundaryStage::DatabaseIoDrain && stage < BoundaryStage::DatabaseServe;
    }
    // DEBUG RELOAD/LOADAOF inside its own boundary, asked on the IO that opened it: every other
    // connection is paused, every owner has drained and no shard can move. Its SAVE runs here.
    bool reload_boundary(uint32_t io) const {
        return boundary_stage() == BoundaryStage::DatabaseRun && loading() &&
               databases_.boundary_owner.load() == io;
    }
    friend struct NetcmdRegression;
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Boot-thread preparation before recovery or worker startup. Owns topology/placement
    // construction, resolves cfg.shards, and reserves runtime role capacity. Requires an
    // unstarted Server and exclusive cfg access; no worker publication occurs.
    // False reports discovery/placement failures and can leave partial boot state;
    // allocation exceptions from dependencies are not caught here.
    bool prepare_boot(Config& cfg, const hw::CpuMap& cpus = {hw::affinity(), {}, {}},
                      double quota = 0) {
        const char* domains = std::getenv("TOMOKV_L3_DOMAINS");
        if (domains && *domains) {
            if (!topo_.declare(domains, cpus)) {
                std::fprintf(stderr, "fatal: TOMOKV_L3_DOMAINS '%s' invalid\n", domains);
                return false;
            }
        } else if (!topo_.discover(cpus)) {
            std::fprintf(stderr, "fatal: could not discover any allowed cpu\n");
            return false;
        }
        if (!placement_.build_fused(topo_, cfg.place, quota)) return false;
        if (placement_.ifid_threads().empty() || placement_.ex_threads().empty()) {
            std::fprintf(stderr, "placement needs at least one ifid and one ex thread\n");
            return false;
        }
        if (cfg.shards == Config::kShardsAuto)
            cfg.shards = cfg_default_shards(static_cast<uint32_t>(placement_.ex_threads().size()));
        return true;
    }

    // Initialize owned shards, workers, optional state and persistence bindings on the
    // boot thread after prepare_boot, before any worker runs. cfg string storage and
    // aof_replay must remain valid for their consumers. Boot stores initialize shared
    // state; worker startup, not this call alone, makes the complete graph usable.
    // Returns false for validation or checked allocation failures, with partial state
    // retained in Server. Some make_unique/vector/manager allocations can throw; there
    // is no general rollback or retry contract. Do not start workers after failure.
    bool init(const Config& cfg, const AofReplayPlan* aof_replay = nullptr,
              const AofManifestData* discovered = nullptr) {
        // Phase 1: validate prepared geometry and seed live configuration/admission state.
        if (placement_.total_threads() == 0) {
            std::fprintf(stderr, "server init requires prepare_boot before persistence recovery\n");
            return false;
        }
        cfg_ = cfg;
        physical_memory_ = detect_physical_memory();
        view_ceiling_ =
            cfg.maxmemory ? std::min(physical_memory_, cfg.maxmemory) : physical_memory_;
        init_scatter_memory();
        if (cfg.strict_order)
            strict_order_counters_ =
                std::make_unique<StrictOrderCounters[]>(placement_.total_threads());
        {
            wblat_threads_ = std::make_unique<wblat::Thread[]>(kMaxThreads);
            for (unsigned i = 0; i < kMaxThreads; ++i) {
                wblat_threads_[i].threads = wblat_threads_.get();
                wblat_threads_[i].nthreads = placement_.total_threads();
                wblat_threads_[i].scatter_queued = xshard_wb_queued;
            }
        }
        script_time_state_ = std::make_unique<ScriptTimeState>();
        set_script_time_limit(std::strtoll(
            cfg_process_value(cfg, cfg_process_find(Slice("busy-reply-threshold"))), nullptr, 10));
        shutdown_timeout_seconds_.store(cfg_shutdown_timeout(cfg), std::memory_order_relaxed);
        cfg_.reorder = reorder_available() ? cfg_.reorder : 0;
        if (cfg.shards == 0 || cfg.shards > kMaxShards) {
            std::fprintf(stderr, "shards must be between 1 and 256\n");
            return false;
        }
        if (cfg.maxmemory_samples == 0 || cfg.maxmemory_samples > 64) {
            std::fprintf(stderr, "maxmemory-samples must be between 1 and 64\n");
            return false;
        }
        // Atomic diagnostics are enabled only with DEBUG. Their process-cold registry
        // is initialized before workers and does not add fields to shard/MVCC objects.
        atomic_tripwire_configure(cfg.enable_debug_command != DebugCommandMode::No);
        live_maxmemory_.store(cfg.maxmemory, std::memory_order_relaxed);
        memory_budget_.limit.store(cfg.maxmemory, std::memory_order_relaxed);
        memory_budget_.holders = cfg.shards;
        client_budget.configure(cfg.maxmemory,
                                client_budget_setting(cfg_process_value(
                                    cfg, cfg_process_find(Slice("maxmemory-clients")))));
        live_maxmemory_policy_.store(static_cast<uint8_t>(cfg.maxmemory_policy),
                                     std::memory_order_relaxed);
        live_maxmemory_samples_.store(cfg.maxmemory_samples, std::memory_order_relaxed);
        live_maxclients_.store(cfg.maxclients, std::memory_order_relaxed);
        live_timeout_.store(cfg.timeout, std::memory_order_relaxed);
        client_hz_.configured.store(cfg.hz, std::memory_order_relaxed);
        client_hz_.dynamic.store(cfg.dynamic_hz != 0, std::memory_order_relaxed);
        live_tcp_keepalive_.store(cfg.tcp_keepalive, std::memory_order_relaxed);
        store_client_output_buffer_limits(cfg.client_output_buffer_limits);
        refresh_client_output_limits();
        security_flags_.store(!cfg_requirepass(cfg).empty() ? kSecurityAuth : 0,
                              std::memory_order_relaxed);
        protected_mode_.store(cfg.protected_mode != 0, std::memory_order_relaxed);
        live_notify_events_.store(cfg.notify_events, std::memory_order_relaxed);
        live_slowlog_us_.store(cfg.slowlog_log_slower_than, std::memory_order_relaxed);
        live_latency_ms_.store(cfg.latency_monitor_threshold, std::memory_order_relaxed);
        live_latency_tracking_.store(cfg.latency_tracking, std::memory_order_relaxed);
        live_save_armed_.store(!cfg.save.empty(), std::memory_order_relaxed);
        live_proto_max_bulk_len_.store(cfg.proto_max_bulk_len, std::memory_order_relaxed);
        live_client_query_buffer_limit_.store(cfg.client_query_buffer_limit,
                                              std::memory_order_relaxed);
        save_clauses_ = cfg.save;
        atomic_activity_.store(cfg.atomic ? kAtomicEnabledBit : 0, std::memory_order_relaxed);
        live_config_version_.store(2, std::memory_order_release);  // even versions are stable
        unix_owner_tid_ =
            cfg.unixsocket && *cfg.unixsocket ? placement_.ifid_threads().front() : UINT32_MAX;
        if (!adjust_open_files_limit()) return false;
        check_tcp_backlog_settings();
        // Shard maps are resolved exactly once at boot; parsing never leaks onto a request path.
        if (!placement_.assign_shard_homes(cfg.shards, cfg.shard_home)) return false;

        // Before anything builds a string: what is loaded gets the layout of this boot.
        g_embed_max.bytes.store(cfg.embed_max, std::memory_order_relaxed);

        // Phase 2: allocate physical shards and their immutable bucket ranges.
        const uint32_t loan_min =
            cfg.zc_min < 0 ? zc::boot.effective : static_cast<uint32_t>(cfg.zc_min);
        shards_.resize(cfg.shards);
        for (uint32_t i = 0; i < cfg.shards; i++) {
            const uint32_t b0 = Router::uniform_begin(i, cfg.shards);
            const uint32_t b1 = Router::uniform_begin(i + 1, cfg.shards);
            shards_[i] = std::make_unique<Shard>();
            shards_[i]->init(this, static_cast<int32_t>(i), b0, b1, loan_min,
                             cfg.encodings.type_limits(), cfg.stream_limits);
            shards_[i]->bind_atomic_state(
                [](void* ctx) { return static_cast<Server*>(ctx)->atomic_commit(); }, this,
                &atomic_activity_, &script_intent_owners_);
        }
        router_.build_uniform(static_cast<int32_t>(cfg.shards));

        // Phase 3: allocate worker contexts, mailboxes and optional controller/read-local state.
        // Every worker can produce to every other after a role change. Task storage is
        // remasked at quiesced role changes; client/release/transfer arrays keep uniform
        // per-thread lanes, so conversion does not rewire the mesh.
        const uint32_t nthreads = placement_.total_threads();
        fused_drain_budgets_ = std::make_unique<FusedDrainBudget[]>(nthreads);
        if (lb_controller_enabled()) {
            try {
                for (uint32_t tid = 0; tid < nthreads; ++tid) {
                    // No connection is sampled: a connection's part of its worker's time is its exact command
                    // count times the worker's time per parsed command (pull.h).
                    fused_drain_budgets_[tid].account = std::make_unique<pull::Account>(cfg.shards);
                }
            } catch (const std::exception& e) {
                std::fprintf(stderr, "fatal: load account setup failed: %s\n", e.what());
                return false;
            }
        }
#if TOMO_STRICT_BUILD
        ord_configure(nthreads);
#endif
        {
            accept_inflight_.reset(new (std::nothrow) std::atomic<uint32_t>[nthreads] {});
            if (!accept_inflight_) {
                std::fprintf(stderr, "fatal: could not allocate accept reservations\n");
                return false;
            }
        }
        if constexpr (!kSingleDatabase) {
            if (!databases_.bind_workers(nthreads, this)) {
                std::fprintf(stderr, "fatal: could not allocate database grace participants\n");
                return false;
            }
        }
        threads_.resize(nthreads);
        // One consumer per physical worker, plus the serialized ownership-transfer coordinator.
        live_config_mailboxes_.reset(new (std::nothrow) LiveConfigMailbox[nthreads + 1]);
        if (!live_config_mailboxes_) {
            std::fprintf(stderr, "fatal: could not allocate live configuration mailboxes\n");
            return false;
        }
        live_config_committed_.clients.zc_min = loan_min;
        live_config_committed_ = capture_live_config(2);
        for (uint32_t i = 0; i <= nthreads; i++)
            live_config_mailboxes_[i].init(live_config_committed_);
        for (uint32_t i = 0; i < nthreads; i++) {
            threads_[i] = std::make_unique<ThreadCtx>();
            // sampler uses the policy supplied by boundary_fingerprint_window.
            threads_[i]->init(i, placement_.role_of(i), nthreads, 0, loan_min != 0);
            threads_[i]->init_command_counts(command_ordinal_extent());
        }
        if (read_local_enabled()) {
            read_local_state_.reset(new (std::nothrow) ReadLocalServerState);
            if (!read_local_state_) {
                std::fprintf(stderr, "fatal: could not allocate read-local server state\n");
                return false;
            }
            for (const auto& thread : threads_) {
                if (!thread->init_read_local_state()) {
                    std::fprintf(stderr, "fatal: could not allocate read-local thread state\n");
                    return false;
                }
            }
            // How much the views of small hashes may hold. A view saves a trip to the owner; what
            // it costs is a second copy in memory. As long as the views fit into the processor
            // caches, a reader finds them there and the trip is saved. Views beyond that would be
            // fetched from RAM, as the hash itself is, for twice the memory. So the shards share
            // out the size of the caches. A machine that names none has no such place: no views,
            // and hash reads go to the owner.
            const uint64_t cpu_cache = detect_cpu_cache(nthreads);
            for (const auto& shard : shards_) {
                if (!shard->store().prepare_read_local()) {
                    std::fprintf(stderr, "fatal: could not allocate read-local store state\n");
                    return false;
                }
                // The directory is optional. A missing one takes the ordinary
                // owner path. Decide before allocation and reader publication.
                const uint64_t share = view_share(shard->id());
                const auto used = shard->store().accounted_bytes();
                const auto directory = FlatStore::hash_view_directory_bytes(kHashViewFirstSlots);
                const uint64_t limit = memory_share(cpu_cache, nshards(), shard->id());
                if (used < share && directory <= share - used && directory < limit)
                    (void)shard->store().prepare_read_local_hash_views(kHashViewFirstSlots, share,
                                                                       limit);
            }
        }
        // The cost table serves FIFO and reorder alike. Held queues remain opt-in.
        reorder_learn_storage_ = std::make_unique<r7::ReorderLearn>(nthreads, cfg_.reorder != 0);
        if (wblat_threads_)
            for (unsigned i = 0; i < nthreads; ++i)
                wblat_threads_[i].hints = &reorder_learn_storage_->workers[i].hints;
        if (cfg_.reorder) {
#ifdef TOMO_R7_WITNESS
            if (cfg_.reorder) TOMO_R7_ALLOC();
#endif
            held_owners_.reset(new (std::nothrow) r7::HeldOwner[nthreads]);
            if (!held_owners_) return false;
            time_share_ = std::make_unique<TimeShare>(nthreads);
            mode_schedule_stats_.reset(new (std::nothrow) ModeScheduleStats[nthreads]);
            if (!mode_schedule_stats_) {
                std::fprintf(stderr, "fatal: could not allocate schedule witnesses\n");
                return false;
            }
        }
        if (lb_controller_enabled()) {
            lb_policy_ = std::make_unique<LbAutotune>();
            if (client_lb_signals_enabled()) lb_plan_ = std::make_unique<LbPlan>();
        }
        if (lb_controller_enabled()) {
            try {
                bind_core_kinds();
                lb_policy_->pulls = std::make_unique<pull::Controller>(
                    nthreads, cfg.shards, client_lb_signals_enabled(), key_lb_signals_enabled());
                for (unsigned id = 0; id < nthreads; ++id) {
                    auto* a = fused_drain_budgets_[id].load_account();
                    a->observe(this, id, pull_pass);
                }
            } catch (const std::bad_alloc&) {
                std::fprintf(stderr, "fatal: could not allocate shard watches\n");
                return false;
            }
        }
        for (uint32_t i = 0; i < nthreads; i++)
            atomic_read_floors_[i].store(UINT64_MAX, std::memory_order_relaxed);
#if TOMO_STRICT_BUILD
        for (uint32_t i = 0; i < kMaxThreads; i++) strict_floor_io_[i].slot = UINT64_MAX;  // POOL20
#endif
        for (uint32_t i = 0; i < nthreads; i++)
            atomic_snapshot_completions_[i].store(0, std::memory_order_relaxed);

        // Phase 4: bind initial owners/routes, then snapshot and AOF state.
        // Any worker can come to own every shard: a handoff never allocates.
        handoff_.reset(new (std::nothrow) shard_seal::Board);
        if (!handoff_) {
            std::fprintf(stderr, "fatal: could not allocate the shard handoff record\n");
            return false;
        }
        for (const auto& thread : threads_) thread->shards().reserve(cfg.shards);
        // Default locality is flat round-robin across executor ids, with no node range.
        for (uint32_t sid = 0; sid < cfg.shards; sid++) {
            const uint32_t tid = placement_.shard_home(sid);
            threads_[tid]->shards().push_back(shards_[sid].get());
            // Populate Router's authoritative bucket entries and its derived dispatch fast path.
            set_worker_of_shard(static_cast<int32_t>(sid), tid);
            // Seed residency from this exact thread's cpu domain, so note_execution compares at
            // thread resolution even when adjacent tids live in different L3 domains.
            shards_[sid]->note_migration(placement_.domain_of_thread(tid));
        }
        if (!init_dispatch()) return false;
        // A test on a large machine asks what a small one would do.
        if (cfg.enable_debug_command != DebugCommandMode::No)
            if (const char* room = std::getenv("TOMO_STORAGE_ROOM"))
                storage::pretend_room(std::strtoull(room, nullptr, 10));
        snapshot_.init(nthreads, cfg.shards, static_cast<uint32_t>(placement_.ex_threads().size()),
                       cfg.dir, cfg.dbfilename, persistence_engine(cfg));
        aof_.init(*this, cfg, nthreads, cfg.shards, placement_.ifid_threads().back(), aof_replay,
                  false, discovered);
        if (aof_.failed()) return false;
        for (uint32_t sid = 0; sid < cfg.shards; sid++) {
            const uint32_t sequence = aof_replay && aof_replay->next_sequence.size() == cfg.shards
                                          ? aof_replay->next_sequence[sid]
                                          : 0;
            shards_[sid]->store().bind_aof(cfg.appendonly ? &aof_ : nullptr,
                                           static_cast<int32_t>(sid), sequence);
        }
        return true;
    }

    void record_io_tenure(uint32_t tid, const IoTenureRecord& record) {
        io_accounting_history_.append(tid, record);
    }
    const std::vector<IoTenureRecord>& io_tenures(uint32_t tid) const {
        return io_accounting_history_.rows(tid);
    }
    const Config& cfg() const { return cfg_; }
    // Per-worker configuration cells: CONFIG writes, hooks only read their own cell.
    // A pass pins one immutable descriptor. A worker can pin at most one
    // version, so even with every worker stopped there is room for the
    // published descriptor and one further publication. A nested parser
    // shares the physical worker's pass. Parked work retains only values.
    struct DispatchControls {
        LiveConfigSnapshot live;
        uint64_t pause_end;
        int64_t script_limit;
        uint32_t armed;
        uint32_t zc_min;
        uint8_t security, pause_mode;
        bool atomic;
    };
    struct DispatchPublication {
        struct alignas(64) Reader {
            // 0 idle, 1 acquiring, otherwise the even generation held.
            std::atomic<uint64_t> generation{0};
            const DispatchControls* held = nullptr;  // physical IO only
        };
        Reader readers[kMaxThreads];
        DispatchControls slots[kMaxThreads + 2]{};
        std::atomic<const DispatchControls*> current{nullptr};

        // Serialized writer. The SC current swap and acquisition announcement
        // ensure a reader of a prior slot is either observed here or has left.
        // Only wait over the pointer load, never for the parser or a command.
        void publish(const DispatchControls& next, uint32_t workers) {
            const auto* live = current.load(std::memory_order_relaxed);
            uint64_t held[kMaxThreads];
            uint32_t count = 0;
            for (uint32_t i = 0; i < workers; ++i) {
                uint64_t v;
                do {
                    v = readers[i].generation.load(std::memory_order_seq_cst);
                } while (v == 1);
                if (v) held[count++] = v;
            }
            for (auto& slot : slots) {
                if (&slot == live ||
                    std::find(held, held + count, slot.live.version) != held + count)
                    continue;
                slot = next;
                current.store(&slot, std::memory_order_seq_cst);
                return;
            }
            std::abort();
        }
    };
    // Held over one visit, or over a whole walk of visits: taking hold is a locked store, which
    // waits for every store before it.
    class DispatchPass {
        DispatchPublication& publication_;
        DispatchPublication::Reader& reader_;
        bool outer_;
        // The announcement comes before the pointer is read, so either the writer sees it or this
        // reads the writer's pointer. The version may follow later: the writer waits while it is 1.
        void hold() {
            reader_.generation.store(1, std::memory_order_seq_cst);
            reader_.held = publication_.current.load(std::memory_order_seq_cst);
            reader_.generation.store(reader_.held->live.version, std::memory_order_release);
        }

    public:
        DispatchPass(Server& server, uint32_t io)
            : publication_(*server.dispatch_),
              reader_(publication_.readers[io]),
              outer_(!reader_.held) {
            if (outer_) hold();
        }
        // Between two visits of a walk: exchange controls that have been replaced meanwhile.
        [[gnu::always_inline]] void renew() {
            if (outer_ && !current()) [[unlikely]]
                hold();
        }
        ~DispatchPass() {
            if (!outer_) return;
            reader_.held = nullptr;
            reader_.generation.store(0, std::memory_order_release);
        }
        DispatchPass(const DispatchPass&) = delete;
        DispatchPass& operator=(const DispatchPass&) = delete;
        const DispatchControls& controls() const { return *reader_.held; }
        [[gnu::always_inline]] bool current() const {
            return reader_.held == publication_.current.load(std::memory_order_acquire);
        }
    };
    bool dispatch_current(uint32_t io) const {
        if (!dispatch_) return true;
        const auto* held = dispatch_->readers[io].held;
        return !held || held == dispatch_->current.load(std::memory_order_acquire);
    }
    bool dispatch_drained(uint64_t version) const {
        if (!dispatch_) return true;
        for (uint32_t io = 0; io < nthreads(); ++io) {
            auto active = dispatch_->readers[io].generation.load(std::memory_order_seq_cst);
            if (active && active < version) return false;
        }
        return true;
    }
    void publish_zc_min(uint32_t minimum) {
        const auto version = begin_live_config_update();
        end_live_config_update(version, &minimum);
    }
    void invalidate_dispatch() {
        if (dispatch_) end_live_config_update(begin_live_config_update());
    }
    void set_script_time_limit(int64_t ms) {
        const uint64_t version = dispatch_ ? begin_live_config_update() : 0;
        for (auto& cell : script_time_state_->limits) cell.store(ms, std::memory_order_relaxed);
        if (version) end_live_config_update(version);
    }
    int64_t script_time_limit(uint32_t tid) const {
        return script_time_state_->limits[tid < 128 ? tid : 128].load(std::memory_order_relaxed);
    }
    void script_publish(uint32_t tid, uint64_t start, bool written, bool function = false) {
        script_time_state_->active[tid].store(
            (start & ~uint64_t(15)) | 1 | (written ? 2 : 0) | (function ? 8 : 0),
            std::memory_order_release);
    }
    const std::atomic<uint64_t>* script_busy_global_word() const {
        return &script_time_state_->busy_global;
    }
    void script_busy_enter(bool function) {
        script_time_state_->busy_global.fetch_add(function ? uint64_t{1} << 32 : 1,
                                                  std::memory_order_relaxed);
    }
    void script_busy_leave(bool function) {
        script_time_state_->busy_global.fetch_sub(function ? uint64_t{1} << 32 : 1,
                                                  std::memory_order_relaxed);
    }
    // Cold, owner-only: the long function activation's command for FUNCTION STATS.
    void script_publish_running(uint32_t tid, uint64_t start, std::vector<std::string>&& argv) {
        auto& slot = script_time_state_->running[tid < kMaxThreads ? tid : kMaxThreads];
        std::lock_guard lock(slot.mu);
        slot.start = start & ~uint64_t(15);
        slot.argv = std::move(argv);
    }
    // FUNCTION STATS (Redis functionStatsCommand): 1 while an EVAL body is past the busy
    // threshold (BUSY), 2 with the busy function's command and elapsed ms, 0 otherwise.
    int script_running_command(std::vector<std::string>& argv, uint64_t& duration_ms) const {
        const auto now = now_ns();
        int found = 0;
        for (uint32_t tid = 0; tid < ScriptTimeState::slots; ++tid) {
            const auto state = script_time_state_->active[tid].load(std::memory_order_acquire);
            const auto start = state & ~uint64_t(15);
            const auto limit = script_time_limit(tid);
            if (!(state & 1) || limit <= 0 || now < start ||
                (now - start) / 1000000 < uint64_t(limit))
                continue;
            if (!(state & 8)) return 1;
            if (found) continue;
            auto& slot = script_time_state_->running[tid];
            std::lock_guard lock(slot.mu);
            if (slot.start != start || slot.argv.size() < 2) continue;
            argv = slot.argv;
            duration_ms = (now - start) / 1000000;
            found = 2;
        }
        return found;
    }
    bool script_requested(uint32_t tid) const {
        return script_time_state_->active[tid].load(std::memory_order_acquire) & 4;
    }
    bool script_mark_written(uint32_t tid) {
        // Kill and first write are mutually exclusive linearization points.
        auto& cell = script_time_state_->active[tid];
        auto state = cell.load(std::memory_order_acquire);
        while (!(state & 4)) {
            if (state & 2) return true;
            if (cell.compare_exchange_weak(state, state | 2, std::memory_order_acq_rel))
                return true;
        }
        return false;
    }
    bool script_unpublish(uint32_t tid) {
        return script_time_state_->active[tid].exchange(0, std::memory_order_acq_rel) & 4;
    }
    // Cold diagnostic surface, also used by serverless synchronization fixtures.
    uint32_t script_running_count() const {
        uint32_t count = 0;
        for (const auto& cell : script_time_state_->active)
            count += bool(cell.load(std::memory_order_acquire) & 1);
        return count;
    }
    uint32_t script_busy_count(uint32_t worker = ScriptTimeState::slots) const {
        uint32_t count = 0;
        const auto now = now_ns();
        for (uint32_t tid = 0; tid < ScriptTimeState::slots; ++tid) {
            if (worker < ScriptTimeState::slots && worker != tid) continue;
            const auto state = script_time_state_->active[tid].load(std::memory_order_acquire);
            const auto limit = script_time_limit(tid);
            count += (state & 1) && limit > 0 && now >= (state & ~uint64_t(15)) &&
                     (now - (state & ~uint64_t(15))) / 1000000 >= uint64_t(limit);
        }
        return count;
    }
    // 1: request accepted, -1: every candidate has written, 0: no eligible activation,
    // 2: only bodies of the other kind are eligible (Redis: BUSY naming the other KILL).
    // Redis checks SCRIPT_WRITE_DIRTY before the kind, so a written body of either kind refuses.
    int script_kill(ScriptKillKind kind = ScriptKillKind::Any) {
        bool accepted = false, written = false, other = false;
        const uint64_t now = now_ns();
        for (uint32_t tid = 0; tid < ScriptTimeState::slots; ++tid) {
            const auto limit = script_time_limit(tid);
            auto& cell = script_time_state_->active[tid];
            auto state = cell.load(std::memory_order_acquire);
            while ((state & 1) && limit > 0 && now >= (state & ~uint64_t(15)) &&
                   (now - (state & ~uint64_t(15))) / 1000000 >= uint64_t(limit)) {
                if (kind != ScriptKillKind::Any &&
                    bool(state & 8) != (kind == ScriptKillKind::Function) && !(state & 2)) {
                    other = true;
                    break;
                }
                if (state & 2) {
                    written = true;
                    script_time_state_->refused[tid].fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                if (state & 4) {
                    accepted = true;
                    break;
                }
                if (cell.compare_exchange_weak(state, state | 4, std::memory_order_acq_rel)) {
                    accepted = true;
                    break;
                }
            }
        }
        return accepted ? 1 : written ? -1 : other ? 2 : 0;
    }
    void script_busy_pass(uint32_t tid) {
        script_time_state_->busy_passes[tid].fetch_add(1, std::memory_order_relaxed);
    }
    void script_busy_reply(uint32_t tid) {
        script_time_state_->busy_replies[tid].fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t script_busy_passes() const {
        uint64_t count = 0;
        for (const auto& cell : script_time_state_->busy_passes)
            count += cell.load(std::memory_order_relaxed);
        return count;
    }
    uint64_t script_busy_replies() const {
        uint64_t count = 0;
        for (const auto& cell : script_time_state_->busy_replies)
            count += cell.load(std::memory_order_relaxed);
        return count;
    }
    void script_killed(uint32_t tid) {
        script_time_state_->kills[tid].fetch_add(1, std::memory_order_relaxed);
    }
    void script_shutdown_unwind(uint32_t tid) {
        script_time_state_->shutdown_unwinds[tid].fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t script_shutdown_unwinds() const {
        uint64_t count = 0;
        for (const auto& cell : script_time_state_->shutdown_unwinds)
            count += cell.load(std::memory_order_relaxed);
        return count;
    }
    uint64_t script_kills() const {
        uint64_t count = 0;
        for (const auto& cell : script_time_state_->kills)
            count += cell.load(std::memory_order_relaxed);
        return count;
    }
    uint64_t script_kill_refused_written() const {
        uint64_t count = 0;
        for (const auto& cell : script_time_state_->refused)
            count += cell.load(std::memory_order_relaxed);
        return count;
    }
    // Every physical owner trains, including the FIFO path.
    r7::ReorderLearn* reorder_learning() const { return reorder_learn_storage_.get(); }
    std::string reorder_learning_debug(bool table) const {
        auto* p = reorder_learn_storage_.get();
        return p ? p->debug(table) : std::string();
    }

    // A compile-time constant in the default build (fused is its only mode), so every
    ThreadMode thread_mode() const { return ThreadMode::Fused; }
    WbByteRow& wb_byte_row(uint32_t tid) { return wb_byte_rows_[tid]; }
    void wb_byte_stats(std::string& body) const {
        const char* names[] = {"complete", "half",     "units", "large",
                               "single",   "deferred", "other", "held"};
        for (unsigned i = 0; i < static_cast<unsigned>(wb_rule::Reason::Count); ++i) {
            uint64_t sum = 0;
            for (uint32_t t = 0; t < nthreads(); ++t)
                sum += wb_byte_rows_[t].reasons[i].load(std::memory_order_relaxed);
            body +=
                std::string(i == static_cast<unsigned>(wb_rule::Reason::Deferred) ? "wb_visits_"
                                                                                  : "wb_served_") +
                names[i] + ":" + std::to_string(sum) + "\r\n";
        }
    }
    void wb_policy_info(std::string& body) const {
        body += "# Writeback\r\n";
        wblat::info(body, wblat_threads_.get(), nthreads());
    }
    wblat::Thread* wb_group_thread(unsigned tid) {
        return wblat_threads_ ? &wblat_threads_[tid] : nullptr;
    }
    const char* thread_mode_name() const { return "1s"; }

    bool key_lb_signals_enabled() const { return cfg_.key_lb != 0; }
    bool client_lb_signals_enabled() const { return cfg_.client_lb != 0; }
    bool lb_controller_enabled() const {
        return key_lb_signals_enabled() || client_lb_signals_enabled();
    }

    pull::Controller* shard_pulls() const { return lb_policy_ ? lb_policy_->pulls.get() : nullptr; }
    struct PullHost {
        Server& srv;
        uint32_t observer;  // the worker that asks
        PullHost(Server& server, uint32_t worker) : srv(server), observer(worker) {}
        uint64_t clock() const { return now_ns(); }
        uint64_t topology() const { return srv.boundary_epoch(); }
        uint64_t route(unsigned id) const {
            return srv.fused_drain_budget(id).load_account()->route();
        }
        unsigned owner(unsigned sid) const { return srv.worker_of_shard(sid); }
        // It sleeps, or is about to: what it has not published is nothing.
        bool parked(unsigned id) const { return srv.thread(id).parked(); }
        // The commands of a shard so far, as the shard counts them. Its owner asks.
        uint64_t begun(unsigned sid) const { return srv.shard(sid).stats().ops; }
        // The commands a worker has read from its connections so far. It asks for itself.
        uint64_t parsed(unsigned id) const {
            const auto* pass = pass_request_states[id].get();
            return pass ? pass->requests.load(std::memory_order_relaxed) : 0;
        }
        uint64_t connections(unsigned id) const { return srv.thread(id).client_count(); }
        // Workers of one kind take the same time for the same command, but for swings.
        unsigned kind(unsigned id) const { return srv.core_kinds_[id]; }
        void wake(unsigned id) const { srv.handoff_wake(id); }
        void control(unsigned id, uint64_t elapsed) const {
            srv.fused_drain_budget(id).load_account()->control(elapsed);
        }
        bool install(const pull::Proposal&);
        void census(unsigned, std::vector<pull::Census>&);
        bool at_home(unsigned, const pull::Connections::Item&) const;
        static bool homed(const pull::Connections::Item&);
        unsigned roaming(unsigned id) const { return srv.thread(id).clients_roaming(); }
        bool install_clients(const pull::Proposal&, const pull::Connections&);
    };
    // Two workers are of one kind if their cores are built alike and have as many workers on them (second hardware
    // threads share a core). A worker that is not pinned has no core of its own, and then all are alike.
    void bind_core_kinds() {
        core_kinds_.assign(nthreads(), 0);
        if (!cfg_.pin_threads) return;
        std::vector<std::pair<uint32_t, uint32_t>> seen;
        for (uint32_t tid = 0; tid < nthreads(); ++tid) {
            const int cpu = placement_.cpu_of_thread(tid);
            const auto& core = topo_.thread_siblings(cpu);
            uint32_t together = 0;
            for (uint32_t peer = 0; peer < nthreads(); ++peer)
                together +=
                    std::binary_search(core.begin(), core.end(), placement_.cpu_of_thread(peer));
            const std::pair what{topo_.kind_of(cpu), together};
            const auto at = std::find(seen.begin(), seen.end(), what);
            core_kinds_[tid] = uint8_t(at - seen.begin());
            if (at == seen.end()) seen.push_back(what);
        }
    }
    static void pull_pass(void*, unsigned, const pull::Snapshot&);
    void pull_idle(unsigned id, const pull::Snapshot& s);
    static constexpr uint32_t lb_tick_ms() { return LbAutotune::kTickMs; }

    const Topology& topo() const { return topo_; }
    Placement& placement() { return placement_; }
    Router& router() { return router_; }
    Shard& shard(int32_t i) { return *shards_[i]; }
    const Shard& shard(int32_t i) const { return *shards_[i]; }
    ThreadCtx& thread(uint32_t i) { return *threads_[i]; }
    const std::shared_ptr<ScatterMemory[]>& scatter_memory() const { return scatter_memory_; }
    uint32_t nthreads() const { return static_cast<uint32_t>(threads_.size()); }
    uint32_t nshards() const { return static_cast<uint32_t>(shards_.size()); }
    SnapshotManager& snapshot() { return snapshot_; }
    const SnapshotManager& snapshot() const { return snapshot_; }
    AofManager& aof() { return aof_; }
    const AofManager& aof() const { return aof_; }
    const ThreadCtx& thread(uint32_t i) const { return *threads_[i]; }

    // mode-independent truth used by cold control/reporting surfaces: a fused thread serves
    // clients AND owns shards even though its operational loop role is encoded as Ifid.
    bool serves_clients(Role role) const { return role != Role::Idle; }
    bool owns_shards(Role role) const { return role != Role::Idle; }
    bool serves_clients(uint32_t tid) const {
        return tid < nthreads() && serves_clients(thread(tid).role());
    }
    bool owns_shards(uint32_t tid) const {
        return tid < nthreads() && owns_shards(thread(tid).role());
    }
    uint32_t client_serving_thread_count() const {
        uint32_t count = 0;
        for (uint32_t tid = 0; tid < nthreads(); tid++) count += serves_clients(tid);
        return count;
    }
    // "Owner" is the observable topology term: distinct tids currently named by shard rows. It
    // can be smaller than the number of owner-capable threads when there are fewer shards.
    uint32_t shard_owner_count() const {
        bool seen[kMaxThreads] = {};
        uint32_t count = 0;
        for (uint32_t sid = 0; sid < nshards(); sid++) {
            const uint32_t owner = worker_of_shard(static_cast<int32_t>(sid));
            if (owner < nthreads() && !seen[owner]) {
                seen[owner] = true;
                count++;
            }
        }
        return count;
    }

    r7::HeldOwner* held_owner(uint32_t tid) { return held_owners_ ? &held_owners_[tid] : nullptr; }
    const r7::HeldOwner* held_owners() const { return held_owners_.get(); }
    // Null without --reorder 1: long work and the others have equal turns.
    TimeShare* time_share() { return time_share_.get(); }
    const TimeShare* time_share() const { return time_share_.get(); }
    // Phase `seen` is over (TimeShare): the first owner that notices adds up what all did.
    [[gnu::cold, gnu::noinline]] void time_share_turn(const TimeShare::Owner& by, uint64_t now) {
        auto& share = *time_share_;
        if (!share.try_lock()) return;
        if (share.phase.load(std::memory_order_relaxed) == by.phase) {
            TimeShare::Totals all;
            for (uint32_t tid = 0; tid < nthreads(); ++tid) {
                const auto& owner = share.owner(tid);
                // `ops` has every command twice: where it was read and where it ran.
                all.others += thread(tid).sig().ops.load() - 2 * owner.longs.load(std::memory_order_relaxed);
                all.medium += owner.medium.load(std::memory_order_relaxed);
                all.long_ns += owner.long_ns.load(std::memory_order_relaxed);
                all.both_ns += owner.both_ns.load(std::memory_order_relaxed);
            }
            share.turn(now, all, by.waited);
        }
        share.unlock();
    }

    ModeScheduleStats& mode_schedule_stats(uint32_t tid) { return mode_schedule_stats_[tid]; }
    const ModeScheduleStats* mode_schedule_stats() const { return mode_schedule_stats_.get(); }

    static bool read_local_enabled(const Config& cfg) {
        // Fused schedules consume local captures before publishing QSBR.
        return cfg.read_local != 0;
    }
    bool read_local_enabled() const { return read_local_enabled(cfg_); }
    // Server methods. A producer installs its own log at most once. Boot with
    // the lane disabled allocates nothing. Ordinary unaccounted GETs need no log.
    LocalAccessLog* local_access_log(uint32_t reader, size_t limit) {
        auto& state = *read_local_state_;
        auto& cell = state.logs[reader];
        if (auto* log = cell.load(std::memory_order_relaxed)) return log;
        if (limit < sizeof(LocalAccessLog)) return nullptr;
        auto* log = new (std::nothrow) LocalAccessLog;
        if (log) {
            cell.store(log, std::memory_order_seq_cst);
            state.started.store(true, std::memory_order_seq_cst);
        }
        return log;
    }
    uint64_t local_access_generation() const {
        return live_config_version_.load(std::memory_order_acquire);
    }
    bool local_access_pending(uint32_t owner) const {
        if (!read_local_state_ || !read_local_state_->started.load(std::memory_order_seq_cst))
            return false;
        for (uint32_t i = 0; i < nthreads(); ++i) {
            const auto* log = read_local_state_->logs[i].load(std::memory_order_seq_cst);
            if (log && log->pending(owner)) return true;
        }
        return false;
    }
    // No cached empty bit once publication is possible. The producer
    // commits before Done and before leaving QSBR. Drain again after grace,
    // before the allocator can reuse an object or view address.
    [[gnu::always_inline]] uint32_t drain_local_access(uint32_t owner) {
        if (!read_local_state_ || !read_local_state_->started.load(std::memory_order_seq_cst))
            return 0;
        return drain_started_local_access(owner);
    }
    [[gnu::noinline]] uint32_t drain_started_local_access(uint32_t owner) {
        uint32_t done = 0;
        const auto readers = nthreads();
        for (uint32_t i = 0; i < readers; ++i) {
            auto* log = read_local_state_->logs[i].load(std::memory_order_seq_cst);
            if (!log) continue;
            done += log->consume(owner, [&](const LocalAccessLog::Record& r) {
                if (worker_of_shard(r.shard) != owner) std::abort();
                shard(r.shard).store().apply_local_access(r.hash, r.key(), r.identity, r.policy,
                                                          r.instant);
            });
        }
        return done;
    }
    const std::atomic<uint64_t>& read_local_epoch_word() const { return read_local_state_->epoch; }
    uint64_t read_local_epoch() const {
        if (!read_local_state_) std::abort();
        return read_local_state_->epoch.load(std::memory_order_seq_cst);
    }
    // Retirement uses the returned OLD value as its stamp. The increment makes a subsequent
    // rotation publication strictly newer, which is the grace test below.
    uint64_t advance_read_local_epoch() {
        if (!read_local_state_) std::abort();
        return read_local_state_->epoch.fetch_add(1, std::memory_order_seq_cst);
    }
    // Bounded QSBR grace scan. stamp must be the oldest sealed retirement stamp across
    // every queue the caller drains with this result. If the minimum active tick exceeds
    // stamp, return it exactly. Otherwise return the first active tick <= stamp: an upper
    // bound on the true floor, safe only because no older retirement exists, so nothing
    // is releasable. Release an entry only when the result is strictly above its stamp.
    // The caller-owned hint tests the previous blocker first and has no other meaning.
    // Parked participants contribute infinity because they hold no foreign pointer.
    // This scan performs no reader retry and does not wait for a participant to advance.
    uint64_t read_local_grace_floor(uint64_t stamp, uint32_t& hint) const {
        const uint32_t participants = static_cast<uint32_t>(threads_.size());
        if (hint < participants) {
            const uint64_t publication = threads_[hint]->read_local_publication();
            if (!ThreadCtx::read_local_publication_parked(publication)) {
                const uint64_t tick = ThreadCtx::read_local_publication_tick(publication);
                if (tick <= stamp) return tick;
            }
        }
        uint64_t floor = UINT64_MAX;
        for (uint32_t i = 0; i < participants; i++) {
            const uint64_t publication = threads_[i]->read_local_publication();
            if (ThreadCtx::read_local_publication_parked(publication)) continue;
            const uint64_t tick = ThreadCtx::read_local_publication_tick(publication);
            if (tick <= stamp) {
                hint = i;
                return tick;
            }
            floor = std::min(floor, tick);
        }
        return floor;
    }

    // Subscribe only on the way to sleep. If the blocking reader has
    // already crossed the stamp, the SC recheck cancels the sleep.
    bool await_grace(uint32_t owner, uint32_t reader, uint64_t stamp) {
        auto& word = read_local_state_->waiters[reader].owner[owner / 64];
        const auto bit = uint64_t{1} << (owner % 64);
        word.fetch_or(bit, std::memory_order_seq_cst);
        const auto publication = thread(reader).read_local_publication();
        if (!ThreadCtx::read_local_publication_parked(publication) &&
            ThreadCtx::read_local_publication_tick(publication) <= stamp)
            return true;
        word.fetch_and(~bit, std::memory_order_seq_cst);
        return false;
    }
    // An owner that cannot go on before `reader` has crossed the stamp. Only for the command that
    // has unlinked and has no room left, and for a write at the memory limit whose room waits for
    // this reader; everything else subscribes and goes to sleep as usual.
    void wait_grace(uint32_t owner, uint32_t reader, uint64_t stamp) {
        auto& bell = read_local_state_->bells[owner];
        for (;;) {
            const uint32_t heard = bell.load(std::memory_order_seq_cst);
            if (!await_grace(owner, reader, stamp)) return;
            bell.wait(heard, std::memory_order_seq_cst);
        }
    }
    // The reader's look after every window it closes. Its seq_cst close and the waiter's seq_cst
    // subscription are the two halves of a Dekker pair: the waiter sees the window closed, or this
    // sees the waiter.
    [[gnu::always_inline]] void wake_grace_waiters(uint32_t reader) {
        uint64_t any = 0;
        for (const auto& word : read_local_state_->waiters[reader].owner)
            any |= word.load(std::memory_order_seq_cst);
        if (__builtin_expect(any != 0, false)) wake_grace_waiters_now(reader);
    }
    [[gnu::cold, gnu::noinline]] void wake_grace_waiters_now(uint32_t reader) {
        for (unsigned i = 0; i < NotifyMask::kWords; ++i) {
            auto bits =
                read_local_state_->waiters[reader].owner[i].exchange(0, std::memory_order_seq_cst);
            while (bits) {
                const uint32_t owner = i * 64 + std::countr_zero(bits);
                bits &= bits - 1;
                read_local_state_->bells[owner].fetch_add(1, std::memory_order_seq_cst);
                read_local_state_->bells[owner].notify_all();
                interrupt_parked(owner);
            }
        }
    }

    uint32_t role_count(Role role, bool ready = false) const {
        uint32_t count = 0;
        for (const auto& thread : threads_)
            if ((ready ? thread->ready_role() : thread->role()) == role) count++;
        return count;
    }

    BoundaryStage boundary_stage() const { return boundary_stage_.load(std::memory_order_acquire); }
    uint64_t boundary_epoch() const { return boundary_epoch_.load(std::memory_order_acquire); }
    bool boundary_dispatch_paused() const { return boundary_stage() != BoundaryStage::Idle; }
    LbStage lb_stage() const { return lb_stage_.load(std::memory_order_acquire); }
    uint64_t lb_epoch() const { return lb_epoch_.load(std::memory_order_acquire); }
    bool lb_dispatch_paused() const {
        const LbStage stage = lb_stage();
        return stage == LbStage::IoDrain || stage == LbStage::ExDrain;
    }
    bool placement_transition_active() const {
        return boundary_dispatch_paused() || lb_stage() != LbStage::Idle;
    }
    uint32_t lb_coordinator() const { return lb_coordinator_.load(std::memory_order_relaxed); }
    // The io thread that owns the unix listener (UINT32_MAX without --unixsocket). Latched once
    uint32_t unix_owner_tid() const { return unix_owner_tid_; }
    // Cold read guard borrowing lb_plan_ while LB is enabled. A seq_cst reader count
    // and stage check protect a ClientDrain record across cancellation/republication.
    // Only a truthy guard permits reading lb_client_move_; destruction releases the
    // claim before the coordinator reuses that record. Server/plan must outlive it.
    // No allocation, wait, retry or per-connection access occurs here; callers seeing
    // a false guard skip the record and allow a later control pass to retry.
    class LbClientRead {
        std::atomic<uint32_t>& readers_;
        bool active_;

    public:
        explicit LbClientRead(Server& server) : readers_(server.lb_plan_->client_readers) {
            static_assert(std::atomic<uint32_t>::is_always_lock_free);
            readers_.fetch_add(1, std::memory_order_seq_cst);
            // Paired with PlanReady publication and the consumer's reader check. A
            // late entrant sees PlanReady (and reads no record), or the new ClientDrain.
            active_ = server.lb_stage_.load(std::memory_order_seq_cst) == LbStage::ClientDrain;
        }
        LbClientRead(const LbClientRead&) = delete;
        ~LbClientRead() { readers_.fetch_sub(1, std::memory_order_seq_cst); }
        explicit operator bool() const { return active_; }
    };
    LbClientRead lb_client_read() { return LbClientRead(*this); }
    // Caller holds LbClientRead after acquiring ClientDrain. The published record stays
    LbClientMove lb_client_move() const {
        auto move = lb_client_move_;
        if (const auto id = lb_plan_->current.load(std::memory_order_acquire)) move.id = id;
        return move;
    }
    // Any IO may end an attempt that takes longer. A drain of the whole server for a shard has the
    // deadline of every move, with and without held reads (shards move by handoff: core/handoff.h).
    uint64_t lb_move_timeout_ns(bool client) const {
        if (client && lb_plan_) return lb_plan_->allowance.load(std::memory_order_relaxed);
        return LbAutotune::kMoveTimeoutNs;
    }
    uint64_t lb_deadline_ns() const { return lb_deadline_ns_.load(std::memory_order_acquire); }
    struct LbObservation {
        uint64_t epoch;
        LbStage stage;
        uint64_t ack;
        bool ready = true;
        uint64_t tag() const { return (epoch << 8) | static_cast<uint8_t>(stage); }
    };
    LbObservation lb_observe(uint32_t tid) {
        // Only IO-acknowledged stages need an epoch. ClientDrain already has a nonblocking
        // record guard: admission of the next epoch waits for its readers to leave. Reuse
        // that guard so a contended shape lock cannot delay the client readiness decision.
        const LbStage stage = lb_stage();
        if (stage == LbStage::ClientDrain) {
            auto record = lb_client_read();
            if (!record) return {0, stage, 0, false};
            return {lb_epoch(), stage, lb_ack_[tid].load(std::memory_order_acquire)};
        }
        if (stage != LbStage::IoDrain && stage != LbStage::ClientDrain) return {0, stage, 0};
        // Shard drain has no record guard. Try the transition lock, never wait on a
        // planner/commit; a busy lock owes another control pass. Release before the hook.
        std::unique_lock<std::mutex> transition_lock(shape_transition_mu_, std::try_to_lock);
        if (!transition_lock.owns_lock()) return {0, stage, 0, false};
        return {lb_epoch(), lb_stage(), lb_ack_[tid].load(std::memory_order_acquire)};
    }
    bool lb_ack_observed(uint32_t tid, LbObservation observed) {
        // A delayed thread may only publish its observed epoch and stage.
        // CAS also prevents it from replacing a newer tag in the fused IO/EX slot.
        if (observed.ack == observed.tag()) return false;
        return lb_ack_[tid].compare_exchange_strong(observed.ack, observed.tag(),
                                                    std::memory_order_acq_rel);
    }
    LbObservation lb_observe_executor(uint32_t tid) const {
        // Sample the epoch before rechecking ExDrain. Cancellation during the
        // quiescence walk must never turn an EX ack into an IO or client ack.
        return {lb_epoch(), lb_stage(), lb_ack_[tid].load(std::memory_order_acquire)};
    }
    void lb_ack(uint32_t tid) {
        lb_ack_[tid].store((lb_epoch() << 8) | static_cast<uint8_t>(lb_stage()),
                           std::memory_order_release);
    }
    bool lb_acked(uint32_t tid) const {
        return lb_ack_[tid].load(std::memory_order_acquire) ==
               ((lb_epoch() << 8) | static_cast<uint8_t>(lb_stage()));
    }
    bool lb_all_ex_acked() const {
        for (uint32_t tid = 0; tid < nthreads(); tid++)
            if (live_executor(tid) && !lb_acked(tid)) return false;
        return true;
    }
    bool lb_all_io_acked() const {
        for (uint32_t tid : placement_.ifid_threads())
            if (!lb_acked(tid)) return false;
        return true;
    }
    bool lb_begin_ex_drain() {
        std::lock_guard<std::mutex> transition_lock(shape_transition_mu_);
        if (lb_stage() != LbStage::IoDrain || !lb_all_io_acked()) return false;
        // Every producer has left its parse/post pass. Only now may an empty executor
        // inbox prove that no old-route task remains unpublished.
        lb_stage_.store(LbStage::ExDrain, std::memory_order_release);
        return true;
    }
    void lb_start_shard_drain() { lb_stage_.store(LbStage::IoDrain, std::memory_order_release); }
    // What the balancer did so far, all workers together (tomokv_keylb_* in INFO).
    uint64_t lb_count(std::atomic<uint64_t> pull::Counts::*what) const {
        const auto* pulls = shard_pulls();
        return pulls ? pulls->total(what) : 0;
    }
    uint64_t lb_bucket_moves() const { return lb_bucket_moves_.load(std::memory_order_relaxed); }
    uint64_t lb_client_moves() const { return lb_client_moves_.load(std::memory_order_relaxed); }
    uint64_t lb_bucket_cross_domain_moves() const {
        return lb_bucket_cross_domain_moves_.load(std::memory_order_relaxed);
    }
    uint64_t lb_client_cross_domain_moves() const {
        return lb_client_cross_domain_moves_.load(std::memory_order_relaxed);
    }
    uint64_t lb_transition_refused() const {
        return lb_transition_refused_.load(std::memory_order_relaxed);
    }
    uint64_t lb_capacity_refused() const {
        return lb_capacity_refused_.load(std::memory_order_relaxed);
    }
    uint64_t lb_client_refused() const {
        return lb_client_refused_.load(std::memory_order_relaxed);
    }
    // operations never hold this mutex: after either publishes Preparing/Planning, the other's
    // atomic state check is sufficient to refuse it.
    std::mutex& shape_transition_mutex() { return shape_transition_mu_; }
    void set_loading(bool loading) { loading_.store(loading ? 1u : 0u, std::memory_order_release); }
    bool loading_begin(bool at_boundary = false) {
        // Runtime DEBUG loads and placement transitions use the same short admission edge as
        // snapshots. This makes "refuse while loading" exact even when two IO owners parse the
        // commands concurrently. Loaders exclude each other: two images must never interleave.
        // A dispatched loader holds a database boundary, the one transition it may run in.
        std::lock_guard<std::mutex> transition_lock(shape_transition_mu_);
        if (!at_boundary) (void)handoff_withdraw();
        if (at_boundary ? boundary_stage() != BoundaryStage::DatabaseRun
                        : placement_transition_active())
            return false;
        uint32_t idle = 0;
        return loading_.compare_exchange_strong(idle, 1, std::memory_order_acq_rel);
    }
    void loading_end() {
        if (loading_.fetch_sub(1, std::memory_order_acq_rel) == 0) std::abort();
    }
    bool loading() const { return loading_.load(std::memory_order_acquire) != 0; }

    // Signal-safe read of a pending SIGTERM/SIGINT stop that the save cron has not yet served.
    bool signal_shutdown_pending() const {
        return live_save_armed_.load(std::memory_order_acquire) & kSignalShutdown;
    }

    // Called only by the idle destination after a paid, matched offer.
    bool lb_controller_tick(uint32_t observer, const pull::Proposal&, const pull::Connections&);
    void lb_withdraw_for_capture();  // under shape_transition_mutex()
    // DEBUG-only admission from the destination IO thread; ordinary LB uses its controller.
#ifdef TOMO_TEST_CLIENT_MOVE
    bool lb_debug_move_client(uint64_t id, uint32_t destination, std::string& error);
#endif
    void monitor_controllers();
    void wake_for_clock();
    // On a beat of a worker's cron: the main thread samples for INFO as long as somebody works.
    void ring_main() { main_wait_.ring(); }

#include "client_transfer.inc"
    // Only IO control tails and (in debug builds) the already-taken parse hold call these.
    bool lb_refuse_stalled(uint64_t epoch, LbStallReason reason);
    void lb_debug_park(uint32_t tid, uint64_t bytes);
    void lb_stall_info(std::string& out) const;
    void lb_stage_timed_out();
    void lb_abandon_drain(LbStage stage, uint64_t now);

    void boundary_set_stage(BoundaryStage stage) {
        if (stage == BoundaryStage::Idle) std::abort();
        boundary_stage_.store(stage, std::memory_order_release);
    }
    void boundary_ack(uint32_t tid, BoundaryStage stage) {
        const uint64_t token = (boundary_epoch() << 8) | static_cast<uint8_t>(stage);
        boundary_ack_[tid].store(token, std::memory_order_release);
    }
    bool boundary_acked(uint32_t tid, BoundaryStage stage) const {
        const uint64_t token = (boundary_epoch() << 8) | static_cast<uint8_t>(stage);
        return boundary_ack_[tid].load(std::memory_order_acquire) == token;
    }
    // and another begins. Testing only that stage against the new epoch could replay
    // ExInstall outside quiescence while IO refills the remasked lanes. A stage is owed
    // only if it is still live in a consistent epoch and this worker has not acked it.
    // Read the token first: boundary_begin clears it with release after publishing Planning,
    // so observing the clear forces the later stage load to see Planning or later.
    // Reading the token after validation would lose that ordering.
    // Planning precedes the epoch increment and later stages follow it; a database
    // boundary increments from Idle. Matching epoch loads around the stage load pin it
    // to one epoch. An owed stage cannot advance without this worker's ack; failure can
    // only enter Rollback of that epoch, so the caller's eventual ack still names it.
    __attribute__((noinline)) bool boundary_stage_owed(uint32_t tid, BoundaryStage stage) const {
        uint64_t token = boundary_ack_[tid].load(std::memory_order_acquire);
        const uint64_t epoch = boundary_epoch();
        const bool live = boundary_stage() == stage && boundary_epoch() == epoch;
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if (test_boundary_owed_validated_) test_boundary_owed_validated_(tid, stage);
        // Planted regression for the serverless negative control: a token read after validation.
        if (test_boundary_owed_late_token_)
            token = boundary_ack_[tid].load(std::memory_order_acquire);
#endif
        if (__builtin_expect(live, true))
            return token != ((epoch << 8) | static_cast<uint8_t>(stage));
        // Count a stale sample whose current epoch does not contain that stage token.
        if (token != ((boundary_epoch() << 8) | static_cast<uint8_t>(stage)))
            boundary_stale_stage_refusals_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
#ifdef TOMO_CORE_CONCURRENCY_TEST
    // Test callback inside boundary_stage_owed after epoch/stage validation.
    inline static void (*test_boundary_owed_validated_)(uint32_t, BoundaryStage) = nullptr;
    inline static bool test_boundary_owed_late_token_ = false;
#endif
    uint64_t boundary_stale_stage_refusals() const {
        return boundary_stale_stage_refusals_.load(std::memory_order_relaxed);
    }
    bool boundary_all_acked(BoundaryStage stage) const {
        for (uint32_t tid = 0; tid < nthreads(); tid++)
            if (!boundary_acked(tid, stage)) return false;
        return true;
    }

#if TOMO_SINGLE_DATABASE
    // Single-database identity object: no mutable mapping allocation/publication and
    // no per-Server field. The configured multi-database runtime owns its mutable map.
    inline static DatabaseMap databases_;
#else
    DatabaseMap databases_;
#endif

public:
    enum class ShutdownSave : uint8_t { Configured, Save, NoSave };
    SnapshotManager::StartResult shutdown(ShutdownSave save, ThreadCtx* writer, Ring* ring,
                                          std::string& error, bool force = false,
                                          bool from_signal = false);
    void set_shutdown_policy(bool interrupt, uint8_t flags);
    bool abort_signal_shutdown();
    void finish_shutdown();
    uint32_t shutdown_from_cron(ThreadCtx& writer, Ring& ring);
    bool shutdown_snapshot_active() const {
        return shutdown_snapshot_active_.load(std::memory_order_acquire);
    }
    uint32_t shutdown_snapshot_holds() const {
        return shutdown_snapshot_holds_.load(std::memory_order_acquire);
    }
    void shutdown_snapshot_hold() {
        shutdown_snapshot_holds_.fetch_add(1, std::memory_order_relaxed);
    }
    void shutdown_snapshot_release() {
        shutdown_snapshot_holds_.fetch_sub(1, std::memory_order_release);
    }
    void set_shutdown_snapshot_active(bool active) {
        shutdown_snapshot_active_.store(active, std::memory_order_release);
    }
    // Optional cooperative final-save budget; omission/zero permits unlimited save time.
    void set_shutdown_timeout(uint32_t seconds) {
        shutdown_timeout_seconds_.store(seconds, std::memory_order_relaxed);
    }
    uint64_t shutdown_save_deadline(uint64_t now) const {
        return cfg_shutdown_deadline(now,
                                     shutdown_timeout_seconds_.load(std::memory_order_relaxed));
    }
    // The same deadline for main while it waits for the stopping workers; zero is unlimited.
    uint64_t stop_deadline() const;
    std::atomic<uint64_t> shutdown_unlimited_saves{0};
    // Ten silent seconds fail a wait for the owners of a save. A wait for the device is only
    // reported after them (ShutdownStall, StopSupervisor).
    static constexpr uint64_t kShutdownSaveWaitNs = 10'000'000'000ull;
    // Signal-safe request. The elected IO owns allocation and IO, woken by the signal doorbell.
    // Keeping request and policy in the same byte prevents CONFIG SET save from losing a stop.
    bool request_signal_shutdown(bool interrupt = false);
    void request_saving_shutdown(uint8_t flags);
    static constexpr uint8_t kSaveConfigured = 1, kSignalShutdown = 2;
    static constexpr uint8_t kScheduledBgsave = 64, kOfflineRewrite = 128;
    void schedule_bgsave();
    void schedule_offline_rewrite();
    uint32_t persistence_command_cron(ThreadCtx& writer, Ring& ring);
    bool save_schedule_armed() const {
        return live_save_armed_.load(std::memory_order_relaxed) & kSaveConfigured;
    }
    bool save_cron_writer(uint32_t tid) const {
        return live_save_armed_.load(std::memory_order_relaxed) != 0 &&
               !placement_.ifid_threads().empty() && placement_.ifid_threads().front() == tid;
    }
    uint64_t save_change_total() const {
        uint64_t total = 0;
        for (const auto& shard : shards_) total += shard->save_changes();
        return total;
    }
    uint64_t save_changes_since_last_save() const {
        const uint64_t total = save_change_total();
        const uint64_t baseline = save_change_baseline_.load(std::memory_order_relaxed);
        return total >= baseline ? total - baseline : 0;
    }
    void snapshot_save_succeeded(uint64_t change_cut) {
        save_change_baseline_.store(change_cut, std::memory_order_relaxed);
    }
    uint64_t scheduled_save_triggers() const {
        return scheduled_save_triggers_.load(std::memory_order_relaxed);
    }
    uint64_t save_cron_checks() const { return save_cron_checks_.load(std::memory_order_relaxed); }
    void set_save_schedule(const std::vector<SaveClause>& clauses) {
        const bool was_armed = save_schedule_armed();
        {
            std::lock_guard<std::mutex> lock(save_mu_);
            save_clauses_ = clauses;
        }
        if (!was_armed && !clauses.empty())
            save_change_baseline_.store(save_change_total(), std::memory_order_relaxed);
        save_changed_.store(
            true, std::memory_order_seq_cst);  // the update below wakes the elected worker
        const uint64_t version = begin_live_config_update();
        if (clauses.empty())
            live_save_armed_.fetch_and(uint8_t(~kSaveConfigured), std::memory_order_relaxed);
        else
            live_save_armed_.fetch_or(kSaveConfigured, std::memory_order_relaxed);
        end_live_config_update(version);
    }
    void set_proto_max_bulk_len(uint64_t value) {
        const uint64_t version = begin_live_config_update();
        live_proto_max_bulk_len_.store(value, std::memory_order_relaxed);
        end_live_config_update(version);
    }
    void set_client_query_buffer_limit(uint64_t value) {
        const uint64_t version = begin_live_config_update();
        live_client_query_buffer_limit_.store(value, std::memory_order_relaxed);
        end_live_config_update(version);
    }
    // When the elected worker has to look at the save schedule again. `soon`: in a second, because a save
    // runs, a request waits, or a start was refused. Otherwise when the wall clock makes the next clause
    // true that has its changes already. A clause that waits for changes needs no time: whoever makes
    // some rings (save_changed).
    struct SaveLook {
        bool soon = false;
        int64_t at_s = INT64_MAX;
    };
    uint32_t save_cron_pass(ThreadCtx& writer, Ring& ring, SaveLook* look = nullptr) {
        SaveLook unasked;
        SaveLook& next = look ? *look : unasked;
        next = {};
        if (!save_cron_writer(writer.id())) return 0;
        next.soon = true;
        if (live_save_armed_.load(std::memory_order_acquire) & kSignalShutdown)
            return shutdown_from_cron(writer, ring);
        if (live_save_armed_.load(std::memory_order_relaxed) & (kScheduledBgsave | kOfflineRewrite))
            return persistence_command_cron(writer, ring);
        if (snapshot_.in_progress()) return 0;
        save_cron_checks_.fetch_add(1, std::memory_order_relaxed);
        save_changed_.exchange(false,
                               std::memory_order_seq_cst);  // before the count, see save_changed
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const uint64_t changes = save_changes_since_last_save();
        const std::time_t now_time = std::time(nullptr);
        const uint64_t now_s = now_time > 0 ? static_cast<uint64_t>(now_time) : 0;
        const int64_t last_signed = snapshot_.last_save_time();
        const uint64_t last_s = last_signed > 0 ? static_cast<uint64_t>(last_signed) : 0;
        bool eligible = false;
        next.soon = false;
        {
            std::lock_guard<std::mutex> lock(save_mu_);
            for (const SaveClause& clause : save_clauses_) {
                if (changes < clause.changes) continue;
                if (now_s >= last_s && now_s - last_s > clause.seconds) {
                    eligible = true;
                    break;
                }
                next.at_s = std::min<int64_t>(
                    next.at_s,
                    std::min<uint64_t>(
                        INT64_MAX, rounds::add(last_s, rounds::add(clause.seconds, uint64_t{1}))));
            }
        }
        if (!eligible) return 0;
        next = {true};
        std::string error;
        const SnapshotManager::StartResult result =
            snapshot_.start(*this, writer, ring, false, error);
        if (result != SnapshotManager::StartResult::Started) return 0;
        scheduled_save_triggers_.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    // A worker made changes since its last beat. One message a second at most goes to the elected worker:
    // the word stays up until that one looks, and he sleeps until his next look is allowed.
    void save_changed(ThreadCtx& from, Ring& my_ring) {
        if (!save_schedule_armed()) return;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (save_changed_.load(std::memory_order_relaxed) ||
            save_changed_.exchange(true, std::memory_order_seq_cst))
            return;
        thread(save_cron_tid_.load(std::memory_order_relaxed)).tell(from, my_ring);
    }
    bool save_look_wanted() const {
        const uint8_t armed = live_save_armed_.load(std::memory_order_seq_cst);
        return ((armed & kSaveConfigured) && save_changed_.load(std::memory_order_seq_cst)) ||
               (armed & (kScheduledBgsave | kOfflineRewrite));
    }
    void elect_save_cron(uint32_t tid) { save_cron_tid_.store(tid, std::memory_order_relaxed); }

    // Exactly one indexed acquire load on dispatch.  The normal optimized build has no bounds
    // branch; an unoptimized assertion build retains the diagnostic check.
    uint32_t worker_of_shard(int32_t shard_id) const {
#if !defined(NDEBUG) && !defined(__OPTIMIZE__)
        if (shard_id < 0 || static_cast<uint32_t>(shard_id) >= shards_.size()) std::abort();
#endif
        return shard_owner_[shard_id].load(std::memory_order_acquire);
    }
    void set_worker_of_shard(int32_t shard_id, uint32_t thread_id) {
        if (shard_id < 0 || static_cast<uint32_t>(shard_id) >= shards_.size()) std::abort();
        const uint64_t version = dispatch_ ? begin_live_config_update() : 0;
        Shard& sh = *shards_[static_cast<uint32_t>(shard_id)];
        router_.set_initial_owner(sh.bucket_begin(), sh.bucket_end(), thread_id);
        shard_owner_[shard_id].store(thread_id, std::memory_order_release);
        if (reorder_learn_storage_) reorder_learn_storage_->moved();
        if (wblat_threads_) wblat_threads_[0].routes.value.fetch_add(1, std::memory_order_release);
        if (version) end_live_config_update(version);
    }

    // Rebind the borrowed retire sink inside the quiesced ownership critical section.
    // Both callers hold every executor at a safe point: no executing/retry/group/snapshot
    // work may touch the shard, and ExDrain requires an empty retire ring. Capacity and
    // membership settle while Preparing names the source; commit_transfer publishes
    // the sole ownership edge, then bucket and shard routes expose the destination.
    // Stale queued routes are forwarded by ExLoop before access.
    // The sink names the owner's single-producer QSBR ring and unlocked block-cache free
    // list. Every armed write must use its executing owner's sink; deferring rebinding
    // until a later destination pass permits two threads to splice one free list. That
    // can lose links, double-link a block or overwrite a list pointer with a KvObj header,
    // causing put's self-link assertion or a later invalid dereference in take.
    // Disabled stores need no sink; an armed destination without a bound sink aborts.
    void invalidate_load_watch(uint32_t source, uint32_t destination) {
        if (!fused_drain_budgets_) return;
        for (const auto id : {source, destination})
            if (auto* a = fused_drain_budgets_[id].load_account()) a->transferred();
    }

    void adopt_read_local_retire_sink(Shard& shard, uint32_t destination) {
#ifdef TOMO_RL_CACHE_NO_EAGER_ADOPT
        // Negative control rlcache-nofix omits eager sink adoption. Tests must detect
        // a stale owner/sink mapping on this build; a detector that cannot fail here
        // does not establish the migration invariant.
        (void)shard;
        (void)destination;
        return;
#else
        if (!shard.store().read_local_enabled()) return;
        const ReadLocalRetireSink* sink = threads_[destination]->read_local_retire_sink_or_null();
        if (!sink) std::abort();
        shard.store().rebind_read_local_retire_sink(*sink);
#endif
    }

#ifdef TOMO_RL_CACHE_DEBUG
    // Debug-only, once per executor pass: every armed shard sink must name its current
    // owner outside migration. Comparing mappings detects any stale sink without
    // requiring a write to land in the vulnerable interval. Cost is one pointer-pair
    // check per shard (16..256 in the directed test geometries).
    void debug_assert_read_local_sinks_follow_ownership(uint32_t checker) const {
        // Only check at Idle: the sink and owner are separate stores inside one
        // quiesced critical section. An acknowledged executor can observe the interval
        // between them, but a mismatch after the migration stage is an invariant failure.
        if (lb_stage() != LbStage::Idle || boundary_stage() != BoundaryStage::Idle) return;
        for (uint32_t sid = 0; sid < nshards(); sid++) {
            const Shard& shard = *shards_[sid];
            if (!shard.store().read_local_enabled()) continue;
            const uint32_t owner = shard_owner_[sid].load(std::memory_order_acquire);
            if (owner >= threads_.size()) continue;
            const ReadLocalRetireSink* want = threads_[owner]->read_local_retire_sink_or_null();
            if (!want) continue;
            const ReadLocalRetireSink& have = shard.store().read_local_retire_sink_debug();
            if (have.block_cache == want->block_cache && have.context == want->context) continue;
            std::fprintf(
                stderr,
                "\nRLSINK-VIOLATION shard %u owner thread %u expects cache %p/queue %p, store %p "
                "still names cache %p/queue %p (observed by thread %u)\n",
                sid, owner, static_cast<void*>(want->block_cache), want->context,
                static_cast<const void*>(&shard.store()), static_cast<void*>(have.block_cache),
                have.context, checker);
            std::fflush(stderr);
            std::abort();
        }
    }
#endif

    // Synchronous control/test caller: serialize transfers and quiesce affected owners
    // and producers before calling; this method does not establish those drains.
    // Moves a contiguous range of whole stores between live executors. Reserves vector
    // capacity before Preparing, rebinds owner state, commits Router ownership, then
    // release-publishes shard routes. False rejects invalid ranges/ownership, a busy
    // router or allocation failure before ownership changes. Missing required owner
    // bindings abort. The eviction score travels in each object header.
    bool transfer_bucket_range_quiesced(uint32_t begin, uint32_t end, uint32_t source,
                                        uint32_t destination) {
        if (begin >= end || end > kNumBuckets || source >= threads_.size() ||
            destination >= threads_.size() || source == destination)
            return false;
        if (!live_executor(source) || !live_executor(destination) || local_access_pending(source))
            return false;

        // FlatStore is the lock-free physical ownership unit. Accept a range of one or more whole
        // stores, never a partial store which would give two threads access to the same table.
        std::vector<Shard*> moving;
        try {
            moving.reserve(shards_.size());
        } catch (...) {
            return false;
        }
        uint32_t cursor = begin;
        for (const auto& owned : shards_) {
            Shard* const shard = owned.get();
            if (shard->bucket_end() <= begin || shard->bucket_begin() >= end) continue;
            if (shard->bucket_begin() != cursor || shard->bucket_end() > end ||
                worker_of_shard(shard->id()) != source)
                return false;
            moving.push_back(shard);
            cursor = shard->bucket_end();
        }
        if (moving.empty() || cursor != end) return false;

        auto& from = threads_[source]->shards();
        auto& to = threads_[destination]->shards();
        for (Shard* shard : moving) {
            if (std::find(from.begin(), from.end(), shard) == from.end() ||
                std::find(to.begin(), to.end(), shard) != to.end())
                return false;
        }

        // Allocation is the sole ordinary failure after validation, so force it before publishing
        // PREPARING. No recoverable operation remains after begin_transfer succeeds.
        try {
            to.reserve(to.size() + moving.size());
        } catch (...) {
            return false;
        }
        if (!router_.begin_transfer(begin, end, source, destination)) return false;

        for (Shard* shard : moving) to.push_back(shard);
        from.erase(std::remove_if(from.begin(), from.end(),
                                  [&](Shard* shard) {
                                      return std::find(moving.begin(), moving.end(), shard) !=
                                             moving.end();
                                  }),
                   from.end());
        for (Shard* shard : moving) adopt_shard_owner_state(*shard, destination);
        aof_.note_owner_change();
        router_.commit_transfer();
        for (Shard* shard : moving)
            shard_owner_[shard->id()].store(destination, std::memory_order_release);
        invalidate_load_watch(source, destination);
        router_.finish_transfer();
        if (reorder_learn_storage_) reorder_learn_storage_->moved();
        if (wblat_threads_) wblat_threads_[0].routes.value.fetch_add(1, std::memory_order_release);
        for (Shard* shard : moving) shard->note_migration(placement_.domain_of_thread(destination));
        return true;
    }

    bool transfer_shard_quiesced(int32_t shard_id, uint32_t source, uint32_t destination) {
        if (shard_id < 0 || static_cast<uint32_t>(shard_id) >= shards_.size()) return false;
        Shard& shard = *shards_[static_cast<uint32_t>(shard_id)];
        if (source >= threads_.size() || destination >= threads_.size() || source == destination ||
            !live_executor(source) || !live_executor(destination) ||
            worker_of_shard(shard_id) != source || local_access_pending(source))
            return false;
        auto& from = threads_[source]->shards();
        auto& to = threads_[destination]->shards();
        auto found = std::find(from.begin(), from.end(), &shard);
        if (found == from.end() || std::find(to.begin(), to.end(), &shard) != to.end() ||
            to.size() == to.capacity())
            return false;
        if (!router_.begin_transfer(shard.bucket_begin(), shard.bucket_end(), source, destination))
            return false;
        to.push_back(&shard);  // capacity was reserved before PREPARING
        *found = from.back();
        from.pop_back();
        adopt_shard_owner_state(shard, destination);
        aof_.note_owner_change();
        router_.commit_transfer();  // THE single bucket ownership edge
        shard_owner_[shard_id].store(destination, std::memory_order_release);
        invalidate_load_watch(source, destination);
        router_.finish_transfer();
        if (reorder_learn_storage_) reorder_learn_storage_->moved();
        if (wblat_threads_) wblat_threads_[0].routes.value.fetch_add(1, std::memory_order_release);
        shard.note_migration(placement_.domain_of_thread(destination));
        return true;
    }
    bool reserve_shard_capacity(uint32_t tid, uint32_t incoming) {
        if (tid >= nthreads()) return false;
        auto& owned = thread(tid).shards();
        try {
            owned.reserve(owned.size() + incoming);
            return true;
        } catch (...) {
            return false;
        }
    }

    void bind_owner_notify_pending(uint32_t tid, bool* pending) {
        owner_notify_pending_[tid] = pending;
    }

    void adopt_shard_owner_state(Shard& shard, uint32_t destination) {
        // Pending atomic records stop sharing the source executor's per-owner record counter:
        // their new owner's cleanup must never write it (FlatStore::atomic_rehome_owner_refs).
        shard.store().atomic_rehome_owner_refs();
        // A destination may already have cached this version while the source's last
        // pass used the previous one. Configure the incoming store at the ownership
        // edge; an unchanged destination version must never leave it on stale limits.
        // Transfers are serialized by the shape transition, but IO-side tracking/ACL publication
        // may continue while executors are quiesced. The coordinator has its OWN mailbox: neither
        // the writer's mutable committed copy nor the destination's consumer slot is safe here.
        bind_shard_owner_state(shard, destination,
                               live_config_mailboxes_[nthreads()].read(live_config_version_));
    }

    // The half that belongs to the new owner. A handoff runs it on that owner, with the latest
    // committed configuration of its own mailbox: a later publication finds the shard in its list.
    void bind_shard_owner_state(Shard& shard, uint32_t destination,
                                const LiveConfigValues current) {
        const LiveConfigSnapshot& config = current.live;
        adopt_read_local_retire_sink(shard, destination);
        shard.set_zc_min(current.clients.zc_min);
        // The lease travels with the shard: a store that is under the budget already keeps it.
        shard.configure_maxmemory(config.maxmemory != 0, memory_budget_, config.policy,
                                  config.samples);
        shard.set_notify_mask(config.notify_events |
                              (config.tracking_armed ? NOTIFY_TRACKING : 0u) |
                              (config.save_armed ? NOTIFY_SAVE : 0u));
        bool* pending = owner_notify_pending_[destination];
        if (!pending) std::abort();
        shard.bind_notify_pending(pending);
        *pending = true;  // service any output carried with the shard on the first owner pass
    }
    // ---- one shard between two running workers (core/handoff.h) ----
    shard_seal::Word handoff_word() const {
        return shard_seal::Word(handoff_word_.load(std::memory_order_acquire));
    }
    shard_seal::Board& handoff_board() { return *handoff_; }
    const shard_seal::Board& handoff_board() const { return *handoff_; }

    // A worker's own latch, read by the code that starts, posts or maintains. While no handoff is
    // open each costs one load of the line that every pass already reads for the database stage.
    // Once the epoch has ended the route is published, so a latch not yet put down binds nobody.
    bool handoff_sealed(uint32_t tid) const {
        return __builtin_expect(handoff_word().live(), false) && handoff_->desks[tid].latched >= 0;
    }
    // A parked command may not become an operation again on an IO that has stopped dispatch. It
    // keeps its request and its turn, and its IO asks again on every pass.
    bool resume_paused(uint32_t tid) const {
        if (__builtin_expect(handoff_sealed(tid), false)) {
            shard_seal::Stats::note(handoff_->stats.starts_held);
            handoff_held_wait();
            return true;
        }
        return lb_dispatch_paused();
    }
    // A frame or a start that was refused waits for this worker's next pass: about as long as its last one.
    void handoff_held_wait() const {
        if (pull::local)
            shard_seal::Stats::note(handoff_->stats.held_ns,
                                    std::max<uint64_t>(1, pull::local->data().last_pass));
    }
    int32_t handoff_held(uint32_t tid) const {
        return __builtin_expect(handoff_word().live(), false) ? handoff_->desks[tid].held : -1;
    }
    const Shard* handoff_frozen(uint32_t tid) const {
        return __builtin_expect(handoff_word().live(), false) ? handoff_->desks[tid].frozen
                                                              : nullptr;
    }
    // Past the claim nobody can withdraw it. It ends by itself, without waiting for anyone.
    bool handoff_claimed() const {
        const auto stage = handoff_word().stage();
        return stage == shard_seal::Stage::Surrender || stage == shard_seal::Stage::Adopt;
    }

    // The word is published before these look for a sleeper. A worker declares that it sleeps
    // before it looks at the word (arm_blocked), so one of the two always sees the other. The
    // doorbell needs no submission slot and cannot be refused.
    void handoff_wake(uint32_t tid) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        interrupt_parked(tid);
    }
    void handoff_wake_all() {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (uint32_t tid = 0; tid < nthreads(); ++tid) interrupt_parked(tid);
    }

    // What a move has made others wait so far, in ns.
    uint64_t pull_held() const { return handoff_->stats.held_ns.load(std::memory_order_relaxed); }

    // DEBUG HANDOFF and paid pulls share the same refusal and publication edge.
    [[gnu::cold, gnu::noinline]] bool handoff_install(uint64_t sid, uint64_t to, std::string& error,
                                                      const pull::Proposal* paid = nullptr) {
        auto refuse = [&](const char* why) {
            shard_seal::Stats::note(handoff_->stats.refused);
            if (!paid) error = why;
            return false;
        };
        if (sid >= nshards()) return refuse("ERR DEBUG HANDOFF: no such shard");
        if (!live_executor(static_cast<uint32_t>(std::min<uint64_t>(to, UINT32_MAX))))
            return refuse("ERR DEBUG HANDOFF: no such worker");
        {
            std::unique_lock lock(shape_transition_mu_, std::defer_lock);
            if (paid) {
                PullHost host{*this, paid->from};
                if (!lock.try_lock() || !shard_pulls()->current(*paid, host))
                    return refuse("stale pull");
            } else
                lock.lock();
            if (placement_transition_active() || cfgfix_control_busy(*this) ||
                snapshot_.in_progress() || loading() || aof_.holding_replies() ||
                signal_shutdown_pending() || shutting_down().load(std::memory_order_relaxed))
                return refuse("ERR DEBUG HANDOFF: another transition is in progress");
            if (aof_.failed())
                return refuse("ERR DEBUG HANDOFF: the append only file is closed after an error");
            const uint32_t from = worker_of_shard(static_cast<int32_t>(sid));
            if (from == to) return refuse("ERR DEBUG HANDOFF: the worker already owns the shard");
            const auto last = handoff_word();
            if (last.epoch() == shard_seal::Word::kLastEpoch)
                return refuse("ERR DEBUG HANDOFF: no epoch is left");
            // From here every other transition refuses or withdraws this one.
            lb_stage_.store(LbStage::Handoff, std::memory_order_seq_cst);
            lb_epoch_.fetch_add(1, std::memory_order_acq_rel);
            const shard_seal::Word round(last.epoch() + 1, static_cast<uint32_t>(sid), from,
                                         static_cast<uint32_t>(to), shard_seal::Stage::Round);
            if (paid) shard_pulls()->begin(*paid, round.epoch(), pull_held());
            handoff_->open(round, now_ns());
            shard_seal::Stats::note(handoff_->stats.installed);
            handoff_word_.store(round.bits(), std::memory_order_seq_cst);
        }
        handoff_wake_all();
        return true;
    }

    // Everyone but the giver, once per round and once per seal.
    void handoff_answer(uint32_t tid, shard_seal::Word word, uint64_t now) {
        if (handoff_->arrive(tid, word, now, nthreads()) == shard_seal::Board::Arrival::Last)
            handoff_wake(word.from());
    }

    // The giver, when everyone has answered the round and its own log and readers have as well.
    bool handoff_seal(shard_seal::Word round, uint64_t giver_ns, uint64_t now) {
        handoff_->allow(handoff_->measure(giver_ns, round, nthreads()));
        if (!handoff_->turn(round, nthreads())) return false;
        handoff_->round_expired(0);  // everybody answered this one
        handoff_->sealed(now);
        if (!shard_seal::step(handoff_word_, round, shard_seal::Stage::Seal)) return false;
        handoff_wake_all();
        return true;
    }

    // Ends an unclaimed epoch. Any thread may try, and one of them, or the giver's claim, wins.
    bool handoff_lift(shard_seal::Word seen, shard_seal::Lift why, uint64_t now) {
        if (!seen.open() || !shard_seal::step(handoff_word_, seen, shard_seal::Stage::Idle))
            return false;
        auto& stats = handoff_->stats;
        shard_seal::Stats::note(stats.lifted[static_cast<size_t>(why)]);
        const uint64_t sealed = seen.stage() == shard_seal::Stage::Seal
                                    ? handoff_->sealed_ns.load(std::memory_order_relaxed)
                                    : 0;
        if (sealed) {
            const uint64_t lasted = now > sealed ? now - sealed : 0;
            shard_seal::Stats::peak(stats.latch_max_ns, lasted);
            if (why == shard_seal::Lift::Deadline) handoff_->expired(lasted);
        } else if (why == shard_seal::Lift::Deadline) {
            const uint64_t began = handoff_->began_ns.load(std::memory_order_relaxed);
            handoff_->round_expired(now > began ? now - began : 0);
        }
        if (auto* pulls = shard_pulls(); pulls && pulls->paid(seen.epoch())) {
            const auto began = handoff_->began_ns.load(std::memory_order_relaxed);
            if (why == shard_seal::Lift::Deadline)
                lb_policy_->stall.shard_timeouts.fetch_add(1, std::memory_order_relaxed);
            if (pull::local && now >= began) pull::local->refusal(now, now - began, now);
            // A round holds nobody up: only what was sealed is billed.
            pulls->finish(seen.epoch(), false, now, pull_held(), sealed);
        }
        // Nobody else writes this stage while it reads Handoff, and nothing can start before it.
        lb_stage_.store(LbStage::Idle, std::memory_order_release);
        handoff_wake_all();
        return true;
    }

    // A transition that needs the workers, under shape_transition_mu_. False: the shard is
    // claimed. Try again without the lock; the two owners need nothing from the caller.
    bool handoff_withdraw() {
        for (;;) {
            const auto word = handoff_word();
            if (!word.live()) return lb_stage() != LbStage::Handoff;
            if (!word.open()) return false;
            if (handoff_lift(word, shard_seal::Lift::Withdrawn, now_ns())) return true;
        }
    }

    // THE claim, on the giver, between two owner passes, with nothing left of the shard in its
    // queues. Whatever can fail comes before the exchange. After it nothing waits, allocates or
    // takes a lock.
    bool handoff_surrender(shard_seal::Word seal, uint64_t now) {
        const uint32_t sid = seal.shard(), from = seal.from(), to = seal.to();
        Shard& shard = *shards_[sid];
        auto& mine = threads_[from]->shards();
        const auto found = std::find(mine.begin(), mine.end(), &shard);
        if (found == mine.end() || worker_of_shard(static_cast<int32_t>(sid)) != from ||
            !owner_notify_pending_[to] ||
            (shard.store().read_local_enabled() &&
             !threads_[to]->read_local_retire_sink_or_null()) ||
            !router_.begin_transfer(shard.bucket_begin(), shard.bucket_end(), from, to)) {
            handoff_lift(seal, shard_seal::Lift::Room, now);
            return false;
        }
        if (!shard_seal::step(handoff_word_, seal, shard_seal::Stage::Surrender)) {
            router_.cancel_transfer();
            return false;
        }
        handoff_->claimed_ns.store(now, std::memory_order_relaxed);
        shard.store().atomic_rehome_owner_refs();  // writes this worker's record counter
        *found = mine.back();
        mine.pop_back();
        aof_.note_owner_change();
        router_.commit_transfer();
        shard_owner_[sid].store(to, std::memory_order_release);
        lb_epoch_.fetch_add(1, std::memory_order_acq_rel);
        if (fused_drain_budgets_)
            if (auto* account = fused_drain_budgets_[from].load_account()) account->transferred();
        router_.finish_transfer();
        if (reorder_learn_storage_) reorder_learn_storage_->moved();
        if (wblat_threads_) wblat_threads_[0].routes.value.fetch_add(1, std::memory_order_release);
        if (!shard_seal::step(handoff_word_, seal.at(shard_seal::Stage::Surrender),
                              shard_seal::Stage::Adopt))
            std::abort();
        handoff_wake(to);
        return true;
    }

    // The taker, at its control tail. The shard arrives whole and runs nothing before Idle.
    void handoff_adopt(shard_seal::Word word) {
        const uint32_t tid = word.to();
        Shard& shard = *shards_[word.shard()];
        auto& mine = threads_[tid]->shards();
        if (mine.size() == mine.capacity()) std::abort();  // boot reserved room for every shard
        bind_shard_owner_state(shard, tid, live_config_mailboxes_[tid].read(live_config_version_));
        mine.push_back(&shard);
        // Whoever made a key ready since the giver's last look rang the giver or this worker.
        // The mark itself is on the shard; look again now that both have changed.
        if (shard.has_blocking_waiters()) shard.set_blocking_dirty();
        if (fused_drain_budgets_)
            if (auto* account = fused_drain_budgets_[tid].load_account()) account->transferred();
        shard.note_migration(placement_.domain_of_thread(tid));
        const uint64_t now = now_ns();
        auto& stats = handoff_->stats;
        const uint64_t latched = now - handoff_->sealed_ns.load(std::memory_order_relaxed);
        const uint64_t claimed = now - handoff_->claimed_ns.load(std::memory_order_relaxed);
        stats.latch_ns.store(latched, std::memory_order_relaxed);
        stats.claim_ns.store(claimed, std::memory_order_relaxed);
        shard_seal::Stats::peak(stats.latch_max_ns, latched);
        shard_seal::Stats::peak(stats.claim_max_ns, claimed);
        shard_seal::Stats::note(stats.moved);
        handoff_->completed(now);
        if (!shard_seal::step(handoff_word_, word, shard_seal::Stage::Idle)) std::abort();
        if (auto* pulls = shard_pulls()) {
            if (pulls->paid(word.epoch())) {
                lb_bucket_moves_.fetch_add(1, std::memory_order_relaxed);
                if (placement_.domain_of_thread(word.from()) != placement_.domain_of_thread(tid))
                    lb_bucket_cross_domain_moves_.fetch_add(1, std::memory_order_relaxed);
                const auto began = handoff_->began_ns.load(std::memory_order_relaxed);
                if (pull::local && now >= began) pull::local->transfer(now - began, 1);
                pulls->finish(word.epoch(), true, now, pull_held(),
                              handoff_->sealed_ns.load(std::memory_order_relaxed));
            }
        }
        lb_stage_.store(LbStage::Idle, std::memory_order_release);
        handoff_wake_all();
    }

    // Two waits of the giver end on another worker. That worker has answered this very seal, so
    // it reads at least this word afterwards, and the fence orders its progress before the look
    // for a sleeper. The giver declares its sleep before it looks at the progress.
    void handoff_log_taken(uint32_t producer) {
        const auto word = handoff_word();
        if (__builtin_expect(word.open() && word.from() == producer, false))
            handoff_progress(producer, handoff_->stats.log_wakes);
    }
    void handoff_reader_left() {
        const auto word = handoff_word();
        if (__builtin_expect(word.open(), false) &&
            handoff_->reader_wait.load(std::memory_order_seq_cst))
            handoff_progress(word.from(), handoff_->stats.reader_wakes);
    }
    [[gnu::cold, gnu::noinline]] void handoff_progress(uint32_t giver,
                                                       std::atomic<uint64_t>& wakes) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!thread(giver).parked()) return;
        shard_seal::Stats::note(wakes);
        interrupt_parked(giver);
    }
    bool live_executor(uint32_t tid) const {
        if (tid >= nthreads()) return false;
        return placement_.is_executor(tid);
    }
    uint32_t executor_slot(uint32_t thread_id) const {
        // Atomic-group arrays use stable physical thread IDs, including across role changes.
        return thread_id < nthreads() ? thread_id : UINT8_MAX;
    }

    std::atomic<uint64_t>& next_client_id() { return next_client_id_; }
    std::atomic<bool>& shutting_down() { return shutting_down_; }

    uint32_t maxclients() const { return live_maxclients_.load(std::memory_order_relaxed); }
    bool validate_maxclients(uint32_t value, std::string& error) const {
        return validate_maxclients(value, error, cfg_.port);
    }
    [[gnu::cold, gnu::noinline]] bool validate_maxclients(uint32_t value, std::string& error,
                                                          uint16_t candidate_port) const {
        const uint64_t capacity = open_file_client_capacity(value, candidate_port);
        if (value <= capacity) return true;
        error =
            "The operating system is not able to handle the specified number of clients, try with " +
            std::to_string(capacity);
        return false;
    }
    uint64_t descriptors_for(uint32_t clients) const {
        return clients + reserved_file_descriptors();
    }
    void set_maxclients(uint32_t value) {
        live_maxclients_.store(value, std::memory_order_relaxed);
    }
    uint32_t accept_inflight(uint32_t target) const {
        return accept_inflight_ ? accept_inflight_[target].load(std::memory_order_acquire) : 0;
    }
    bool accept_inflight_cas(uint32_t target, uint32_t& expected, uint32_t desired) {
        return accept_inflight_[target].compare_exchange_strong(
            expected, desired, std::memory_order_acq_rel, std::memory_order_acquire);
    }
    void accept_handoff_landed(uint32_t target) {
        if (accept_inflight_ &&
            accept_inflight_[target].fetch_sub(1, std::memory_order_release) == 0)
            std::abort();
    }

    uint64_t live_clients() const { return live_clients_.load(std::memory_order_relaxed); }
    void client_accepted() { live_clients_.fetch_add(1, std::memory_order_relaxed); }
    // Accept admission (Redis: listLength(server.clients) >= maxclients refuses). Every IO
    // thread accepts concurrently, so a separate check and increment can admit more than
    // maxclients. Reserve atomically; the caller releases the slot if admission later fails.
    [[gnu::noinline]] bool client_reserve() {
        uint64_t live = live_clients_.load(std::memory_order_relaxed);
        do {
            if (live >= maxclients()) return false;
        } while (!live_clients_.compare_exchange_weak(live, live + 1, std::memory_order_relaxed));
        return true;
    }
    // A refused admission returns its reservation. Cold: only refusal paths reach it.
    [[gnu::cold, gnu::noinline]] void client_reserve_cancel() { client_released(); }
    int effective_tcp_backlog() const { return effective_tcp_backlog_; }
    void accept_wait(uint32_t tid) { accept_waiters_.publish(tid); }
    void client_released() {
        (void)tomokv_accounting::take_off(live_clients_, 1, "live connections");
        if (__builtin_expect(accept_waiters_.any(), false)) {
            for (unsigned word = 0; word < NotifyMask::kWords; ++word)
                for (auto bits = accept_waiters_.take(word); bits; bits &= bits - 1) {
                    unsigned tid = word * 64 + __builtin_ctzll(bits);
                    idle_stats(tid).descriptor_return.store(true, std::memory_order_seq_cst);
                    interrupt_parked(tid);
                }
        }
    }
    void note_rejected_conn() { rejected_conns_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t rejected_conns() const { return rejected_conns_.load(std::memory_order_relaxed); }

    uint32_t tcp_keepalive() const { return live_tcp_keepalive_.load(std::memory_order_relaxed); }
    void set_tcp_keepalive(uint32_t value) {
        live_tcp_keepalive_.store(value, std::memory_order_relaxed);
    }
    uint32_t timeout() const { return live_timeout_.load(std::memory_order_relaxed); }
    uint32_t configured_hz() const { return client_hz_.configured.load(std::memory_order_relaxed); }
    using DebugSleepWorker = DebugSleepCoordinator<kMaxThreads, Ring::kWaitTimeoutMs>::Worker;
    auto& debug_sleep_coordinator() { return debug_sleep_; }
    // Per-physical-thread evidence; no process-wide command-path counter.
    struct alignas(64) S1aThreadCounters {
        std::array<std::atomic<uint64_t>, 1> values{};
    };
    std::array<S1aThreadCounters, kMaxThreads> s1a_counts_{};
    void s1a_note(uint32_t tid, unsigned kind) {
        s1a_counts_[tid].values[kind].fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t s1a_count(unsigned kind) const {
        uint64_t sum = 0;
        for (const auto& counts : s1a_counts_)
            sum += counts.values[kind].load(std::memory_order_relaxed);
        return sum;
    }
    void debug_sleep_poll(uint32_t tid) {
        if (__builtin_expect(debug_sleep_.pending(), false)) debug_sleep_.park(tid);
    }
    // For whoever waits inside a command, on either side of its worker.
    void debug_sleep_poll() {
        if (const unsigned tid = DebugSleepWorker::here(); tid < kMaxThreads) debug_sleep_poll(tid);
    }
    uint64_t debug_sleep_start(uint64_t us, uint32_t tid) {
        if (signal_shutdown_pending() || shutting_down().load(std::memory_order_relaxed)) return 0;
        const uint64_t ticket = debug_sleep_.start(us);
        if (ticket) {
            // The signal publishes its stop request before interrupting a sleeper. Recheck
            // after start resets the old interrupt latch, closing the signal/start race.
            if (signal_shutdown_pending() || shutting_down().load(std::memory_order_relaxed))
                debug_sleep_.interrupt();
            wake_peers_from(tid, true);
        }
        return ticket;
    }
    bool debug_sleep_complete(uint64_t ticket) { return debug_sleep_.complete(ticket); }
    // Cold control publications that every worker consumes at its next pass (the CONFIG
    // listener rendezvous, CLIENT UNPAUSE): ring every other worker from thread `tid`'s own ring,
    // so a parked one does not sleep to its timeout. Only thread `tid` may call this. `submit`
    // sends at once (a caller about to block); otherwise the caller's next submit carries them.
    void wake_peers_from(uint32_t tid, bool submit) {
        Ring* source = tid < nthreads() ? thread(tid).ring() : nullptr;
        if (!source) return;
        for (uint32_t other = 0; other < nthreads(); ++other)
            thread(other).knock(thread(tid), *source);
        if (submit) source->submit();
    }
    // Beats per second for whoever visits that many clients: an IO worker, its own.
    uint32_t client_hz(uint64_t clients) const { return client_hz_.effective(clients); }
    // INFO `hz`: what Redis, with one thread for all clients, shows for as many.
    uint32_t client_hz() const { return client_hz(live_clients_.load(std::memory_order_relaxed)); }
    void set_hz(uint32_t hz) {
        auto version = begin_live_config_update();
        client_hz_.configured.store(hz, std::memory_order_relaxed);
        end_live_config_update(version);
    }
    void set_dynamic_hz(bool dynamic) {
        auto version = begin_live_config_update();
        client_hz_.dynamic.store(dynamic, std::memory_order_relaxed);
        end_live_config_update(version);
    }
    const std::atomic<uint8_t>* client_obuf_armed_ptr() const { return &client_obuf_armed_; }
    bool client_obuf_armed() const { return client_obuf_armed_.load(std::memory_order_relaxed); }
    bool client_obuf_class_armed(bool subscriber) const {
        return client_obuf_armed_.load(std::memory_order_acquire) & (subscriber ? 2 : 1);
    }
    void set_timeout(uint32_t value) {
        const uint64_t version = begin_live_config_update();
        live_timeout_.store(value, std::memory_order_relaxed);
        refresh_client_output_limits();
        end_live_config_update(version);
    }

    ClientLimitsConfigSnapshot client_limits_snapshot(uint32_t reader_tid) const {
        return live_config_mailboxes_[reader_tid].read(live_config_version_).clients;
    }
    void set_client_output_buffer_limits(const ClientOutputBufferLimits& limits) {
        const uint64_t version = begin_live_config_update();
        store_client_output_buffer_limits(limits);
        refresh_client_output_limits();
        end_live_config_update(version);
    }
    // CLIENT/MONITOR/TRACKING features share one armed word, cached once per IO batch
    // and folded into parse_and_dispatch's notification decision. These features are
    // off by default; zero selects the unarmed IO path without separate feature checks.
    static constexpr uint32_t kClimonMonitor = 1u << 0;   // >=1 MONITOR client exists
    static constexpr uint32_t kClimonTracking = 1u << 1;  // >=1 CLIENT TRACKING client exists
    static constexpr uint32_t kClimonPause = 1u << 2;     // a CLIENT PAUSE deadline is live
    static constexpr uint32_t kClimonReply = 1u << 3;     // >=1 CLIENT REPLY OFF/SKIP client

    uint32_t climon_armed() const {
        return /* TOMO_TOOL_BIND climon_armed_ */ climon_armed_.load(std::memory_order_acquire);
    }

    void climon_monitor_added() {
        const uint64_t version = begin_live_config_update();
        climon_monitors_.fetch_add(1, std::memory_order_relaxed);
        refresh_climon_armed();
        end_live_config_update(version);
    }
    void climon_monitor_removed() {
        const uint64_t version = begin_live_config_update();
        climon_removed(climon_monitors_, "MONITOR connections");
        refresh_climon_armed();
        end_live_config_update(version);
    }
    // These counts switch observation on for all. One that was too low may already have switched
    // it off for a client that relies on it: after an error it stays on.
    static void climon_removed(std::atomic<uint64_t>& count, const char* name) {
        if (!tomokv_accounting::take_off(count, 1, name)) count.store(1, std::memory_order_relaxed);
    }
    uint64_t climon_monitors() const { return climon_monitors_.load(std::memory_order_relaxed); }

    // Tracking arms shard-side write observation, so it publishes through the same mailboxes
    // executors already poll (one version compare per pass when nothing changed).
    void climon_tracking_added() {
        const uint64_t version = begin_live_config_update();
        if (!climon_tracking_.fetch_add(1, std::memory_order_relaxed))
            tracking_since_.store(version + 1, std::memory_order_release);
        refresh_climon_armed();
        end_live_config_update(version);
    }
    void climon_tracking_removed() {
        const uint64_t version = begin_live_config_update();
        climon_removed(climon_tracking_, "tracking connections");
        refresh_climon_armed();
        end_live_config_update(version);
    }
    uint64_t climon_tracking_clients() const {
        return climon_tracking_.load(std::memory_order_relaxed);
    }

    void climon_reply_added() {
        const uint64_t version = begin_live_config_update();
        climon_reply_.fetch_add(1, std::memory_order_relaxed);
        refresh_climon_armed();
        end_live_config_update(version);
    }
    void climon_reply_removed() {
        const uint64_t version = begin_live_config_update();
        climon_removed(climon_reply_, "CLIENT REPLY connections");
        refresh_climon_armed();
        end_live_config_update(version);
    }

    // CLIENT PAUSE: one global deadline, checked per batch by every io owner.
    static constexpr uint8_t kPauseAll = 0;
    static constexpr uint8_t kPauseWrite = 1;
    // PAUSE shares the cold control writer with tracking and the live mailboxes.
    // Only an expired pause or UNPAUSE may weaken ALL. Publish the mode before
    // extending the deadline, which is also the expiry subsystem's clock.
    void climon_set_pause(uint64_t end_ms, uint8_t mode, uint64_t now_ms = now_ns() / 1000000ull) {
        const uint64_t version = begin_live_config_update();
        const auto previous = climon_pause_end_ms_.load(std::memory_order_relaxed);
        if (previous > now_ms && climon_pause_mode_.load(std::memory_order_relaxed) == kPauseAll)
            mode = kPauseAll;
        climon_pause_mode_.store(mode, std::memory_order_relaxed);
        climon_pause_end_ms_.store(std::max(previous, end_ms), std::memory_order_release);
        refresh_climon_armed();
        end_live_config_update(version);
    }
    void climon_clear_pause() {
        const uint64_t version = begin_live_config_update();
        climon_pause_end_ms_.store(0, std::memory_order_release);
        refresh_climon_armed();
        end_live_config_update(version);
    }
    uint64_t climon_pause_end_ms() const {
        return climon_pause_end_ms_.load(std::memory_order_acquire);
    }
    const std::atomic<uint64_t>* climon_pause_clock() const { return &climon_pause_end_ms_; }
    uint8_t climon_pause_mode() const { return climon_pause_mode_.load(std::memory_order_relaxed); }
    void climon_expire_pause(uint64_t now_ms) {
        const uint64_t observed = climon_pause_end_ms();
        if (!observed || now_ms < observed) return;
        const uint64_t version = begin_live_config_update();
        const uint64_t current = climon_pause_end_ms_.load(std::memory_order_relaxed);
        if (current && current <= now_ms) {
            climon_pause_end_ms_.store(0, std::memory_order_release);
            refresh_climon_armed();
        }
        end_live_config_update(version);
    }

    // Which io threads own at least one MONITOR client, and which own at least one tracking
    // client.  Feeds and invalidations post ONLY to the owners in the mask, so a single monitor
    // does not cost one cross-thread message per io thread per command.
    ClimonIoMask climon_monitor_io_mask() const {
        return ClimonIoMask::load(climon_monitor_io_mask_, climon_monitor_io_mask_high_);
    }
    void climon_set_monitor_io(uint32_t io, bool present) {
        ClimonIoMask::set(climon_monitor_io_mask_, climon_monitor_io_mask_high_, io, present);
    }
    ClimonIoMask climon_tracking_io_mask() const {
        return ClimonIoMask::load(climon_tracking_io_mask_, climon_tracking_io_mask_high_);
    }
    void climon_set_tracking_io(uint32_t io, bool present) {
        ClimonIoMask::set(climon_tracking_io_mask_, climon_tracking_io_mask_high_, io, present);
    }

    void climon_note_monitor_line() {
        climon_monitor_lines_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t climon_monitor_lines() const {
        return climon_monitor_lines_.load(std::memory_order_relaxed);
    }
    void climon_note_invalidation(uint64_t n = 1) {
        climon_invalidations_.fetch_add(n, std::memory_order_relaxed);
    }
    uint64_t climon_invalidations() const {
        return climon_invalidations_.load(std::memory_order_relaxed);
    }
    void tracking_forwarded_stale_added(uint64_t n = 1) {
        tracking_forwarded_stale_.fetch_add(n, std::memory_order_relaxed);
    }
    uint64_t tracking_forwarded_stale() const {
        return tracking_forwarded_stale_.load(std::memory_order_relaxed);
    }
    void monitor_forwarded_stale_added(uint64_t n = 1) {
        monitor_forwarded_stale_.fetch_add(n, std::memory_order_relaxed);
    }
    uint64_t monitor_forwarded_stale() const {
        return monitor_forwarded_stale_.load(std::memory_order_relaxed);
    }
    // Out-of-band delivery counters require tests to demonstrate arrival while commands
    // are in flight, where a push frame could otherwise splice into a borrowed reply.
    // segmented counts immediate segment-channel delivery: a genuinely parked blocking
    // head cannot hold the frame for its whole timeout; an existing segment queue also
    // selects this route. deferred counts frames parked behind earlier command replies,
    // including Done-but-unretired replies and partial staging during a drain. A clean
    // reply check without an observed route does not prove this window was exercised.
    void note_oob_frame_segmented() {
        oob_frames_segmented_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t oob_frames_segmented() const {
        return oob_frames_segmented_.load(std::memory_order_relaxed);
    }
    void note_oob_frame_deferred() { oob_frames_deferred_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t oob_frames_deferred() const {
        return oob_frames_deferred_.load(std::memory_order_relaxed);
    }
    // Proof-of-mechanism counter for CLIENT NO-TOUCH: operations that reached an executor with
    // the suppression bit set while maxmemory was enabled. Incremented only inside the
    // maxmemory-enabled arm, so it costs nothing in the default configuration.
    void climon_note_no_touch(uint32_t keys = 1) {
        climon_no_touch_ops_.fetch_add(keys, std::memory_order_relaxed);
    }
    uint64_t climon_no_touch_ops() const {
        return climon_no_touch_ops_.load(std::memory_order_relaxed);
    }
    void climon_note_pause_hold() { climon_pause_holds_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t climon_pause_holds() const {
        return climon_pause_holds_.load(std::memory_order_relaxed);
    }
    void climon_note_tracking_key_delta(int64_t delta) {
        climon_tracking_keys_.fetch_add(static_cast<uint64_t>(delta), std::memory_order_relaxed);
    }
    uint64_t climon_tracking_keys() const {
        return climon_tracking_keys_.load(std::memory_order_relaxed);
    }
    void climon_note_tracking_item_delta(int64_t delta) {
        climon_tracking_items_.fetch_add(static_cast<uint64_t>(delta), std::memory_order_relaxed);
    }
    uint64_t climon_tracking_items() const {
        return climon_tracking_items_.load(std::memory_order_relaxed);
    }
    void climon_note_tracking_prefix_delta(int64_t delta) {
        climon_tracking_prefixes_.fetch_add(static_cast<uint64_t>(delta),
                                            std::memory_order_relaxed);
    }
    uint64_t climon_tracking_prefixes() const {
        return climon_tracking_prefixes_.load(std::memory_order_relaxed);
    }

    void note_client_output_buffer_limit_disconnect() {
        client_output_buffer_limit_disconnections_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t client_output_buffer_limit_disconnections() const {
        return client_output_buffer_limit_disconnections_.load(std::memory_order_relaxed);
    }

    void blocking_client_parked() { blocked_clients_.fetch_add(1, std::memory_order_relaxed); }
    void blocking_client_unparked() { blocked_clients_.fetch_sub(1, std::memory_order_relaxed); }
    uint64_t blocked_clients() const { return blocked_clients_.load(std::memory_order_relaxed); }
    void blocking_waiter_added() { blocking_waiters_.fetch_add(1, std::memory_order_relaxed); }
    void blocking_waiter_removed() { blocking_waiters_.fetch_sub(1, std::memory_order_relaxed); }
    uint64_t blocking_waiters() const { return blocking_waiters_.load(std::memory_order_relaxed); }
    // Another thread made something ready for the blocked clients of a shard (Shard::
    // signal_blocking_ready). It raises the count, and the shard's owner alone writes what it saw.
    struct BlockingSignal {
        std::atomic<uint32_t> raised{0};
        uint32_t seen = 0;
        // Owner-published INFO gauges. The registry and its FIFO are private.
        std::atomic<uint64_t> keys{0}, on_nokey{0};
        // Waits of this shard's keys that have changed (blocking_note), the newest first.
        std::atomic<BlockingKey*> notes{nullptr};
        // A key here can have something for a client that waits at it and has not been asked yet. The owner
        // says so before anybody can see that something, and takes it back when all have been asked. Whoever serves a
        // client at a later one of its keys looks here first (blocking_first_of_all, docs/design/blocking-commands.md).
        std::atomic<bool> owes{false};
        ~BlockingSignal() {
            if (BlockingKey* left = notes.load(std::memory_order_relaxed))
                blocking_notes_left(left);
        }
    };
    const BlockingSignal& blocking_signal(int32_t shard) const { return blocking_signals_[shard]; }
    BlockingSignal& blocking_signal(int32_t shard) { return blocking_signals_[shard]; }

    // The disabled AUTH fast path is one acquire load plus one predicted-not-taken branch in the
    // IO parser. Password bytes remain in the cold CONFIG table; only AUTH and live CONFIG changes
    // ever take its lock.
    static constexpr uint8_t kSecurityAuth = 1u << 0;
    static constexpr uint8_t kSecurityAcl = 1u << 1;
    uint8_t security_flags() const { return security_flags_.load(std::memory_order_acquire); }
    bool requirepass_enabled() const { return (security_flags() & kSecurityAuth) != 0; }
    bool acl_active() const { return (security_flags() & kSecurityAcl) != 0; }
    static void acl_retain_event(const void*);
    static void acl_release_event(const void*);
    void set_auth_config(bool required) {
        const uint64_t write_version = begin_live_config_update();
        uint8_t flags = security_flags_.load(std::memory_order_relaxed);
        flags = required ? static_cast<uint8_t>(flags | kSecurityAuth)
                         : static_cast<uint8_t>(flags & ~kSecurityAuth);
        security_flags_.store(flags, std::memory_order_relaxed);
        end_live_config_update(write_version);
    }
    // Only the ACL registry changes policy. The last broadcast's false
    // observation can predate a later SETUSER, so recompute under the same
    // writer as the registry and publish both security flags together.
    void publish_acl_flags_locked(bool auth) {
        const bool active = acl_active_desired_.load(std::memory_order_relaxed) ||
                            acl_kill_broadcasts_.load(std::memory_order_acquire);
        security_flags_.store((auth ? kSecurityAuth : 0) | (active ? kSecurityAcl : 0),
                              std::memory_order_release);
    }
    void set_acl_policy(bool auth, bool active) {
        const uint64_t version = begin_live_config_update();
        acl_active_desired_.store(active, std::memory_order_release);
        publish_acl_flags_locked(auth);
        end_live_config_update(version);
    }
    void set_acl_active(bool arm) {
        const uint64_t version = begin_live_config_update();
        if (arm) acl_active_desired_.store(true, std::memory_order_release);
        publish_acl_flags_locked(requirepass_enabled());
        end_live_config_update(version);
    }
    void acl_kill_broadcast_started(uint32_t targets) {
        const auto version = begin_live_config_update();
        acl_kill_broadcasts_.fetch_add(targets, std::memory_order_relaxed);
        publish_acl_flags_locked(requirepass_enabled());
        end_live_config_update(version);
    }
    void acl_kill_broadcast_finished() {
        const auto version = begin_live_config_update();
        if (!acl_kill_broadcasts_.fetch_sub(1, std::memory_order_relaxed)) std::abort();
        publish_acl_flags_locked(requirepass_enabled());
        end_live_config_update(version);
    }
    // Asked after the provisional count (atomic_apply_open). That count, this load, the freeze and
    // its scan of the counts are all sequentially consistent: either the freeze is seen here, or its
    // scan sees the count. Nothing is written to the line that every dispatch reads.
    bool apply_open_allowed() const {
        return !(snapshot_atomic_barrier_.load(std::memory_order_seq_cst) & 1);
    }
    uint64_t dispatch_version() const {
        return live_config_version_.load(std::memory_order_acquire);
    }
    uint32_t configured_notify_events() const {
        return live_notify_events_.load(std::memory_order_acquire);
    }
    bool protected_mode() const { return protected_mode_.load(std::memory_order_acquire); }
    void set_protected_mode(bool enabled) {
        protected_mode_.store(enabled, std::memory_order_release);
    }
    bool active_expire_enabled() const {
        return active_expire_enabled_.load(std::memory_order_relaxed);
    }
    void set_active_expire_enabled(bool enabled) {
        active_expire_enabled_.store(enabled, std::memory_order_relaxed);
    }
    void note_auth_failure() { auth_failures_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t auth_failures() const { return auth_failures_.load(std::memory_order_relaxed); }
    void acl_perm_retired() { acl_perm_retired_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t acl_perm_retired_count() const {
        return acl_perm_retired_.load(std::memory_order_relaxed);
    }
    void acl_pubsub_client_killed() {
        acl_pubsub_clients_killed_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t acl_pubsub_clients_killed() const {
        return acl_pubsub_clients_killed_.load(std::memory_order_relaxed);
    }
    void note_rejected_connection() {
        rejected_connections_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t rejected_connections() const {
        return rejected_connections_.load(std::memory_order_relaxed);
    }

    uint64_t atomic_mode_state() const { return atomic_activity_.load(std::memory_order_acquire); }
    bool atomic_enabled() const { return atomic_mode_state() & kAtomicEnabledBit; }
    bool atomic_work_active() const { return (atomic_mode_state() & ~kAtomicEnabledBit) != 0; }
    void set_atomic_enabled(bool enabled) {
        const uint64_t version = begin_live_config_update();
        if (enabled) {
            atomic_activity_.fetch_or(kAtomicEnabledBit, std::memory_order_release);
        } else {
            atomic_activity_.fetch_and(~kAtomicEnabledBit, std::memory_order_release);
        }
        end_live_config_update(version);
    }
    bool atomic_tracking_active() const { return atomic_mode_state() != 0; }
    // Room for one more batch in this worker's window (atomic_admission.h).
    bool atomic_window_room(uint32_t io, std::memory_order order = std::memory_order_relaxed) const {
        const auto& local = thread(io).atomic_admission_state();
        if (!local.keys) return true;
        const uint64_t limit = window_climb_.limit.load(order) + thread(io).window_patience().extra;
        if (local.keys < limit) return true;
        const auto running = standing_[io].running(local.keys, order);
        return !running || running < limit;
    }
    // The bit may also belong to io + 64. Leave it for a barrier or limit change. Only
    // this IO got room, and only the first fragment to give it back needs to tell it.
    void atomic_return_room(uint32_t io, uint64_t receipt, atomic_window::ReturnedRoom& mark,
                            uint32_t caller) {
        if (!mark.give(standing_[io], receipt) || io == caller) return;
        if (atomic_credit_waiters_.load(std::memory_order_seq_cst) & (uint64_t{1} << (io & 63))) {
            auto& self = thread(caller);
            if (auto* mine = self.ring()) thread(io).tell(self, *mine);
        }
    }
    void atomic_reclaim_room(uint32_t io, uint64_t receipt, atomic_window::ReturnedRoom& mark) {
        mark.reclaim(standing_[io], receipt);
    }
    atomic_window::Climb& window_climb() { return window_climb_; }
    const atomic_window::Climb& window_climb() const { return window_climb_; }
    // A turn with one limit is over (Climb): the first worker that comes along adds up what all did.
    [[gnu::cold, gnu::noinline]] void window_turn(uint64_t now, uint32_t io) {
        uint64_t took = 0;  // the quickest: a group that hangs says nothing about the others
        for (uint32_t tid = 0; tid < nthreads(); ++tid)
            if (const uint64_t ns =
                    thread(tid).window_patience().took_ns.load(std::memory_order_relaxed))
                took = took ? std::min(took, ns) : ns;
        if (!took || !window_climb_.try_lock()) return;
        atomic_window::Totals all;
        for (uint32_t tid = 0; tid < nthreads(); ++tid) thread(tid).add_window_totals(all);
        const auto before = window_climb_.limit.load(std::memory_order_relaxed);
        window_climb_.turn(now, all, took, nthreads());
        const bool raised = window_climb_.limit.load(std::memory_order_relaxed) > before;
        window_climb_.unlock();
        if (raised) atomic_credit_doorbell(io);
    }
    // No fresh visit goes ahead of a frame waiting for room. Only reads can use the
    // room while groups are barred, so a line of barred groups gives way to a read.
    bool atomic_window_open(uint32_t io, bool read = false) const {
        const auto& local = thread(io).atomic_admission_state();
        if (local.visit == atomic_window::Visit::Open) return true;
        if (!atomic_window_room(io)) return false;
        return local.turn || !local.queued ||
               (read && !local.queued.reads && group_barred(io));
    }
    // A new group has to wait: for a save's cut, for a strict reader or a FLUSH, or for the log while it holds an
    // owner (AofManager::bars_groups; there `enter` is one that goes).
    bool group_barred(uint32_t io, bool enter = false) const {
        // seq_cst: atomic_credit_wait_arm() re-checks the barrier after publishing its waiter bit.
        return snapshot_atomic_barrier_.load(std::memory_order_seq_cst) ||
               aof_.bars_groups(io, thread(io).sig().iterations, enter);
    }
    bool atomic_can_admit(uint32_t io, bool force = false) const {
        if (group_barred(io)) return false;
        if (!force && !(atomic_mode_state() & kAtomicEnabledBit)) return true;
        return atomic_window_open(io);
    }
    // The same for a turn of the line.
    bool atomic_can_admit_turn(uint32_t io) const {
        return !group_barred(io) && atomic_window_room(io);
    }
    // For an actual line every receipt needs room, even with atomic off. A frame held
    // outside the line (script_window_resume) may only need to recheck its own precondition.
    bool atomic_line_ready(uint32_t io) const {
        const auto& line = thread(io).atomic_admission_state().queued;
        if (line)
            return (line.reads || !group_barred(io)) && atomic_window_room(io, std::memory_order_seq_cst);
        return !group_barred(io) &&
               (!atomic_enabled() || atomic_window_room(io, std::memory_order_seq_cst));
    }
    bool window_waits_for_room(uint32_t io) const {
        const auto& line = thread(io).atomic_admission_state().queued;
        return line.reads || (line.groups && !group_barred(io));
    }
    bool atomic_try_admit(uint32_t owner_io, uint64_t& admission_token, size_t keys,
                          bool force = false, bool read = false) {
        admission_token = 0;
        ThreadCtx& io = thread(owner_io);
        AtomicAdmissionState& local = io.atomic_admission_state();
        if (!read) {
            if (snapshot_atomic_barrier_.load(std::memory_order_acquire)) return false;
            if (!force && !atomic_enabled()) return false;
            if (aof_.bars_groups(owner_io, io.sig().iterations, true)) return false;
        }
        if (!atomic_window_open(owner_io, read)) {
            local.window_stalls.store(local.window_stalls.load(std::memory_order_relaxed) + 1,
                                      std::memory_order_relaxed);
            return false;
        }
        if (read) {
            auto& reads = local.reads;
            reads.store(reads.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        } else {
            // A later barrier is found when the group opens its records (atomic_apply_open).
            const uint32_t active = local.active.load(std::memory_order_relaxed);
            local.active.store(active + 1, std::memory_order_release);
            if (!active) atomic_activity_.fetch_add(1, std::memory_order_release);
            if (!force && !atomic_enabled()) {
                local.active.store(active, std::memory_order_release);
                if (!active) atomic_activity_.fetch_sub(1, std::memory_order_release);
                return false;
            }
            io.note_atomic_group();
        }
        const auto count = static_cast<uint32_t>(std::clamp<size_t>(keys, 1, UINT32_MAX / 4));
        local.keys += count;
        admission_token = count | (read ? atomic_window::Patience::read : 0);
        if (auto& patience = io.window_patience(); !patience.opened_ns)
            admission_token = patience.start(admission_token, now_ns());
        io.note_window_entry(count, local.visit != atomic_window::Visit::Open);
        if (local.visit == atomic_window::Visit::Fresh) local.visit = atomic_window::Visit::Open;
        return true;
    }
    // The window is full and frames wait in its line. True: nothing has come back for so long that one
    // more batch may open (atomic_admission.h, W4). A barrier is no matter of the window.
    [[gnu::cold, gnu::noinline]] bool atomic_window_patience(uint32_t io) {
        const auto& local = thread(io).atomic_admission_state();
        auto& patience = thread(io).window_patience();
        if (!window_waits_for_room(io) || !patience.over(now_ns())) return false;
        const uint64_t limit = window_climb_.limit.load(std::memory_order_relaxed);
        const auto running = standing_[io].running(local.keys);
        patience.extra = running + 1 - std::min(running + 1, limit);
        thread(io).note_window_hung();
        return true;
    }
    // Refused by the window alone: no barrier, and atomic work is on.
    bool atomic_window_full_only(uint32_t io, bool force = false) const {
        return !group_barred(io) && (force || (atomic_mode_state() & kAtomicEnabledBit));
    }
    void set_snapshot_atomic_barrier(bool enabled) {
        if (enabled)
            snapshot_atomic_barrier_.fetch_or(1, std::memory_order_seq_cst);
        else
            snapshot_atomic_barrier_.fetch_and(uint8_t{0xfe}, std::memory_order_seq_cst);
    }
    // BUGS15: both engines. A FLUSH group raises the same count once its arrival or placement is
    // refused by an undecided blind group on a shard (txn_group_arrive/txn_group_ready: under
    // continuous multi-key writes one always was, and FLUSHALL waited until the load stopped), and
    // drops it when it completes or its state is destroyed (flush.inc, txn_group.inc).
    // STRICT11INFO: the census barrier. A claimed whole-scope reader (strict_broad: INFO keyspace,
    // DBSIZE, KEYS, RANDOMKEY, SCAN; attempt >= kReadCollectAttempts) places its whole-shard read
    // claim on an owner only once no other unit's undecided atomic group is linked there
    // (txn_blind_scan). Under continuous multi-key writes one always was: the claims never placed,
    // and the unit's registered cut kept every owner's version list growing.
    // While such a reader waits for its claims, bits 1..7 of snapshot_atomic_barrier_ count it
    // (bit 0 stays the snapshot's): every admission refuses a NEW atomic group exactly as the
    // snapshot barrier does (atomic_try_admit and group_barred test the whole byte; txn_retry_held
    // tests bit 0 only), the admitted groups
    // decide, and the claims place. The reader lowers its count when its last claim is placed, or
    // when it is destroyed first, and rings every IO parked behind the barrier.
    bool census_barrier_raise() {
        uint8_t value = snapshot_atomic_barrier_.load(std::memory_order_relaxed);
        do {
            if ((value >> 1) == 127) return false;  // saturated: this reader waits without a count
        } while (!snapshot_atomic_barrier_.compare_exchange_weak(
            value, static_cast<uint8_t>(value + 2), std::memory_order_seq_cst,
            std::memory_order_relaxed));
        return true;
    }
    // Rings every IO the barrier refused, always: the state that held the count can end on any
    // worker, so the worker is taken from the thread and not from the caller. A thread that is no
    // worker ends such a state only after the workers have stopped.
    void census_barrier_lower() {
        snapshot_atomic_barrier_.fetch_sub(2, std::memory_order_seq_cst);
        if (const ThreadCtx* self = blocking_bound_executor())
            atomic_ring_credit_waiters(self->id());
    }
    // TxnRefusal (multi.h): the keys of claim units that a blind group has refused and that
    // have not placed yet, counted per routing bucket. Bucket kNumBuckets stands for every key: a
    // whole-shard claim. The dispatch of a multi-key write reads the unit count, and the buckets
    // of its keys only while that count is not zero.
    bool txn_units_refused() const {
        return txn_refused_units_.load(std::memory_order_acquire) != 0;
    }
    bool txn_key_refused(uint64_t hash) const {
        return txn_refused_keys_[bucket_of(hash)].load(std::memory_order_relaxed) != 0 ||
               txn_refused_keys_[kNumBuckets].load(std::memory_order_relaxed) != 0;
    }
    // One refused unit joins (by = 1) or leaves (by = -1).
    void txn_count_refused(const std::vector<uint16_t>& buckets, int by) {
        for (const uint16_t bucket : buckets)
            txn_refused_keys_[bucket].fetch_add(static_cast<uint16_t>(by),
                                                std::memory_order_relaxed);
        txn_refused_units_.fetch_add(static_cast<uint32_t>(by), std::memory_order_release);
    }
    // `ran`: its owners had it. Else it was given up before.
    void atomic_retire_group(uint32_t owner_io, uint64_t admission_token, bool ran = true) {
        AtomicAdmissionState& local = thread(owner_io).atomic_admission_state();
        const uint32_t keys = atomic_window::keys_of(admission_token);
        if (!keys || local.keys < keys) std::abort();
        local.keys -= keys;
        if (admission_token & atomic_window::Patience::read) {
            auto& count = local.reads;
            const uint32_t reads = count.load(std::memory_order_relaxed);
            if (!reads) std::abort();
            count.store(reads - 1, std::memory_order_relaxed);
        } else {
            const uint32_t active = local.active.load(std::memory_order_relaxed);
            if (!active) std::abort();
            local.active.store(active - 1, std::memory_order_release);
            if (active == 1) atomic_activity_.fetch_sub(1, std::memory_order_release);
        }
        auto& patience = thread(owner_io).window_patience();
        ++patience.back;
        if (admission_token & atomic_window::Patience::timed) patience.stop(ran, now_ns());
        // What hung is back.
        if (__builtin_expect(patience.extra != 0, false) &&
            standing_[owner_io].running(local.keys) < window_climb_.limit.load(std::memory_order_relaxed))
            patience.extra = 0;
    }
    // A unit that lowers a barrier without a ring of its own is followed by this, from its IO.
    void atomic_credit_doorbell(uint32_t owner_io, Ring* mine = nullptr) {
        if (__builtin_expect(atomic_credit_waiters_.load(std::memory_order_seq_cst) != 0, false))
            atomic_ring_credit_waiters(owner_io, mine);
    }
    // After arm_blocked(). Own completions wake this IO, but a higher limit or the end
    // of a barrier may come from anywhere. Subscribe before the SC recheck of both: either
    // we see the change, or its ringer sees our bit. A stale bit costs one spurious wake.
    [[gnu::cold, gnu::noinline]] bool atomic_credit_wait_arm(uint32_t io) {
        if (atomic_line_ready(io)) return true;
        atomic_credit_waiters_.fetch_or(uint64_t{1} << (io & 63), std::memory_order_seq_cst);
        return atomic_line_ready(io);
    }
    // Wakes every IO waiting for a barrier or more room. Runs on self_tid's own thread (or the snapshot
    // writer's), so the wakes are prepared on that thread's own ring and leave with its next submit.
    // A holder of a claimed bit that is awake needs none: it looks again on its own next pass.
    [[gnu::cold, gnu::noinline]] void atomic_ring_credit_waiters(uint32_t self_tid,
                                                                 Ring* mine = nullptr) {
        ThreadCtx& self = thread(self_tid);
        if (!mine) mine = self.ring();
        if (!mine) return;
        uint64_t bits = atomic_credit_waiters_.exchange(0, std::memory_order_seq_cst);
        for (; bits; bits &= bits - 1)
            for (uint32_t io = static_cast<uint32_t>(__builtin_ctzll(bits)); io < nthreads();
                 io += 64)
                thread(io).tell(self, *mine);
    }
    // A reader must never see a commit ticket before every decision word it names is
    // published. Owners install versions while epoch is zero (undecided/invisible),
    // then committers bracket ticket reservation and decision publication with
    // atomic_commit_inflight_. commit_seq_ alone is not a safe read watermark: a reader
    // straddling reservation/publication could otherwise return two generations.
    // The last committer publishes to atomic_commit_safe_ the drawn sequence it loaded
    // before decrementing the count. Every ticket through that value has stored its
    // epoch, because an unfinished committer would still hold the count up. Readers
    // load the safe watermark once; committers bear the synchronization cost.
    void restore_aof_ticket_floor(uint64_t floor);  // Boot only, before owners run.
#if !TOMO_STRICT_BUILD
    // The watermark moves when no commit is open. Commits that overlap can keep one open for as
    // long as they come. So each committing thread also says, in a line of its own, how many
    // commits it has open and the lowest ticket they can hold. Whoever needs a ticket decided
    // can then ask thread by thread. A commit that begins after the ticket was drawn holds a
    // later one. A thread is therefore waited for at most twice: for the commit it has open, and
    // for one more that still names a lower bound from before.
    struct alignas(64) CommitSlot {
        static constexpr uint32_t kOpenBits = 8;
        std::atomic<uint64_t> word{0};  // lowest ticket << kOpenBits | open commits
    };
    // Slot 0 stays free: to a thread, 0 means that it has none yet (commit_slot).
    static constexpr uint32_t kCommitSlots = 2 * kMaxThreads;

    uint64_t atomic_commit_reserve(uint64_t tickets = 1) {
        if (!tickets) std::abort();
        return atomic_commit_draw(commit_slot(), tickets);
    }

    // Is every ticket up to `ticket` decided, so that a reader can use it as its cut? The
    // watermark says so soon after the last of them closes. A caller that has come back for the
    // same ticket passes `again`, and then does not depend on that.
    bool atomic_commit_decided(uint64_t ticket, bool again) {
        return atomic_commit_safe_.load(std::memory_order_seq_cst) >= ticket ||
               (again && atomic_commit_ask(ticket));
    }
    // One round of asking. True moves the watermark to `ticket`, for every reader.
    bool atomic_commit_ask(uint64_t ticket) {
        // Every thread that drew this ticket or an earlier one had opened its slot before. A
        // ticket nobody has drawn, like the mark of a cancelled unit, is not decided.
        if (ticket > commit_seq_.load(std::memory_order_seq_cst)) return false;
        if (commit_unslotted_.load(std::memory_order_seq_cst)) return false;
        const uint32_t threads =
            std::min(commit_threads_.load(std::memory_order_seq_cst), kCommitSlots);
        for (uint32_t i = 0; i < threads; ++i) {
            const uint64_t word = commit_slots_[i].word.load(std::memory_order_acquire);
            const uint64_t open = word & ((uint64_t{1} << CommitSlot::kOpenBits) - 1);
            if (open && (word >> CommitSlot::kOpenBits) <= ticket) return false;
        }
        uint64_t safe = atomic_commit_safe_.load(std::memory_order_relaxed);
        while (safe < ticket &&
               !atomic_commit_safe_.compare_exchange_weak(safe, ticket, std::memory_order_release,
                                                          std::memory_order_relaxed)) {
        }
        return true;
    }

private:
    CommitSlot* commit_slot() {
        static constinit thread_local uint32_t mine = 0;
        if (__builtin_expect(!mine, false))
            mine = commit_threads_.fetch_add(1, std::memory_order_seq_cst);
        return mine < kCommitSlots ? &commit_slots_[mine] : nullptr;
    }
    uint64_t atomic_commit_draw(CommitSlot* slot, uint64_t tickets) {
        // Before the draw, whose locked instruction makes it visible first.
        if (__builtin_expect(slot != nullptr, true))
            slot->word.store(slot->word.load(std::memory_order_relaxed) + 1,
                             std::memory_order_release);
        else
            commit_unslotted_.fetch_add(1, std::memory_order_seq_cst);
        atomic_commit_inflight_.fetch_add(1, std::memory_order_seq_cst);
        return commit_seq_.fetch_add(tickets, std::memory_order_seq_cst) + 1;
    }
    // The epochs of the commit are stored. `drawn` was read after that, so the next commit in
    // this slot holds a later ticket.
    void commit_close(CommitSlot* slot, uint64_t drawn) {
        if (__builtin_expect(!slot, false)) {
            commit_unslotted_.fetch_sub(1, std::memory_order_seq_cst);
            return;
        }
        const uint64_t word = slot->word.load(std::memory_order_relaxed);
        const bool nested = (word & ((uint64_t{1} << CommitSlot::kOpenBits) - 1)) > 1;
        slot->word.store(nested ? word - 1 : (drawn + 1) << CommitSlot::kOpenBits,
                         std::memory_order_release);
    }

public:
#else
    uint64_t atomic_commit_reserve(uint64_t tickets = 1) {
        order::assert_draw("commit reserve");
        if (!tickets) std::abort();
        CommandClock::drew(tickets);
#ifdef TOMO_ORDER_COUNT_M
        return ord_commit_.reserve(tickets);
#else
        return commit_seq_.fetch_add(tickets, std::memory_order_seq_cst) + 1;
#endif
    }
    // The strict prefix is contiguous: it passes a ticket when those up to it are published.
    bool atomic_commit_decided(uint64_t ticket, bool) const { return atomic_snapshot() >= ticket; }
#endif
    // Returns with the watermark at `ticket` or above. The ticket has been drawn, by a commit that is over.
    // What can hold the watermark below it is commits between their draw and their store, which are a few
    // instructions of other threads and wait for nobody. The caller has no commit open itself.
    void atomic_commit_reach(uint64_t ticket) {
        if (__builtin_expect(atomic_snapshot() >= ticket, true)) return;
        if (ticket > atomic_commit_drawn()) std::abort();
        while (!atomic_commit_decided(ticket, true)) std::this_thread::yield();
    }
#ifdef TOMO_PUBLISHFIX_TEST
    inline static void (*test_after_drawn)(Server&) = nullptr;
#endif
#if TOMO_STRICT_BUILD
    void atomic_commit_publish() = delete;
    void atomic_commit_publish(uint64_t first, uint64_t n = 1) {
        CommandClock::decided(first + n - 1, n);
        if (ord_commit_.publish(first, n))
            strict_iop_.m_advanced(order::current_owner);
        else if (atomic_commit_safe_.load(std::memory_order_relaxed) < first + n - 1)
            atomic_commit_windows_.fetch_add(1, std::memory_order_relaxed);
    }
#else
    void atomic_commit_publish() { atomic_commit_publish_from(commit_slot()); }

private:
    void atomic_commit_publish_from(CommitSlot* slot) {
        // Loaded BEFORE the decrement on purpose: it is the value whose publication the count
        // still proves. Reading it after would let a ticket drawn by a newcomer ride in.
        uint64_t drawn = commit_seq_.load(std::memory_order_seq_cst);
        commit_close(slot, drawn);
#ifdef TOMO_PUBLISHFIX_TEST
        if (test_after_drawn) test_after_drawn(*this);
#endif
        if (atomic_commit_inflight_.fetch_sub(1, std::memory_order_acq_rel) != 1) {
            // Another committer is still between its draw and its store, so the watermark stays
            // where it is and every reader's cut stays below that undecided ticket. Counting it is
            // how the regression battery proves the guarded window actually opened.
            atomic_commit_windows_.fetch_add(1, std::memory_order_relaxed);
            commit_closed();
            return;
        }
        for (;;) {
            uint64_t safe = atomic_commit_safe_.load(std::memory_order_relaxed);
            while (safe < drawn &&
                   !atomic_commit_safe_.compare_exchange_weak(
                       safe, drawn, std::memory_order_release, std::memory_order_relaxed)) {
            }
            // A peer may have drawn after our load and left without publishing while we
            // still held the count. Re-read the sequence BEFORE checking for zero: every
            // ticket through that read has then stored its epoch. A nonzero count hands
            // publication to that holder, whose last decrement runs this same loop.
            const uint64_t newer = commit_seq_.load(std::memory_order_seq_cst);
            if (newer <= drawn || atomic_commit_inflight_.load(std::memory_order_seq_cst) != 0) {
                commit_closed();
                return;
            }
            drawn = newer;
        }
    }
    // Every close can be the one that a ticket waited for (await_commit), whether it moved the watermark
    // or not: who asks commit by commit then finds none that is as old as his ticket.
    void commit_closed() {
        fence_beside_rmw();
        if (__builtin_expect(wait_lines_[CommitLine].any(), false)) ring_line(CommitLine);
    }

public:
#endif
    // A group's decision takes two steps, the draw of its ticket and the store in its decision word, and
    // for the moment between them nobody can see that it has a ticket. So the thread that decides
    // says so in a line of its own, odd inside. Whoever draws a ticket after the group's and then finds
    // that line even has the decision before its eyes: the draws are steps on one word.
    class Deciding {
        std::atomic<uint64_t>* line_ = nullptr;
        void step() {
            line_->store(line_->load(std::memory_order_relaxed) + 1, std::memory_order_release);
        }

    public:
        // A thread that is no worker decides no group.
        explicit Deciding(Server& server) {
            if (const ThreadCtx* self = blocking_bound_executor())
                line_ = &server.deciding_[self->id()].steps;
            if (line_) step();
        }
        ~Deciding() {
            if (line_) step();
        }
        Deciding(const Deciding&) = delete;
        Deciding& operator=(const Deciding&) = delete;
    };
    // The decisions that hold a ticket below one that this thread has just drawn are stored when this
    // returns. It waits for a few instructions of another worker, which wait for nobody.
    void atomic_await_decisions() const {
        for (uint32_t worker = 0; worker < nthreads(); ++worker) {
            const auto& steps = deciding_[worker].steps;
            const uint64_t seen = steps.load(std::memory_order_acquire);
            while ((seen & 1) && steps.load(std::memory_order_acquire) == seen)
                std::this_thread::yield();
        }
    }
    // Reserve consecutive tickets in one commit bracket. The callback must publish every
    // decision word before atomic_commit_publish advances the safe watermark. DEBUG
    // hop delay stalls before the first store (zero in production), widening this closed
    // window for a single ticket or a batch without adding a per-read retry.
    template <typename StoreTickets>
    uint64_t atomic_commit_batch(uint64_t tickets, StoreTickets&& store_tickets) {
        std::optional<Deciding> deciding(std::in_place, *this);
        const uint64_t first = atomic_commit_reserve(tickets);
        const uint32_t stall = debug_hop_delay_.load(std::memory_order_relaxed);
        if (__builtin_expect(stall != 0, false)) debug_stall_us(stall);
        store_tickets(first);
        deciding.reset();
#if TOMO_STRICT_BUILD
        atomic_commit_publish(first, tickets);
#else
        atomic_commit_publish();
#endif
        return first;
    }
    // The whole two-step for a group whose epoch word is `epoch`. `publish_members` lets a
    // composite group install the SAME ticket into additional decision words before the safe
    // watermark moves. Readers therefore still see either all of the ticket or none of it.
    template <typename PublishMembers>
    uint64_t atomic_commit_group(std::atomic<uint64_t>& epoch, PublishMembers&& publish_members) {
        return atomic_commit_batch(1, [&](uint64_t ticket) {
            epoch.store(ticket, std::memory_order_release);
            publish_members(ticket);
        });
    }
    uint64_t atomic_commit_group(std::atomic<uint64_t>& epoch) {
        return atomic_commit_group(epoch, [](uint64_t) {});
    }
    // One word decides the whole unit. `decided` runs in this thread once it has won, before the ticket is
    // published. By then other owners may already act on the decision.
    template <typename Decided>
    uint64_t atomic_commit_group_cas(std::atomic<uint64_t>& epoch, Decided&& decided) {
        std::optional<Deciding> deciding(std::in_place, *this);
        const uint64_t ticket = atomic_commit_reserve();
        const uint32_t stall = debug_hop_delay_.load(std::memory_order_relaxed);
        // The test delay (DEBUG ATOMIC-COMMIT-DELAY) lies half before the decision and half behind it.
        if (__builtin_expect(stall != 0, false)) debug_stall_us(stall - stall / 2);
        uint64_t undecided = 0;
        const bool won =
            epoch.compare_exchange_strong(undecided, ticket, std::memory_order_acq_rel);
        if (__builtin_expect(stall != 0, false)) debug_stall_us(stall / 2);
        if (won) decided();
        deciding.reset();
        // A cancelled attempt still reserved a ticket and opened a bracket.
#if TOMO_STRICT_BUILD
        order::record_current(ticket);
        atomic_commit_publish(ticket);
#else
        atomic_commit_publish();
#endif
        return won ? ticket : 0;
    }
    void note_txn(uint32_t owner, TxnCounter counter, uint64_t count = 1) {
        txn_counters_[owner].values[static_cast<unsigned>(counter)].fetch_add(
            count, std::memory_order_relaxed);
    }
    // For the counters noted on every unit, from the thread that `owner` names and only
    // there: one writer needs no locked addition. A counter is noted in one way throughout.
    void note_txn_own(uint32_t owner, TxnCounter counter, uint64_t count = 1) {
        auto& value = txn_counters_[owner].values[static_cast<unsigned>(counter)];
        value.store(value.load(std::memory_order_relaxed) + count, std::memory_order_relaxed);
    }
    void sample_retention(uint32_t owner, TxnCounter counter, uint64_t bytes) {
        txn_counters_[owner].values[static_cast<unsigned>(counter)].store(
            bytes, std::memory_order_relaxed);
    }
    uint64_t txn_counter(TxnCounter counter) const {
        uint64_t total = 0;
        const bool retention_gauge =
            counter == TxnCounter::RetainedExecBytes || counter == TxnCounter::RetainedReplyBytes;
        for (uint32_t owner = 0; owner < nthreads(); ++owner) {
            // Only include current client owners in the retention gauge.
            if (retention_gauge && !serves_clients(owner)) continue;
            total += txn_counters_[owner].values[static_cast<unsigned>(counter)].load(
                std::memory_order_relaxed);
        }
        return total;
    }
    void set_debug_exec_poll(bool value) {
        for (uint32_t owner = 0; owner < nthreads(); ++owner)
            exec_poll_counters_[owner].enabled.store(value, std::memory_order_relaxed);
    }
    bool debug_exec_poll(uint32_t owner) const {
        return exec_poll_counters_[owner].enabled.load(std::memory_order_relaxed);
    }
    ExecPollCounters& exec_poll_counters(uint32_t owner) { return exec_poll_counters_[owner]; }
    const ExecPollCounters& exec_poll_counters(uint32_t owner) const {
        return exec_poll_counters_[owner];
    }
    TxnRetryLine& txn_retry_line(int32_t shard) { return txn_retry_lines_[shard]; }
    TxnLineEvents& txn_line_events(uint32_t owner) { return txn_line_events_[owner]; }
    MultiRetryLane& multi_retry_lane(uint32_t io) { return multi_retry_lanes_[io]; }
    // Worker tid alone owns its completion-notice retry vector. For a full EX-to-IO
    // channel without a ready-mask slot, keep retire_queued claimed so the Client can
    // be neither released nor migrated, and repost on later owner passes counted as
    // work. Allocation failure publishes an explicit recovery event.
    std::vector<Client*>& notify_retries(uint32_t tid) { return notify_retries_[tid]; }
    void defer_completion_notice(uint32_t tid, Client* client) {
        try {
            notify_retries_[tid].push_back(client);
        } catch (const std::bad_alloc&) {
            const auto io = client->ifid_thread();
            auto& groups = wblat_threads_[io];
            client->retire_queued().exchange(false, std::memory_order_acq_rel);
            // As in collect_retire_work: a producer refused by the old claim relies on this notice.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            // Do not touch client after dropping its lifetime claim. The IO
            // sidecar belongs to the physical thread and survives migration.
            // Boot allocates one group per physical thread before workers can post.
            groups.routes.missed_notice.store(true, std::memory_order_seq_cst);
            if (auto* producer = thread(tid).ring()) thread(io).tell(thread(tid), *producer);
        }
    }
    bool txn_retry_held(const void* = nullptr) const {
        return snapshot_atomic_barrier_.load(std::memory_order_acquire) & 1;
    }
    uint32_t take_debug_txn_place_defer() {
        return debug_txn_place_defer_.exchange(0, std::memory_order_relaxed);
    }
    void set_debug_txn_place_defer(uint32_t delay) {
        debug_txn_place_defer_.store(delay, std::memory_order_relaxed);
    }
    uint32_t take_debug_blocking_register_defer() {
        return debug_blocking_register_defer_.exchange(0, std::memory_order_relaxed);
    }
    void set_debug_blocking_register_defer(uint32_t delay) {
        debug_blocking_register_defer_.store(delay, std::memory_order_relaxed);
    }
    // Same-owner tickets (a localfast plain version, FLUSH's logical clear) have no window: the
    // shard that draws them installs their records before it yields, and no other task may touch
    // that shard in between. They still travel through the bracket so the watermark can never
    // regress behind them.
    uint64_t atomic_commit() {
        const uint64_t ticket = atomic_commit_reserve();
#if TOMO_STRICT_BUILD
        order::record_current(ticket);
        atomic_commit_publish(ticket);
#else
        atomic_commit_publish();
#endif
        return ticket;
    }
#if TOMO_STRICT_BUILD
    void ord_configure(unsigned nthreads);
    void ord_poll(unsigned owner) { strict_iop_.poll(owner, atomic_commit_safe_); }
    bool ord_prepare_park(unsigned owner) {
        return strict_iop_.prepare_park(owner, atomic_commit_safe_);
    }
    bool strict_m_wait(unsigned owner, uint64_t target) {
        return strict_iop_.m_waiters().arm(owner, target, atomic_commit_safe_);
    }
    void strict_m_hold(bool on) { strict_iop_.hold_m(on, ord_commit_, order::current_owner); }
    order::Iop& strict_iop() { return strict_iop_; }
    const order::Iop& strict_iop() const { return strict_iop_; }
    uint64_t order_commit_overflows() const { return ord_commit_.overflows.load(); }
#endif
    uint64_t atomic_snapshot() const { return atomic_commit_safe_.load(std::memory_order_seq_cst); }
    // A cross-owner script runs on private copies: staged values, a workbench, its results. All
    // running scripts share what physical memory leaves beside the dataset and the libraries.
    uint64_t script_crossshard_max_bytes() const;
    // Takes room there before a copy is made. The script returns it when it retires.
    bool script_copy_reserve(uint64_t bytes);
    void script_copy_release(uint64_t bytes) {
        script_copy_bytes_.fetch_sub(bytes, std::memory_order_relaxed);
    }
    uint64_t script_copy_bytes() const {
        return script_copy_bytes_.load(std::memory_order_relaxed);
    }
    // One script's workbench is a private keyspace. It may hold what the server's own may: the
    // live maxmemory, or what the dataset holds already if that is more. `wanted` beyond the
    // last sample of the dataset measures it anew.
    uint64_t script_crossshard_workbench_bytes(uint64_t wanted);
    void note_dataset_bytes(uint64_t bytes) {
        dataset_bytes_.store(bytes, std::memory_order_relaxed);
    }
    void note_script_stage_owner(uint64_t bytes) {
        script_stage_owner_tasks_.fetch_add(1, std::memory_order_relaxed);
        script_staged_bytes_total_.fetch_add(bytes, std::memory_order_relaxed);
    }
    // Owner-local queue observation, armed only by SCRIPT-ESCALATE-FORCE.
    // This is a simultaneous waiter count, not a count of placement polls.
    void note_script_waiters(uint32_t count) {
        auto old = script_waiters_peak_.load(std::memory_order_relaxed);
        while (old < count &&
               !script_waiters_peak_.compare_exchange_weak(old, count, std::memory_order_relaxed)) {
        }
    }
    uint64_t script_waiters_peak() const { return script_waiters_peak_.load(); }
    void set_debug_script_stage_watch(uint64_t client) {
        debug_script_stage_watch_.store(client);
        debug_script_stage_watch_tasks_.store(0);
    }
    void note_debug_script_stage_watch(uint64_t client) {
        if (debug_script_stage_watch_.load(std::memory_order_relaxed) == client)
            debug_script_stage_watch_tasks_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t debug_script_stage_watch_tasks() const {
        return debug_script_stage_watch_tasks_.load();
    }
    void note_script_run() { script_run_attempts_.fetch_add(1, std::memory_order_relaxed); }
    void note_script_validate_owner() {
        script_validate_owner_tasks_.fetch_add(1, std::memory_order_relaxed);
    }
    void note_script_apply_owner() {
        script_apply_owner_tasks_.fetch_add(1, std::memory_order_relaxed);
    }
    void note_script_activation() {
        script_crossshard_activations_.fetch_add(1, std::memory_order_relaxed);
    }
    void note_script_group_commit() {
        script_group_commits_.fetch_add(1, std::memory_order_relaxed);
    }
    void note_script_retry() { script_group_occ_retries_.fetch_add(1, std::memory_order_relaxed); }
    void note_script_giveup() { script_group_occ_giveups_.fetch_add(1, std::memory_order_relaxed); }
    // THE TWO COUNTERS THAT MAKE SORT's BY/GET DEREFERENCE FALSIFIABLE.  A battery that only
    // compares replies cannot tell a dereference that RAN from one whose patterns happened to
    // resolve to nothing, and cannot tell a refusal that FIRED from a command that failed earlier
    // for an unrelated reason.  lookups counts one per derived key actually read; refusals counts
    // one per BY/GET rejected by the single-owner admission rule.  Each is the other's control.
    void note_sort_deref_lookup() { sort_deref_lookups_.fetch_add(1, std::memory_order_relaxed); }
    void note_sort_deref_refusal() { sort_deref_refusals_.fetch_add(1, std::memory_order_relaxed); }
    // One per BY/GET SORT finished inside a phase-one owner task, i.e. one per general SORT that
    // took the cross-shard engine rather than localfast. Without it a green battery cannot tell
    // which of the two arms it actually exercised.
    void note_sort_scatter_general() {
        sort_scatter_general_.fetch_add(1, std::memory_order_relaxed);
    }
    // MUST STAY ZERO. One per dereference that would have read a shard this executor does not own
    // -- structurally unreachable, because the parse-time admission rule refuses those patterns.
    // A non-zero reading means the admission rule and the executor map disagree.
    void note_sort_deref_escape() { sort_deref_escapes_.fetch_add(1, std::memory_order_relaxed); }
    void note_script_window_refusal() {
        script_crossshard_window_refusals_.fetch_add(1, std::memory_order_relaxed);
    }
    void note_script_window_wait() {
        script_crossshard_window_waits_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t script_crossshard_window_waits() const {
        return script_crossshard_window_waits_.load();
    }
    void note_script_escalation() { script_escalations_.fetch_add(1, std::memory_order_relaxed); }
    void note_script_escalated_commit() {
        script_escalated_commits_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t script_escalations() const { return script_escalations_.load(); }
    uint64_t script_escalated_commits() const { return script_escalated_commits_.load(); }
    void set_debug_script_apply_defer(uint32_t us) { debug_script_apply_defer_.store(us); }
    uint32_t debug_script_apply_defer() const { return debug_script_apply_defer_.load(); }
    IdleDeadlines& idle_deadlines(uint32_t tid) { return idle_deadlines_[tid]; }
    void interrupt_parked(uint32_t tid) {
        auto& worker = thread(tid);
        if (worker.parked())
            if (Ring* ring = worker.ring()) ring->interrupt();
    }
    bool arm_idle_deadline(uint32_t tid, IdleDeadlines::Source source, uint64_t generation,
                           uint64_t ns, IdleDeadlines::Service service, void* context) {
        return idle_deadlines(tid).arm(source, generation, ns, service, context,
                                       [&] { interrupt_parked(tid); });
    }
    IdleStats& idle_stats(uint32_t tid) { return idle_stats_[tid]; }
    // Parked, and not awake under a check of its last sleep, during which it stays marked as parked
    // (IdleStats::Audit). For whoever acts for a sleeper and not only rings it.
    bool asleep(uint32_t tid) const {
        return idle_stats_[tid].audit.load(std::memory_order_seq_cst) == IdleStats::Off &&
               thread(tid).parked();
    }
    // Asked by an owner that keeps old versions (ExLoop::version_room).
    MemoryLeft& memory_left() { return memory_left_; }
    // Versions at `worker` have used up the memory that was left for them: new writes over several keys
    // wait, behind the barrier of a FLUSH if they are groups, until no read point is at or below `until`.
    // The caller looks at the floors once more after this. Whoever lifts its floor from `until` or below
    // rings it, so one of the two sees the end. False: no place in the barrier's count, it asks again.
    // The highest `until` stands for all who wait. It is never taken back: the floors of later reads lie
    // above it anyway.
    bool version_room_full(uint32_t worker, uint64_t until) {
        if (!census_barrier_raise()) return false;
        version_rooms_[worker >> 6].fetch_or(uint64_t{1} << (worker & 63),
                                             std::memory_order_seq_cst);
        name_read_floor(until);
        version_waits_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    void name_read_floor(uint64_t until) {
        uint64_t named = version_room_until_.load(std::memory_order_seq_cst);
        while (named < until && !version_room_until_.compare_exchange_weak(
                                    named, until, std::memory_order_seq_cst)) {
        }
    }
    void version_room_free(uint32_t worker) {
        version_rooms_[worker >> 6].fetch_and(~(uint64_t{1} << (worker & 63)),
                                              std::memory_order_seq_cst);
        census_barrier_lower();
    }
    [[gnu::cold, gnu::noinline]] void ring_version_rooms(uint32_t caller) {
        wait_lines_[FloorLine].take([&](uint32_t owner) { ring_owner(caller, owner); });
        for (uint32_t word = 0; word < 2; ++word)
            for (uint64_t left = version_rooms_[word].load(std::memory_order_seq_cst); left;
                 left &= left - 1)
                ring_owner(caller, word * 64 + static_cast<uint32_t>(std::countr_zero(left)));
    }
    // For a write over several keys of one shard, which is no group.
    bool version_rooms_full() const {
        return version_rooms_[0].load(std::memory_order_relaxed) |
               version_rooms_[1].load(std::memory_order_relaxed);
    }
    uint64_t version_waits() const { return version_waits_.load(std::memory_order_relaxed); }
    StepSleepers& step_sleepers() { return *step_sleepers_; }
    enum LineOf : uint32_t { CommitLine, FloorLine, Lines };
    [[gnu::cold, gnu::noinline]] void ring_line(LineOf which) {
        const ThreadCtx* self =
            blocking_bound_executor();  // whoever closes a commit or a read is a worker
        if (self) wait_lines_[which].take([&](uint32_t owner) { ring_owner(self->id(), owner); });
    }
    // The task that is looked at has to wait until every ticket up to `ticket` is decided. True: it is by
    // now. The commit that holds it back rings: strict order rings those who wait for its prefix.
    bool await_commit(uint64_t ticket) {
        step_wait_known = true;
        if (!step_look_last) return false;
        const uint32_t self = blocking_bound_executor()->id();
#if TOMO_STRICT_BUILD
        return !strict_m_wait(self, ticket);
#else
        wait_lines_[CommitLine].enter(self);
        return atomic_commit_decided(ticket, true);
#endif
    }
    // The same until every read point at or below `until` has ended. Whoever lifts its floor past it rings.
    bool await_read_floor(uint64_t until) {
        step_wait_known = true;
        if (!step_look_last) return false;
        wait_lines_[FloorLine].enter(blocking_bound_executor()->id());
        name_read_floor(until);
        return atomic_read_floor() > until;
    }
    void ring_owner(uint32_t caller, uint32_t owner) {
        (void)thread(owner).raise<Door::Owner>(thread(caller));
    }
    // `caller` has taken a step of a unit, and `owners` are the workers where a task can wait for it.
    [[gnu::cold, gnu::noinline]] void ring_step_sleepers(uint32_t caller,
                                                         const uint64_t (&owners)[2]) {
        for (uint32_t word = 0; word < 2; ++word)
            for (uint64_t left =
                     owners[word] & step_sleepers_->bits[word].load(std::memory_order_relaxed);
                 left; left &= left - 1) {
                const uint32_t owner = word * 64 + static_cast<uint32_t>(std::countr_zero(left));
                if (owner != caller && owner < nthreads()) ring_owner(caller, owner);
            }
    }
    void note_unit_history_keys(int owner, uint64_t count) {
        unit_history_keys_[owner].value.fetch_add(count, std::memory_order_relaxed);
    }
    uint64_t unit_history_keys() const {
        uint64_t total = 0;
        for (const auto& counter : unit_history_keys_)
            total += counter.value.load(std::memory_order_relaxed);
        return total;
    }
    uint64_t script_wave_stat(bool arena) const {
        uint64_t total = 0;
        for (const auto& lane : script_claim_first_)
            total += (arena ? lane.wave_arenas : lane.wave_inline_runs).load();
        return total;
    }
    // INFO only reads the per-thread atomics.
    struct alignas(64) ScriptClaimFirstLane {
        struct Hint {
            uint64_t identity = 0;
            bool wrote = true;
            bool valid = false;
        };
        std::array<Hint, 64> hints{};  // fixed storage, accessed only by this IO
        std::atomic<uint64_t> starts{0}, commits{0}, readonly_uses{0};
        uint64_t reserved{};
        std::atomic<uint64_t> wave_inline_runs{0}, wave_arenas{0};
    };
    ScriptClaimFirstLane& script_claim_first_lane(uint32_t io) { return script_claim_first_[io]; }
    uint64_t script_claim_first_stat(unsigned which) const {
        uint64_t total = 0;
        for (const auto& lane : script_claim_first_)
            total += (which == 0   ? lane.starts
                      : which == 1 ? lane.commits
                                   : lane.readonly_uses)
                         .load(std::memory_order_relaxed);
        return total;
    }
    enum class ExecOnewaveCounter : unsigned { Invocations, BlindRestarts, Wounds, Count };
    struct alignas(64) ExecOnewaveLane {
        std::atomic<uint64_t> counters[static_cast<unsigned>(ExecOnewaveCounter::Count)]{};
    };
    void note_exec_onewave(uint32_t tid, ExecOnewaveCounter counter) {
        auto& value = exec_onewave_[tid].counters[static_cast<unsigned>(counter)];
        value.store(value.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    uint64_t exec_onewave_stat(ExecOnewaveCounter counter) const {
        // Reuse the existing wound accounting: split keeps the candidate hot path.
        // This field now includes all EXEC victims, including read-only units.
        if (counter == ExecOnewaveCounter::Wounds) return txn_counter(TxnCounter::Wounds);
        uint64_t total = 0;
        for (const auto& lane : exec_onewave_)
            total += lane.counters[static_cast<unsigned>(counter)].load(std::memory_order_relaxed);
        return total;
    }
    enum class ScriptOnewaveCounter : unsigned {
        Place,
        ArrivalParks,
        WaitPolls,
        BlindRestarts,
        Wounds,
        Count
    };
    struct alignas(64) ScriptOnewaveLane {
        std::atomic<uint64_t> counters[static_cast<unsigned>(ScriptOnewaveCounter::Count)]{};
    };
    void note_script_onewave(uint32_t tid, ScriptOnewaveCounter counter) {
        script_onewave_[tid].counters[static_cast<unsigned>(counter)].fetch_add(
            1, std::memory_order_relaxed);
    }
    uint64_t script_onewave_stat(ScriptOnewaveCounter counter) const {
        uint64_t total = 0;
        for (const auto& lane : script_onewave_)
            total += lane.counters[static_cast<unsigned>(counter)].load(std::memory_order_relaxed);
        return total;
    }
    void set_debug_script_escalate_force(bool force) { debug_script_escalate_force_.store(force); }
    bool debug_script_escalate_force() const { return debug_script_escalate_force_.load(); }
    void note_script_abort_oom() {
        script_group_aborts_oom_.fetch_add(1, std::memory_order_relaxed);
    }
    // Reservation instrumentation distinguishes actual key arming from merely running
    // PIN phases: a phase with no reservations could miss a competing write.
    // script_keys_armed counts declared keys per owner PIN; script_keys_released counts
    // UNPIN, and their difference must be zero at rest. script_write_tickets_forced
    // counts plain writes that materialize MVCC versions because of a reserved key.
    // Tests require that last path to show reservations affect conflicting writes.
    void note_script_key_armed() { script_keys_armed_.fetch_add(1, std::memory_order_relaxed); }
    void note_script_key_released() {
        script_keys_released_.fetch_add(1, std::memory_order_release);
    }
    void note_script_forced_write() {
        script_write_tickets_forced_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t script_keys_armed() const { return script_keys_armed_.load(); }
    uint64_t script_keys_released() const { return script_keys_released_.load(); }
    uint64_t script_intents_live() const {
        // Acquire completions first. Every observed release follows its PIN.
        // PINs during collection may overstate the live count by that interval.
        const auto released = script_keys_released_.load(std::memory_order_acquire);
        return script_keys_armed_.load(std::memory_order_acquire) - released;
    }
    uint64_t script_write_tickets_forced() const { return script_write_tickets_forced_.load(); }
    uint64_t script_stage_owner_tasks() const { return script_stage_owner_tasks_.load(); }
    uint64_t script_run_attempts() const { return script_run_attempts_.load(); }
    uint64_t script_validate_owner_tasks() const { return script_validate_owner_tasks_.load(); }
    uint64_t script_apply_owner_tasks() const { return script_apply_owner_tasks_.load(); }
    uint64_t script_crossshard_activations() const { return script_crossshard_activations_.load(); }
    uint64_t script_group_commits() const { return script_group_commits_.load(); }
    uint64_t script_group_occ_retries() const { return script_group_occ_retries_.load(); }
    uint64_t script_group_occ_giveups() const { return script_group_occ_giveups_.load(); }
    uint64_t script_staged_bytes_total() const { return script_staged_bytes_total_.load(); }
    uint64_t script_crossshard_window_refusals() const {
        return script_crossshard_window_refusals_.load();
    }
    uint64_t script_group_aborts_oom() const { return script_group_aborts_oom_.load(); }
    uint64_t sort_deref_lookups() const { return sort_deref_lookups_.load(); }
    uint64_t sort_deref_refusals() const { return sort_deref_refusals_.load(); }
    uint64_t sort_scatter_general() const { return sort_scatter_general_.load(); }
    uint64_t sort_deref_escapes() const { return sort_deref_escapes_.load(); }
    bool script_intents_active() const {
        return script_intent_owners_.load(std::memory_order_acquire) != 0;
    }
    // The raw drawn sequence. NOT a read cut: it may already name a group whose epoch word still
    // reads zero. Only the instrumentation compares the two.
    uint64_t atomic_commit_drawn() const { return commit_seq_.load(std::memory_order_seq_cst); }
    void publish_atomic_read_floor(uint32_t thread, uint64_t floor) {
        auto& slot = atomic_read_floors_[thread];
        const uint64_t before = slot.load(std::memory_order_relaxed);
        slot.store(floor, std::memory_order_seq_cst);
        // Some wait until all reads up to a point have ended, each for a point of its own (version_room_full,
        // await_read_floor). `until` is the highest. This step can be the last that one of the others needs,
        // so every step rings that begins at `until` or below.
        const uint64_t until = version_room_until_.load(std::memory_order_seq_cst);
        if (__builtin_expect(before <= until && floor > before, false)) ring_version_rooms(thread);
    }
#if TOMO_STRICT_BUILD
    // POOL20 (xshard.h): the IO thread's list of pools holding a finite floor, and the value it last
    // stored in its slot. IO thread `thread` only (ScatterArenaPool::publish_snapshot_floor).
    ScatterArenaPool*& strict_floor_pools(uint32_t thread) {
        return strict_floor_io_[thread].pools;
    }
    uint64_t& strict_floor_slot(uint32_t thread) { return strict_floor_io_[thread].slot; }
#endif
    void note_atomic_snapshot_complete(uint32_t thread) {
        atomic_snapshot_completions_[thread].fetch_add(1, std::memory_order_release);
    }
    uint64_t atomic_snapshot_completions(uint32_t thread) const {
        return atomic_snapshot_completions_[thread].load(std::memory_order_acquire);
    }
    [[gnu::always_inline]] uint64_t atomic_read_floor() const {
        // Lifetime invariant: promotion frees only versions whose tickets are strictly below this
        // minimum and no newer than its pre-floor commit cutoff. Readers publish the successor of
        // their inclusive cut, so the winner at that cut is eligible to become the sole physical
        // representation. Snapshot registration publishes then confirms commit_seq; these
        // seq_cst operations ensure a cleanup that missed the
        // publication has an older cutoff. Thus no active IO snapshot can later dereference a
        // freed loser. UINT64_MAX means no registered reader constrains the floor.
        uint64_t floor = UINT64_MAX;
        // Only IO threads register read cuts. Executor slots are initialized to MAX and never
        // publish, so scanning them merely repeats work in every owner cleanup pass.
        for (uint32_t i : placement_.ifid_threads())
            floor = std::min(floor, atomic_read_floors_[i].load(std::memory_order_seq_cst));
        return floor;
    }
    // The worker's cleanup walk alone may reuse a certified bound.
    // Waits and wakes still take the full atomic_read_floor above.
    uint64_t owner_cleanup_floor(uint32_t worker, uint64_t cutoff) {
        return fused_drain_budget(worker).cleanup_floor.sample(
            cutoff, placement_.ifid_threads(), atomic_read_floors_);
    }
    ShardReadFloors& shard_floors() { return shard_floors_; }
    uint64_t cleanup_floor(uint32_t sid, uint64_t sampled) const {
        if (sampled == UINT64_MAX || !shard_floors_.allocated()) return sampled;
        // The caller has already taken its commit cutoff. Re-sampling after
        // it is safe by the same registration/confirmation handshake.
        uint64_t floor = UINT64_MAX;
        for (uint32_t io : placement_.ifid_threads()) {
            const auto* row = shard_floors_.row(io);
            const auto value =
                row && row->active.load() ? row->floor[sid].load() : atomic_read_floors_[io].load();
            floor = std::min(floor, value);
        }
        return floor;
    }
    uint64_t atomic_groups() const {
        uint64_t groups = 0;
        for (uint32_t io : placement_.ifid_threads()) groups += thread(io).atomic_groups();
        return groups;
    }
    // Groups admitted and not yet retired, all workers. Each counts its own.
    uint64_t atomic_inflight(uint64_t enough = UINT64_MAX) const {
        uint64_t groups = 0;
        for (uint32_t tid = 0; tid < nthreads() && groups < enough; ++tid)
            groups += thread(tid).atomic_admission_state().active.load(std::memory_order_acquire);
        return groups;
    }
    // Count groups whose records are only partly installed, the window a snapshot
    // cut must drain. atomic_inflight instead lasts until reply retirement on IO; a
    // blocking SAVE occupies that loop and cannot wait for its own reply retirement.
    // Group dispatch reserves every participating channel before posting indivisibly.
    // The apply window closes on owner completion or synchronous pre-dispatch teardown,
    // so it does not depend on a thread blocked serving the snapshot.
    uint64_t atomic_apply_inflight() const {
        uint64_t closed = 0;
        uint64_t opened = 0;
        // CLOSES FIRST, in a distinct whole pass.  If this scan observes a close, that close
        // acquired the group's published open flag, so the later load of its opening counter
        // cannot miss the matching open.  A close racing after this first pass only makes the
        // answer conservatively high.
        for (uint32_t tid = 0; tid < nthreads(); tid++)
            closed += atomic_apply_slots_[tid].closed.load(std::memory_order_acquire);
        for (uint32_t tid = 0; tid < nthreads(); tid++)
            opened += atomic_apply_slots_[tid].opened.load(std::memory_order_seq_cst);
        if (closed > opened) std::abort();
        return opened - closed;
    }
    void atomic_apply_open(uint32_t tid, std::atomic<bool>& flag) {
        if (tid >= nthreads()) std::abort();
        // Publish the counter before making the close claim available to another thread.
        atomic_apply_slots_[tid].opened.fetch_add(1, std::memory_order_seq_cst);
        flag.store(true, std::memory_order_release);
    }
    // Idempotent by construction: whichever of the two ends reaches the group first closes it.
    [[gnu::always_inline]] void atomic_apply_close(uint32_t tid, std::atomic<bool>& flag) {
        if (tid >= nthreads()) std::abort();
        if (__builtin_expect(!flag.load(std::memory_order_acquire), true)) return;
        if (flag.exchange(false, std::memory_order_acq_rel))
            atomic_apply_slots_[tid].closed.fetch_add(1, std::memory_order_release);
    }
    void note_atomic_cut_window_refusal() {
        atomic_cut_window_refusals_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t atomic_cut_window_refusals() const {
        return atomic_cut_window_refusals_.load(std::memory_order_relaxed);
    }
    uint64_t atomic_window_stalls() const {
        uint64_t total = 0;
        for (uint32_t tid = 0; tid < nthreads(); ++tid)
            total +=
                thread(tid).atomic_admission_state().window_stalls.load(std::memory_order_relaxed);
        return total;
    }
    // Connections that joined an IO's capacity FIFO (a frame refused by a full window or a full
    // owner inbox; IoLoop::capacity_wait_join).
    uint64_t io_capacity_waits() const {
        uint64_t total = 0;
        for (uint32_t tid = 0; tid < nthreads(); ++tid)
            total +=
                thread(tid).capacity_waits().load(std::memory_order_relaxed);
        return total;
    }
    // TEST HOOK (DEBUG ATOMIC-DIRECT-DEFER). Number of extra owner passes a cross-shard RENAME's
    // destination task is held after its source hop is ready. Zero in production; its only reader
    // is xshard_prepare()'s already-cold direct-RENAME arm, so the disabled cost is nothing on any
    // other command. It widens -- deterministically -- the window in which a younger whole-owner
    // walker could overtake an older same-connection group on the destination shard.
    // DEBUG RL-DRAIN: cumulative per-worker scheduling observations.
    StrictOrderCounters* strict_order_counters(uint32_t tid) const {
        return strict_order_counters_ ? &strict_order_counters_[tid] : nullptr;
    }
    RlDrainCounters& rl_drain_counters(uint32_t tid) { return rl_drain_counters_[tid]; }
    const RlDrainCounters& rl_drain_counters(uint32_t tid) const { return rl_drain_counters_[tid]; }
    // TEST HOOK: effective local-read LANE CAPACITY for admission. 0 means
    // derive from the physical task lane. A non-zero value only makes
    // the armed parser stop admitting sooner; the physical ring keeps its original mask and
    // its masking, so this can never overrun anything. It exists because lane oversubscription is
    // otherwise a RATE RACE the gate cannot win -- a test client cannot push 1024 frames into one
    // fused thread faster than that thread drains them, so the anti-vacuity row of the lane battery
    // could only fire on a saturated rig. With a cap, a single connection pipelining more than the
    // cap in ONE parse pass fills the lane inside that pass, before any drain can run, which makes
    // the row deterministic at gate scale. Read once per rotation by each fused thread, never per
    // op. Reachable only through the already-gated DEBUG command.
    uint32_t debug_read_local_lane_cap() const {
        return debug_read_local_lane_cap_.load(std::memory_order_relaxed);
    }
    void set_debug_read_local_lane_cap(uint32_t cap) {
        debug_read_local_lane_cap_.store(cap, std::memory_order_relaxed);
    }
    uint32_t debug_atomic_direct_defer() const {
        return debug_atomic_direct_defer_.load(std::memory_order_relaxed);
    }
    void set_debug_atomic_direct_defer(uint32_t passes) {
        debug_atomic_direct_defer_.store(passes, std::memory_order_relaxed);
    }
    // DEBUG ATOMIC-COMMIT-DELAY and ATOMIC-OFF-HOP-DELAY share one word; last writer
    // wins, and zero disarms both. Atomic ON stalls between ticket reservation and
    // decision stores; OFF parks non-lead owners in the first cross-owner mutation wave.
    // These cold group/scatter reads widen the torn-read window deterministically,
    // without loading the hook on ordinary GET/SET paths.
    uint32_t debug_hop_delay() const { return debug_hop_delay_.load(std::memory_order_relaxed); }
    void set_debug_hop_delay(uint32_t microseconds) {
        debug_hop_delay_.store(microseconds, std::memory_order_relaxed);
    }
    // DEBUG ATOMIC-COMMIT-HOLD holds the owner-private commit queue before ticket
    // reservation, without blocking the executor, so CONFIG can run while groups live.
    // The publication-delay hook instead stalls inside reservation/publication to
    // exercise safe read cuts.
    bool debug_atomic_commit_hold() const {
        return debug_atomic_commit_hold_.load(std::memory_order_relaxed);
    }
    void set_debug_atomic_commit_hold(bool held) {
        debug_atomic_commit_hold_.store(held, std::memory_order_relaxed);
    }
    struct alignas(64) ExWeaveStats {
        std::atomic<uint64_t> counts[11]{};
        // Keep the INFO order. Physically put keys with the other seven
        // ordinary counters and write-intent lines beside the unit counters.
        static constexpr unsigned slot(unsigned index) {
            constexpr unsigned write_lines = 4, keys = 8;  // positions in INFO STATS
            return index == keys ? write_lines : index == write_lines ? keys : index;
        }
    };
    ExWeaveStats& ex_weave_stats(uint32_t worker) { return ex_weave_stats_[worker]; }
    uint64_t ex_weave_total(unsigned index) const {
        uint64_t total = 0;
        for (const auto& stat : ex_weave_stats_)
            total += stat.counts[ExWeaveStats::slot(index)].load(std::memory_order_relaxed);
        return total;
    }
    FusedDrainBudget& fused_drain_budget(uint32_t worker) { return fused_drain_budgets_[worker]; }
    struct alignas(64) ScanSpreadStats {
        uint64_t sequence = 0;  // Only this IFID producer advances it.
        std::atomic<uint64_t> walks{0}, spread{0};
        uint64_t reserved_drain = 0;
        std::atomic<uint64_t> starts[256]{};
    };
    ScanSpreadStats& scan_spread_stats(uint32_t worker) { return scan_spread_stats_[worker]; }
    struct alignas(64) LongYieldStats {
        std::atomic<uint64_t> commands{0}, slices{0}, resumptions{0}, pins{0}, bounded{0};
    };
    LongYieldStats& long_yield_stats(uint32_t worker) { return long_yield_stats_[worker]; }
    LongYieldStats& long_yield_scan_stats(uint32_t worker) {
        return long_yield_scan_stats_[worker];
    }
    struct alignas(64) LongYieldServiceStats {
        std::atomic<uint64_t> slices{0}, timed{0}, drained{0}, max_ns{0};
        std::atomic<uint64_t> rule_slices[3]{};
    };
    LongYieldServiceStats& long_yield_service_stats(uint32_t worker) {
        return long_yield_service_stats_[worker];
    }
    // TEST HOOK (DEBUG ATOMIC-FANOUT-DEFER). Microseconds every fragment of a cross-shard READ
    // except the one on its lead shard is PARKED -- re-queued, not spun -- after the command is
    // dispatched. That park is the fan-out window: the lead fragment answers from the world before
    // a transaction, the parked ones answer after its one ticket lands, and a reader with no pinned
    // cut then returns two generations in one reply. Parking rather than stalling is deliberate:
    // the executor stays free, so the transaction the test is racing can actually run and commit
    // inside the window. Zero in production; read once per cross-shard read at prepare time on the
    // already-cold scatter path, never on GET/SET.
    // The fused read-local lane serves a clean MGET without the scatter engine, so it has its own
    // half of this hook (ExLoop::debug_fanout_stall_local). That path never loads this atomic --
    // it shares a line with the commit sequence -- so arm/disarm publishes through the live-config
    // version and every fused executor latches the value on its next pass, like a CONFIG SET.
    void set_debug_atomic_fanout_defer(uint32_t microseconds) {
        const uint64_t version = begin_live_config_update();
        debug_atomic_fanout_defer_.store(microseconds, std::memory_order_relaxed);
        end_live_config_update(version);
    }
    uint32_t debug_atomic_fanout_defer() const {
        return debug_atomic_fanout_defer_.load(std::memory_order_relaxed);
    }
    // TEST HOOK (DEBUG ATOMIC-CONDITIONAL-DEFER). Microseconds the destination-validation task of
    // an atomic-OFF RENAMENX/COPY is PARKED during phase one. Two contenders can therefore both
    // observe the empty destination before either phase-two install runs. Parking keeps the owner
    // free to execute the competing task; zero is the production default.
    void set_debug_atomic_conditional_defer(uint32_t microseconds) {
        const uint64_t deadline =
            microseconds ? now_ns() + static_cast<uint64_t>(microseconds) * 1000ull : 0;
        debug_atomic_conditional_deadline_.store(deadline, std::memory_order_relaxed);
    }
    uint64_t debug_atomic_conditional_deadline() const {
        return debug_atomic_conditional_deadline_.load(std::memory_order_relaxed);
    }
    // DEBUG SCRIPT-STAGE-DEFER parks non-coordinator GATHER tasks after a cross-owner
    // script reserves declared keys and pins its cut. The coordinator can read before
    // a competing plain write while parked tasks read after it; missing reservations
    // would then compose two generations. Parking leaves executors free for that write.
    // Zero in production; read once per activation on the cold prepare path.
    void set_debug_script_stage_defer(uint32_t microseconds) {
        debug_script_stage_defer_.store(microseconds, std::memory_order_relaxed);
    }
    uint32_t debug_script_stage_defer() const {
        return debug_script_stage_defer_.load(std::memory_order_relaxed);
    }
    // DEBUG ATOMIC-READ-DELAY holds a plain read on its owner in microseconds before
    // resolution. Foreign commits in the dispatch-to-execution interval exercise the
    // session-monotonicity hazard: an earlier command must not observe a newer cut
    // than a later command from that connection.
    void set_debug_atomic_read_delay(uint32_t microseconds) {
        debug_atomic_read_delay_.store(microseconds, std::memory_order_relaxed);
    }
    uint32_t debug_atomic_read_delay() const {
        return debug_atomic_read_delay_.load(std::memory_order_relaxed);
    }
    // TEST HOOK (DEBUG BARRIER-HOLD). While armed, every blocking dispatch pins a SECOND owner
    // (BarrierOwner::Debug) on its connection's parse barrier; flush_ready drops that bit again as
    // soon as the latch is cleared. Zero in production, and read at exactly two already-cold
    // places: the blocking dispatch arm, and the arm of flush_ready that only runs when a barrier
    // is already set. Nothing on GET/SET touches it.
    //
    // Why a hook is needed at all: the barrier's six owners cannot overlap on any reachable
    // sequence: a blocking op requires an empty ROB, then sets the barrier before any younger
    // frame can be parsed; a resumed scatter inherits that same slot and barrier. The state the
    // owner-scoped release exists to survive -- a release that must NOT drop the barrier -- has
    // to be injected. It is held past ROB quiescence on purpose; barrier_release_quiesced()
    // exempts this one bit for that reason.
    //
    // A LATCH, NOT A DEADLINE, and that is not a style choice. A barred connection's io thread has
    // nothing left to do and parks on submit_and_wait(1) -- unbounded under io_uring. A hold that
    // expired on a clock would therefore never be noticed, and the connection would hang instead
    // of resuming. The releasing edge has to be an EVENT. The test clears this latch from a second
    // connection and then wakes every io thread through a fan-out (CLIENT LIST), which
    // is what makes the resume observable rather than theoretical.
    void set_debug_barrier_hold(uint32_t armed) {
        debug_barrier_hold_.store(armed, std::memory_order_relaxed);
    }
    bool debug_barrier_hold_armed() const {
        return debug_barrier_hold_.load(std::memory_order_relaxed) != 0;
    }
    // TEST HOOK (DEBUG BLOCKING-TIMEOUT-REAP). One blocking retirement consumes the arm and makes
    // its owner's client cron due in that same IO pass. This makes the otherwise probabilistic
    // ordering between reply retirement and the 100 ms timeout beat deterministic.
    void set_debug_blocking_timeout_reap(bool armed) {
        debug_blocking_timeout_reap_.store(armed, std::memory_order_release);
    }
    bool debug_blocking_timeout_reap_take() {
        if (!debug_blocking_timeout_reap_.load(std::memory_order_acquire) ||
            !debug_blocking_timeout_reap_.exchange(false, std::memory_order_acq_rel))
            return false;
        debug_blocking_timeout_reaps_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    uint64_t debug_blocking_timeout_reaps() const {
        return debug_blocking_timeout_reaps_.load(std::memory_order_relaxed);
    }
    // An overlap: some owner took the parse barrier while another owner already held it. With
    // DEBUG BARRIER-HOLD off this must read ZERO -- if it ever moves on production traffic the
    // latent case just went live and the owner-scoped release in blocking_retire() became
    // load-bearing rather than defensive. With the latch ON it advances once per blocking dispatch,
    // which is the counter's own positive control: a "must be zero" reading proves nothing until
    // something has been shown able to make it non-zero.
    void note_barrier_overlap() { barrier_owner_overlaps_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t barrier_owner_overlaps() const {
        return barrier_owner_overlaps_.load(std::memory_order_relaxed);
    }
    // Counts a blocking retirement that releases its own claim while another owner
    // keeps the parse barrier raised. Tests must advance this counter before accepting
    // the owner-scoped-release check; otherwise they never exercise overlapping claims.
    void note_barrier_release_held() {
        barrier_releases_held_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t barrier_releases_held() const {
        return barrier_releases_held_.load(std::memory_order_relaxed);
    }
    // Counters that keep the regression battery from passing vacuously: they prove the guarded
    // windows actually opened during the run rather than merely that nothing broke.
    void note_atomic_commit_hold() { atomic_commit_holds_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t atomic_commit_holds() const {
        return atomic_commit_holds_.load(std::memory_order_relaxed);
    }
    uint64_t atomic_commit_windows() const {
        return atomic_commit_windows_.load(std::memory_order_relaxed);
    }
    // Counts cross-shard reads that pin a cut while the tracking word is zero at prepare
    // time. Without a pinned cut, fragments can observe different sides of one commit.
    // Tests must advance this counter to demonstrate that the untracked fan-out case ran.
    void note_atomic_fanout_cut() { atomic_fanout_cuts_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t atomic_fanout_cuts() const {
        return atomic_fanout_cuts_.load(std::memory_order_relaxed);
    }
    // Count transactions that publish a cut for reads spanning multiple owners. Keep
    // this separate from bare atomic_fanout_cuts so ordinary traffic cannot satisfy
    // the EXEC witness. Every child fragment must use the common cut; sampling newest
    // committed independently can tear a transaction's cross-shard read.
    void note_atomic_exec_read_cut() {
        atomic_exec_read_cuts_.fetch_add(1, std::memory_order_relaxed);
        atomic_fanout_cuts_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t atomic_exec_read_cuts() const {
        return atomic_exec_read_cuts_.load(std::memory_order_relaxed);
    }
    void note_atomic_read_cut_held() {
        atomic_read_cuts_held_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t atomic_read_cuts_held() const {
        return atomic_read_cuts_held_.load(std::memory_order_relaxed);
    }
    __attribute__((noinline, cold)) static void debug_stall_us(uint32_t microseconds) {
        const uint64_t deadline = now_ns() + static_cast<uint64_t>(microseconds) * 1000ull;
        while (now_ns() < deadline) __builtin_ia32_pause();
    }

    // A mailbox belongs to a physical worker, across shard migrations.
    // Callers copy the result before their next snapshot call; only the consumer-owned slot is read.
    LiveConfigSnapshot live_config_snapshot(uint32_t reader_tid) const {
        return live_config_mailboxes_[reader_tid].read(live_config_version_).live;
    }
    // A fused drain may spend more than its ordinary budget on fast
    // fragments. Hand control back to the pass before each extra batch
    // if a coordinator needs service. Never read a config mailbox here.
    [[gnu::noinline]] bool drain_control_pending(uint64_t version) {
        return placement_transition_active() || snapshot_.in_progress() ||
               signal_shutdown_pending() || shutting_down().load(std::memory_order_relaxed) ||
               debug_sleep_.pending() ||
               live_config_version_.load(std::memory_order_acquire) != version ||
               cfgfix_control_busy(*this);
    }
    bool live_config_snapshot_if_changed(uint32_t reader_tid, uint64_t known_version,
                                         LiveConfigSnapshot& snapshot) const {
        if (live_config_version_.load(std::memory_order_acquire) == known_version) return false;
        const auto& values = live_config_mailboxes_[reader_tid].read(live_config_version_);
        snapshot = values.live;
        return snapshot.version != known_version;
    }
    void tracking_config_applied(uint32_t owner, uint64_t version) {
        live_config_mailboxes_[owner].applied(version);
    }
    bool tracking_config_ready(uint64_t version) const {
        if (!dispatch_drained(version)) return false;
        // This unfinished IO command itself holds the IO drain. Owners can
        // apply configuration during that drain; waiting for Idle would form
        // a cycle. A later ownership transfer installs the current mask in
        // adopt_shard_owner_state before publishing the new owner.
        for (uint32_t sid = 0; sid < nshards(); ++sid)
            if (live_config_mailboxes_[worker_of_shard(sid)].applied() < version) return false;
        return true;
    }
    // THE FIRST CLIENT WITH TRACKING. Each owner begins to report at a moment of its own. A write that is under
    // way then can have changed one key without a report and show itself later. Nobody would hear of it who had
    // read that key in between, and a cache would stay old. So nobody gets the answer to his ON before those
    // writes are over. As soon as all owners report, the fence is raised. Each worker then notes the writes of
    // its connections that are under way, and says when none of them is left. Whatever begins after the fence
    // is reported. The period has the number of the configuration that began it.
    uint64_t tracking_since() const { return tracking_since_.load(std::memory_order_acquire); }
    uint64_t tracking_fence() const { return tracking_fence_.load(std::memory_order_acquire); }
    void tracking_raise_fence(uint64_t since) {
        uint64_t old = tracking_fence_.load(std::memory_order_relaxed);
        while (old < since &&
               !tracking_fence_.compare_exchange_weak(old, since, std::memory_order_acq_rel)) {
        }
    }
    void tracking_none_left(uint32_t io, uint64_t since) {
        tracking_none_left_[io].store(since, std::memory_order_release);
    }
    // Has this worker still to say so?
    bool tracking_owes(uint32_t io) const {
        return tracking_none_left_[io].load(std::memory_order_acquire) <
               tracking_since_.load(std::memory_order_seq_cst);  // behind the step of which it waits to hear
    }
    bool tracking_settled() {
        const uint64_t since = tracking_since();
        for (const uint32_t io : placement().ifid_threads())
            if (tracking_none_left_[io].load(std::memory_order_acquire) < since) return false;
        return true;
    }
    void set_maxmemory_config(uint64_t memory, MaxmemoryPolicy policy, uint32_t samples,
                              bool set_memory = true, bool set_policy = true,
                              bool set_samples = true, std::optional<int64_t> clients = {}) {
        const uint64_t write_version = begin_live_config_update();
        // The budget's limit moves here, once, before any owner applies the publication. A lower
        // limit can leave the leases above it: that debt is worked off by every owner at its
        // next turn, and end_live_config_update wakes the sleeping ones for it.
        if (set_memory) {
            live_maxmemory_.store(memory, std::memory_order_relaxed);
            memory_budget_.limit.store(memory, std::memory_order_relaxed);
        }
        if (set_memory || clients)
            client_budget.configure(live_maxmemory_.load(std::memory_order_relaxed), clients);
        if (set_policy)
            live_maxmemory_policy_.store(static_cast<uint8_t>(policy), std::memory_order_relaxed);
        if (set_samples) live_maxmemory_samples_.store(samples, std::memory_order_relaxed);
        end_live_config_update(write_version);
    }
    MaxmemoryPolicy maxmemory_policy() const {
        return static_cast<MaxmemoryPolicy>(live_maxmemory_policy_.load(std::memory_order_relaxed));
    }
    // A gate only: whether maxmemory is configured at all. Readers that need the limit and
    // policy together take the committed mailbox copy (live_config_snapshot).
    bool maxmemory_configured() const {
        return live_maxmemory_.load(std::memory_order_acquire) != 0;
    }
    void set_notify_events(uint32_t value) {
        const uint64_t write_version = begin_live_config_update();
        live_notify_events_.store(value, std::memory_order_release);
        end_live_config_update(write_version);
    }
    void set_latency_tracking(bool enabled) {
        const uint64_t version = begin_live_config_update();
        live_latency_tracking_.store(enabled, std::memory_order_relaxed);
        end_live_config_update(version);
    }
    bool latency_tracking() const { return live_latency_tracking_.load(std::memory_order_relaxed); }
    void set_slowlog_config(int64_t slowlog_us, uint32_t latency_ms) {
        const uint64_t write_version = begin_live_config_update();
        live_slowlog_us_.store(slowlog_us, std::memory_order_relaxed);
        live_latency_ms_.store(latency_ms, std::memory_order_relaxed);
        end_live_config_update(write_version);
    }
    int64_t slowlog_log_slower_than() const {
        return live_slowlog_us_.load(std::memory_order_relaxed);
    }
    uint32_t latency_monitor_threshold() const {
        return live_latency_ms_.load(std::memory_order_relaxed);
    }

    bool pubsub_any_subscribers() const {
        return pubsub_active_channels_.load(std::memory_order_relaxed) != 0 ||
               pubsub_pattern_subscriptions_.load(std::memory_order_relaxed) != 0;
    }
    bool pubsub_any_shard_subscribers() const {
        return pubsub_shard_channels_.load(std::memory_order_relaxed) != 0;
    }
    void notify_event_fired(uint64_t count = 1) {
        notify_events_fired_.fetch_add(count, std::memory_order_relaxed);
    }
    void notify_event_dropped(uint64_t count, uint64_t bytes) {
        notify_events_dropped_.fetch_add(count, std::memory_order_relaxed);
        notify_events_dropped_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    }
    uint64_t notify_events_dropped_bytes() const {
        return notify_events_dropped_bytes_.load(std::memory_order_relaxed);
    }
    // Whole-cache invalidations sent because single ones did not fit or could not be stored.
    void tracking_flush_requested() { tracking_flushes_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t tracking_flushes() const { return tracking_flushes_.load(std::memory_order_relaxed); }
    // Encoded bytes of the publication chains queued on one coordinator IO, its only writer.
    std::atomic<uint64_t>& notify_backlog(uint32_t io) { return notify_backlog_[io].bytes; }
    // Of these, what is under way and held back by nobody, as far as it counts (pubsub_notification_counts).
    std::atomic<uint64_t>& notify_going(uint32_t io) { return notify_backlog_[io].going; }
    // The line needs just its last unit. A successor takes its own reference before replacing it.
    // After a pass over the table, charge one new place per surviving key before looking again.
    // Even if only one hot key is written from then on, stale entries for cold keys go away.
    struct alignas(64) NotifyLine {
        std::mutex mutex;
        std::unordered_map<uint64_t, std::shared_ptr<NotifyPlace>> last;
        size_t until_clear = 0;

        void clear_ended() {
            if (until_clear) {
                --until_clear;
                return;
            }
            std::erase_if(
                last, [](const auto& entry) { return entry.second->at() == NotifyPlace::kEnded; });
            until_clear = last.size();
        }
    };
    NotifyLine& notify_line(uint64_t hash) { return notify_lines_[router_.shard_of(hash)]; }
    NotifyLine& notify_line_of_shard(uint32_t shard) { return notify_lines_[shard]; }
    PubSubInbox& pubsub_inbox(uint32_t io) { return pubsub_inbox_[io]; }
    // The byte bound of one logical root and of one IO's queued chains. Zero is none.
    uint64_t pubsub_hard_limit() const {
        return live_obuf_pubsub_hard_.load(std::memory_order_relaxed);
    }
    // The byte bound of one IO's inbox (PubSubInbox): half of the lowest limit of a subscriber. So one
    // that takes everything at once stays far below its limits, also if the whole room is its own.
    uint64_t pubsub_room_limit() const { return live_pubsub_room_.load(std::memory_order_relaxed); }
    uint64_t notify_events_fired() const {
        return notify_events_fired_.load(std::memory_order_relaxed);
    }
    uint64_t notify_events_dropped() const {
        return notify_events_dropped_.load(std::memory_order_relaxed);
    }
    void client_scatter_started() {
        client_scatter_requests_.fetch_add(1, std::memory_order_relaxed);
    }
    void client_scatter_io_replied() {
        client_scatter_io_responses_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t client_scatter_requests() const {
        return client_scatter_requests_.load(std::memory_order_relaxed);
    }
    uint64_t client_scatter_io_responses() const {
        return client_scatter_io_responses_.load(std::memory_order_relaxed);
    }

    // Pub/sub is IO-owned. These atomics are reporting/lifetime gauges only and are never read or
    // written by the plain key-command path.
    void pubsub_event_created() { pubsub_inflight_.fetch_add(1, std::memory_order_relaxed); }
    void pubsub_event_retired() {
        (void)tomokv_accounting::take_off(pubsub_inflight_, 1, "pub/sub events under way");
    }
    // Fanout reporting: blobs is a lifetime gauge that must drain to zero.
    // deliveries / delivery_batches witnesses batching; one event per delivery
    // would yield a ratio of 1. Tests must observe real batching to validate that path.
    void pubsub_blob_created() { pubsub_blobs_.fetch_add(1, std::memory_order_relaxed); }
    void pubsub_blob_retired() {
        (void)tomokv_accounting::take_off(pubsub_blobs_, 1, "pub/sub messages in memory");
    }
    void pubsub_deliveries_added(uint64_t n) {
        pubsub_deliveries_.fetch_add(n, std::memory_order_relaxed);
    }
    void pubsub_delivery_batch_posted() {
        pubsub_delivery_batches_.fetch_add(1, std::memory_order_relaxed);
    }
    void pubsub_forwarded_stale_added(uint64_t n = 1) {
        pubsub_forwarded_stale_.fetch_add(n, std::memory_order_relaxed);
    }
    uint64_t pubsub_blobs() const { return pubsub_blobs_.load(std::memory_order_relaxed); }
    uint64_t pubsub_deliveries() const {
        return pubsub_deliveries_.load(std::memory_order_relaxed);
    }
    uint64_t pubsub_delivery_batches() const {
        return pubsub_delivery_batches_.load(std::memory_order_relaxed);
    }
    uint64_t pubsub_forwarded_stale() const {
        return pubsub_forwarded_stale_.load(std::memory_order_relaxed);
    }
    void pubsub_notification_reserve(uint64_t count) {
        pubsub_inflight_.fetch_add(count, std::memory_order_relaxed);
    }
    void pubsub_notification_retire(uint64_t count) {
        (void)tomokv_accounting::take_off(pubsub_inflight_, count,
                                          "pub/sub notifications under way");
    }
    void pubsub_pending_started() { pubsub_pending_.fetch_add(1, std::memory_order_relaxed); }
    void pubsub_pending_finished() {
        (void)tomokv_accounting::take_off(pubsub_pending_, 1, "pub/sub commands under way");
    }
    void pubsub_home_entry_added() { pubsub_home_entries_.fetch_add(1, std::memory_order_relaxed); }
    void pubsub_home_entry_removed() {
        (void)tomokv_accounting::take_off(pubsub_home_entries_, 1, "pub/sub directory entries");
    }
    void pubsub_active_channel_added(bool shard = false) {
        (shard ? pubsub_shard_channels_ : pubsub_active_channels_)
            .fetch_add(1, std::memory_order_relaxed);
    }
    void pubsub_active_channel_removed(bool shard = false) {
        (void)tomokv_accounting::take_off(shard ? pubsub_shard_channels_ : pubsub_active_channels_,
                                          1, "pub/sub channels");
    }
    void pubsub_subscription_added(bool pattern, bool shard = false) {
        (shard ? pubsub_shard_subscriptions_
               : (pattern ? pubsub_pattern_subscriptions_ : pubsub_subscriptions_))
            .fetch_add(1, std::memory_order_relaxed);
    }
    void pubsub_subscription_removed(bool pattern, bool shard = false) {
        auto& value = shard ? pubsub_shard_subscriptions_
                            : (pattern ? pubsub_pattern_subscriptions_ : pubsub_subscriptions_);
        (void)tomokv_accounting::take_off(value, 1, "pub/sub subscriptions");
    }
    // What the subscriptions of all connections hold, in bytes. It moves only when somebody
    // subscribes, unsubscribes or leaves.
    void pubsub_names_added(uint64_t bytes) {
        pubsub_name_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    }
    void pubsub_names_removed(uint64_t bytes) {
        (void)tomokv_accounting::take_off(pubsub_name_bytes_, bytes, "pub/sub name bytes");
    }
    uint64_t pubsub_name_bytes() const {
        return pubsub_name_bytes_.load(std::memory_order_relaxed);
    }
    uint64_t pubsub_inflight() const { return pubsub_inflight_.load(std::memory_order_relaxed); }
    uint64_t pubsub_pending() const { return pubsub_pending_.load(std::memory_order_relaxed); }
    uint64_t pubsub_home_entries() const {
        return pubsub_home_entries_.load(std::memory_order_relaxed);
    }
    uint64_t pubsub_active_channels() const {
        return pubsub_active_channels_.load(std::memory_order_relaxed);
    }
    uint64_t pubsub_subscriptions() const {
        return pubsub_subscriptions_.load(std::memory_order_relaxed);
    }
    uint64_t pubsub_pattern_subscriptions() const {
        return pubsub_pattern_subscriptions_.load(std::memory_order_relaxed);
    }
    uint64_t pubsub_shard_channels() const {
        return pubsub_shard_channels_.load(std::memory_order_relaxed);
    }
    uint64_t pubsub_shard_subscriptions() const {
        return pubsub_shard_subscriptions_.load(std::memory_order_relaxed);
    }

private:
    // Reserve Redis's 32 transient/persistence/log descriptors in addition to
    // our per-worker resources: two rings (eventfds under epoll), an IO epoll
    // set, a database doorbell, and both possible listeners. Count all physical
    // workers so later role conversion cannot consume client capacity. TLS
    // certificate opens, the signal fd, stdio, AOF/rewrite/manifest and snapshot
    // files fit within the shared 32-fd reserve, including a rejected accept.
    uint64_t reserved_file_descriptors() const { return reserved_file_descriptors(cfg_.port); }
    uint64_t reserved_file_descriptors(uint16_t port) const {
        return 32 +
               placement_.total_threads() *
                   (2ull + (cfg_.net_io == NetIoEngine::Epoll) + !kSingleDatabase + (port != 0) +
                    (cfg_.tls_port != 0)) +
               (cfg_.unixsocket && *cfg_.unixsocket ? 1 : 0);
    }

    [[gnu::cold, gnu::noinline]] uint64_t open_file_client_capacity(uint64_t requested,
                                                                    uint16_t port) const {
        rlimit limit{};
        if (::getrlimit(RLIMIT_NOFILE, &limit) != 0) return 0;
        const uint64_t reserve = reserved_file_descriptors(port);
        const uint64_t wanted = static_cast<uint64_t>(requested) + reserve;
        if (limit.rlim_cur < wanted) {
            rlimit raised = limit;
            raised.rlim_cur = static_cast<rlim_t>(std::min<uint64_t>(wanted, limit.rlim_max));
            if (::setrlimit(RLIMIT_NOFILE, &raised) == 0) (void)::getrlimit(RLIMIT_NOFILE, &limit);
        }
        return limit.rlim_cur > reserve ? limit.rlim_cur - reserve : 0;
    }

    bool adjust_open_files_limit() {
        rlimit limit{};
        if (::getrlimit(RLIMIT_NOFILE, &limit) != 0) {
            std::perror("getrlimit(RLIMIT_NOFILE)");
            return false;
        }
        const uint64_t reserve = reserved_file_descriptors();
        const uint64_t wanted = static_cast<uint64_t>(cfg_.maxclients) + reserve;
        if (limit.rlim_cur < wanted) {
            rlimit raised = limit;
            raised.rlim_cur = static_cast<rlim_t>(std::min<uint64_t>(wanted, limit.rlim_max));
            if (::setrlimit(RLIMIT_NOFILE, &raised) == 0) (void)::getrlimit(RLIMIT_NOFILE, &limit);
        }
        if (limit.rlim_cur >= wanted) return true;
        if (limit.rlim_cur <= reserve) {
            std::fprintf(stderr,
                         "Your current 'ulimit -n' of %llu is not enough for the server to start. "
                         "Please increase your open file limit to at least %llu. Exiting.\n",
                         static_cast<unsigned long long>(limit.rlim_cur),
                         static_cast<unsigned long long>(wanted));
            return false;
        }
        const uint32_t reduced =
            static_cast<uint32_t>(std::min<uint64_t>(limit.rlim_cur - reserve, UINT32_MAX));
        cfg_.maxclients = reduced;
        live_maxclients_.store(reduced, std::memory_order_relaxed);
        std::fprintf(
            stderr,
            "Current maximum open files is %llu. maxclients has been reduced to %u to compensate "
            "for low ulimit. If you need higher maxclients increase 'ulimit -n'.\n",
            static_cast<unsigned long long>(limit.rlim_cur), reduced);
        return true;
    }

    void check_tcp_backlog_settings() {
        std::FILE* file = std::fopen("/proc/sys/net/core/somaxconn", "r");
        if (!file) return;
        int somaxconn = 0;
        const bool read = std::fscanf(file, "%d", &somaxconn) == 1;
        std::fclose(file);
        if (read) effective_tcp_backlog_ = std::min(somaxconn, static_cast<int>(cfg_.tcp_backlog));
        if (read && somaxconn < static_cast<int>(cfg_.tcp_backlog))
            std::fprintf(stderr,
                         "WARNING: The TCP backlog setting of %u cannot be enforced because "
                         "/proc/sys/net/core/somaxconn is set to the lower value of %d.\n",
                         cfg_.tcp_backlog, somaxconn);
    }

    void store_client_output_buffer_limits(const ClientOutputBufferLimits& limits) {
        live_obuf_normal_hard_.store(limits.normal.hard_bytes, std::memory_order_relaxed);
        live_obuf_normal_soft_.store(limits.normal.soft_bytes, std::memory_order_relaxed);
        live_obuf_normal_seconds_.store(limits.normal.soft_seconds, std::memory_order_relaxed);
        live_obuf_pubsub_hard_.store(limits.pubsub.hard_bytes, std::memory_order_relaxed);
        live_obuf_pubsub_soft_.store(limits.pubsub.soft_bytes, std::memory_order_relaxed);
        live_obuf_pubsub_seconds_.store(limits.pubsub.soft_seconds, std::memory_order_relaxed);
        const uint64_t hard = limits.pubsub.hard_bytes, soft = limits.pubsub.soft_bytes;
        live_pubsub_room_.store((std::min(hard ? hard : soft, soft ? soft : hard) + 1) / 2,
                                std::memory_order_relaxed);
    }

    // All four inputs change under the live-config writer. A second
    // snapshot after publishing would be too late for a concurrent IO batch.
    void refresh_climon_armed() {
        uint32_t armed = 0;
        if (climon_monitors_.load(std::memory_order_relaxed)) armed |= kClimonMonitor;
        if (climon_tracking_.load(std::memory_order_relaxed)) armed |= kClimonTracking;
        if (climon_pause_end_ms_.load(std::memory_order_relaxed)) armed |= kClimonPause;
        if (climon_reply_.load(std::memory_order_relaxed)) armed |= kClimonReply;
        climon_armed_.store(armed, std::memory_order_release);
    }

    void refresh_client_output_limits() {
        const bool normal = live_obuf_normal_hard_.load(std::memory_order_relaxed) != 0 ||
                            live_obuf_normal_soft_.load(std::memory_order_relaxed) != 0;
        const bool pubsub = live_obuf_pubsub_hard_.load(std::memory_order_relaxed) != 0 ||
                            live_obuf_pubsub_soft_.load(std::memory_order_relaxed) != 0;
        client_obuf_armed_.store(uint8_t(normal) | (uint8_t(pubsub) << 1),
                                 std::memory_order_release);
    }

    // Only boot or the serialized CONFIG writer reads these mutable fields as a group. Readers
    // consume immutable, committed mailbox copies and never collect/revalidate these atomics.
    LiveConfigValues capture_live_config(uint64_t version) const {
        LiveConfigValues values;
        auto& snapshot = values.live;
        snapshot.version = version;
        snapshot.maxmemory = live_maxmemory_.load(std::memory_order_relaxed);
        snapshot.policy =
            static_cast<MaxmemoryPolicy>(live_maxmemory_policy_.load(std::memory_order_relaxed));
        snapshot.samples = live_maxmemory_samples_.load(std::memory_order_relaxed);
        snapshot.notify_events = live_notify_events_.load(std::memory_order_relaxed);
        snapshot.tracking_armed =
            (climon_armed_.load(std::memory_order_relaxed) & kClimonTracking) != 0;
        snapshot.slowlog_log_slower_than = live_slowlog_us_.load(std::memory_order_relaxed);
        snapshot.latency_monitor_threshold = live_latency_ms_.load(std::memory_order_relaxed);
        snapshot.latency_tracking = live_latency_tracking_.load(std::memory_order_relaxed);
        snapshot.save_armed = live_save_armed_.load(std::memory_order_relaxed);
        snapshot.proto_max_bulk_len = live_proto_max_bulk_len_.load(std::memory_order_relaxed);
        snapshot.client_query_buffer_limit =
            live_client_query_buffer_limit_.load(std::memory_order_relaxed);
        snapshot.debug_fanout_defer_us = debug_atomic_fanout_defer_.load(std::memory_order_relaxed);
        auto& clients = values.clients;
        clients.version = version;
        clients.zc_min = live_config_committed_.clients.zc_min;
        clients.timeout = live_timeout_.load(std::memory_order_relaxed);
        clients.normal.hard_bytes = live_obuf_normal_hard_.load(std::memory_order_relaxed);
        clients.normal.soft_bytes = live_obuf_normal_soft_.load(std::memory_order_relaxed);
        clients.normal.soft_seconds = live_obuf_normal_seconds_.load(std::memory_order_relaxed);
        clients.pubsub.hard_bytes = live_obuf_pubsub_hard_.load(std::memory_order_relaxed);
        clients.pubsub.soft_bytes = live_obuf_pubsub_soft_.load(std::memory_order_relaxed);
        clients.pubsub.soft_seconds = live_obuf_pubsub_seconds_.load(std::memory_order_relaxed);
        return values;
    }

    uint64_t begin_live_config_update() {
        uint64_t version = live_config_version_.load(std::memory_order_acquire);
        for (;;) {
            if (version & 1) {
                version = live_config_version_.load(std::memory_order_acquire);
                continue;
            }
            if (live_config_version_.compare_exchange_weak(
                    version, version + 1, std::memory_order_acq_rel, std::memory_order_acquire))
                return version + 1;
        }
    }
    void publish_dispatch(const LiveConfigSnapshot& live) {
        dispatch_->publish({live, climon_pause_end_ms(), script_time_limit(0), climon_armed(),
                            live_config_committed_.clients.zc_min, security_flags(),
                            climon_pause_mode(), atomic_enabled()},
                           nthreads());
    }
    bool init_dispatch() {
        dispatch_.reset(new (std::nothrow) DispatchPublication);
        if (!dispatch_) return false;
        publish_dispatch(live_config_committed_.live);
        return true;
    }
    void end_live_config_update(uint64_t write_version, const uint32_t* minimum = nullptr) {
        LiveConfigValues next = capture_live_config(write_version + 1);
        if (minimum) next.clients.zc_min = *minimum;
        if (live_config_mailboxes_)
            for (uint32_t tid = 0; tid <= nthreads(); tid++)
                live_config_mailboxes_[tid].publish(live_config_committed_, next);
        live_config_committed_ = next;
        // An observer of the committed version must already be able to pin its image.
        if (dispatch_) publish_dispatch(next.live);
        live_config_version_.store(write_version + 1, std::memory_order_seq_cst);
        if (live_config_mailboxes_)
            for (uint32_t tid = 0; tid < nthreads(); ++tid) interrupt_parked(tid);
    }

    std::atomic<uint32_t> shutdown_timeout_seconds_{0};
    Config cfg_;
    Topology topo_;
    Placement placement_;
    Router router_;
    std::vector<std::unique_ptr<Shard>> shards_;
    std::vector<std::unique_ptr<ThreadCtx>> threads_;
    AofManager aof_;
    // Declared after AOF so its destructor runs first and can detach an active rewrite callback.
    SnapshotManager snapshot_;
    // The dispatch control, the boot backlog and the pressure state share this reserve.
    std::unique_ptr<DispatchPublication> dispatch_;
    ShardReadFloors shard_floors_;
    uint64_t physical_memory_ = 0, view_ceiling_ = 0;
    int effective_tcp_backlog_ = -1;  // boot somaxconn unavailable
    alignas(
        8) unsigned char reserved_control_[1752 - sizeof(dispatch_) - sizeof(ShardReadFloors) - 24];

    // Router is authoritative at bucket granularity. This commit-only derivative exists solely so
    // shard-granularity dispatch remains one flat-array load.
    std::atomic<uint32_t> shard_owner_[256] = {};

    // The database stage store is the global
    // dispatch barrier; acknowledgements are tagged with the transaction epoch so a late wakeup
    // from an earlier attempt cannot satisfy a later stage.
    std::mutex shape_transition_mu_;
    std::atomic<BoundaryStage> boundary_stage_{BoundaryStage::Idle};
    std::atomic<uint64_t> boundary_epoch_{0};
    // One shard's handoff. The word shares the line that every pass reads for the stage above.
    static_assert(kMaxThreads == shard_seal::Word::kWorkers);
    static_assert(std::extent_v<decltype(shard_owner_)> == shard_seal::Word::kShards);
    std::atomic<uint64_t> handoff_word_{0};
    std::unique_ptr<shard_seal::Board> handoff_;
    std::atomic<uint64_t> boundary_ack_[kMaxThreads] = {};
    alignas(8) unsigned char boundary_plan_storage_[9876];
    uint32_t unix_owner_tid_ = UINT32_MAX;
    unsigned char boundary_failed_storage_[4];
    // Diagnostic stale-stage refusals from boundary_stage_owed; wraps at 2^32. Shares
    // the fixed padding after boundary_failed_ with the stage-hold hook.
    mutable std::atomic<uint32_t> boundary_stale_stage_refusals_{0};
    alignas(8) unsigned char boundary_error_storage_[176];

    // Shard movement drains owners. Client movement pauses the selected
    // connection until the asynchronous transfer takes ownership.
    std::atomic<LbStage> lb_stage_{LbStage::Idle};
    std::atomic<uint64_t> lb_epoch_{0};
    std::atomic<uint64_t> lb_deadline_ns_{0};
    std::atomic<uint64_t> lb_ack_[kMaxThreads] = {};
    // The monitor can publish the next PlanReady while a withdrawn drain tail finishes.
    std::atomic<uint32_t> lb_coordinator_{UINT32_MAX};
    std::vector<LbShardMove> lb_shard_moves_;
    LbClientMove lb_client_move_;
    std::atomic<uint64_t> lb_client_inflight_id_{0};
    std::atomic<uint64_t> lb_bucket_moves_{0};
    std::atomic<uint64_t> lb_client_moves_{0};
    std::atomic<uint64_t> lb_bucket_cross_domain_moves_{0};
    std::atomic<uint64_t> lb_client_cross_domain_moves_{0};
    std::atomic<uint64_t> lb_transition_refused_{0};
    std::atomic<uint64_t> lb_capacity_refused_{0};
    std::atomic<uint64_t> lb_client_refused_{0};
    // Absent when both balancers are off.
    std::unique_ptr<LbAutotune> lb_policy_;
    // Boot-derived cold state, separate from the user configuration.
    std::atomic<uint64_t> dataset_bytes_{0};  // as of the last statistics tick
    std::atomic<uint32_t> loading_{0};

    std::atomic<uint64_t> next_client_id_{1};
    std::atomic<bool> shutting_down_{false};
    std::atomic<uint64_t> live_clients_{0};
    std::atomic<uint64_t> rejected_conns_{0};
    std::atomic<uint64_t> client_output_buffer_limit_disconnections_{0};
    std::atomic<uint64_t> blocked_clients_{0};
    std::atomic<uint64_t> blocking_waiters_{0};
    std::atomic<uint64_t> live_config_version_{0};
    // One memory budget for the server; every store and retire queue leases from it.
    MemoryBudget memory_budget_;
    std::atomic<uint64_t> memory_asks_{
        0};  // how often the budget has asked all owners for a turn (ask_for_memory)
    std::atomic<uint64_t> live_maxmemory_{0};
    std::atomic<uint8_t> live_maxmemory_policy_{static_cast<uint8_t>(MaxmemoryPolicy::NoEviction)};
    std::atomic<uint32_t> live_maxmemory_samples_{5};
    std::atomic<uint32_t> live_maxclients_{10000};
    std::atomic<uint32_t> live_timeout_{0};
    std::atomic<uint32_t> live_tcp_keepalive_{300};
    std::atomic<uint8_t> client_obuf_armed_{2};
    std::atomic<uint64_t> live_obuf_normal_hard_{0};
    std::atomic<uint64_t> live_obuf_normal_soft_{0};
    std::atomic<uint32_t> live_obuf_normal_seconds_{0};
    std::atomic<uint64_t> live_obuf_pubsub_hard_{32ull * 1024 * 1024};
    std::atomic<uint64_t> live_obuf_pubsub_soft_{8ull * 1024 * 1024};
    std::atomic<uint32_t> live_obuf_pubsub_seconds_{60};
    std::atomic<uint64_t> live_pubsub_room_{4ull * 1024 * 1024};
    std::atomic<uint32_t> live_notify_events_{0};
    std::atomic<uint8_t> live_save_armed_{kSaveConfigured};
    std::atomic<uint64_t> live_proto_max_bulk_len_{512ull * 1024 * 1024};
    // Cold CLIENT/MONITOR/TRACKING state: read once per IO batch or skipped while
    // the armed word is zero, outside the ordinary per-operation path.
    std::atomic<uint32_t> climon_armed_{0};
    std::atomic<uint64_t> climon_monitors_{0};
    std::atomic<uint64_t> climon_tracking_{0};
    std::atomic<uint64_t> climon_reply_{0};
    std::atomic<uint64_t> climon_pause_end_ms_{0};
    std::atomic<uint8_t> climon_pause_mode_{kPauseAll};
    std::atomic<uint64_t> climon_monitor_io_mask_{0};
    std::atomic<uint64_t> climon_tracking_io_mask_{0};
    std::atomic<uint64_t> climon_monitor_lines_{0};
    std::atomic<uint64_t> climon_invalidations_{0};
    std::atomic<uint64_t> oob_frames_segmented_{0};
    std::atomic<uint64_t> oob_frames_deferred_{0};
    std::atomic<uint64_t> climon_pause_holds_{0};
    std::atomic<uint64_t> climon_no_touch_ops_{0};
    std::atomic<uint64_t> climon_tracking_keys_{0};
    std::atomic<uint64_t> climon_tracking_items_{0};
    std::atomic<uint64_t> climon_tracking_prefixes_{0};
    // Fixed padding keeps the commit-watermark block at its required cache-line position.
    uint32_t atomic_window_layout_padding_ = 0;
    alignas(64) atomic_window::Climb window_climb_;
    // The drawn sequence, safe read watermark and in-flight committer count share
    // a cache line. Readers touch that line; committers access all three together.
    std::atomic<uint64_t> commit_seq_{0};
    std::atomic<uint64_t> atomic_commit_inflight_{0};
    std::atomic<uint64_t> atomic_commit_safe_{0};
#if TOMO_STRICT_BUILD
#ifndef TOMO_ORDER_M_BITS
#define TOMO_ORDER_M_BITS 16
#endif
    order::Prefix ord_commit_{commit_seq_, atomic_commit_safe_, TOMO_ORDER_M_BITS, true};
    struct ClockLeft {
        const std::atomic<uint64_t>& drawn;
        ~ClockLeft() { CommandClock::unbind(drawn); }
    } clock_left_{commit_seq_};
    order::Iop strict_iop_;
#endif
    std::atomic<uint8_t> snapshot_atomic_barrier_{0};  // bit 0: snapshot
    AtomicApplySlot atomic_apply_slots_[kMaxThreads] = {};
    uint64_t reserved_window_stalls_ = 0;
    std::atomic<uint32_t> debug_atomic_direct_defer_{0};
    WbByteRow wb_byte_rows_[kMaxThreads];
    std::unique_ptr<wblat::Thread[]> wblat_threads_;  // physical workers, boot allocation
    RlDrainCounters rl_drain_counters_[kMaxThreads];
    std::atomic<uint32_t> debug_read_local_lane_cap_{0};  // 0 = derive from boot geometry
    std::atomic<uint32_t> debug_hop_delay_{0};
    std::atomic<bool> debug_atomic_commit_hold_{false};
    std::atomic<uint32_t> debug_atomic_read_delay_{0};
    std::atomic<uint32_t> debug_atomic_fanout_defer_{0};
    ExWeaveStats ex_weave_stats_[kMaxThreads];
    alignas(64) unsigned char reserved_prefetch_[64 * kMaxThreads];
    alignas(64) unsigned char reserved_drain_storage_[64 * kMaxThreads];
    ScanSpreadStats scan_spread_stats_[kMaxThreads];
    LongYieldStats long_yield_stats_[kMaxThreads];
    LongYieldStats long_yield_scan_stats_[kMaxThreads];
    LongYieldServiceStats long_yield_service_stats_[kMaxThreads];
    std::atomic<uint32_t> debug_script_stage_defer_{0};
    std::atomic<uint32_t> debug_barrier_hold_{0};
    std::atomic<bool> debug_blocking_timeout_reap_{false};
    std::atomic<uint64_t> debug_blocking_timeout_reaps_{0};
    std::atomic<uint64_t> barrier_owner_overlaps_{0};
    std::atomic<uint64_t> barrier_releases_held_{0};
    std::atomic<uint64_t> atomic_commit_windows_{0};
    std::atomic<uint64_t> atomic_commit_holds_{0};
    std::atomic<uint64_t> atomic_read_cuts_held_{0};
    std::atomic<uint64_t> atomic_fanout_cuts_{0};
    std::atomic<uint64_t> atomic_exec_read_cuts_{0};
    // Waiters for a barrier: bit b names physical ids b and b+64. Almost never written.
    std::atomic<uint64_t> atomic_credit_waiters_{0};
    static_assert(kMaxThreads <= 128, "atomic_credit_waiters_ maps two thread ids to each bit");
    // Enabled is the high bit; every IO with admitted groups and every live record contributes
    // one low-bit unit. The exact count is atomic_inflight().
    // Dispatch therefore decides OFF/ON/draining with one acquire load and one predictable test.
    std::atomic<uint64_t> atomic_activity_{0};
    std::atomic<uint64_t> atomic_read_floors_[kMaxThreads] = {};
    std::atomic<uint64_t> atomic_snapshot_completions_[kMaxThreads] = {};
#if TOMO_STRICT_BUILD
    // POOL20: per IO thread, its list of pools holding a finite floor and the value it last stored
    // in its slot; IO thread only. rel21: one cache line per IO (each IO writes its entry on every
    // publication, so two packed arrays put eight IO threads' writes in one line).
    struct alignas(64) StrictFloorIo {
        ScatterArenaPool* pools = nullptr;
        uint64_t slot = 0;  // set to UINT64_MAX at boot
    };
    static_assert(sizeof(StrictFloorIo) == 64, "one cache line per IO thread");
    StrictFloorIo strict_floor_io_[kMaxThreads];
#endif
    // Cross-script instrumentation is a cold Server tail. It is touched only by the staged engine;
    // ordinary command dispatch reads none of these cache lines.
    std::atomic<uint64_t> script_stage_owner_tasks_{0};
    std::atomic<uint64_t> script_run_attempts_{0};
    std::atomic<uint64_t> script_validate_owner_tasks_{0};
    std::atomic<uint64_t> script_apply_owner_tasks_{0};
    std::atomic<uint64_t> script_crossshard_activations_{0};
    std::atomic<uint64_t> script_group_commits_{0};
    std::atomic<uint64_t> script_group_occ_retries_{0};
    std::atomic<uint64_t> script_group_occ_giveups_{0};
    std::atomic<uint64_t> script_staged_bytes_total_{0};
    std::atomic<uint64_t> script_crossshard_window_refusals_{0};
    std::atomic<uint64_t> sort_deref_lookups_{0};
    std::atomic<uint64_t> sort_deref_refusals_{0};
    std::atomic<uint64_t> sort_scatter_general_{0};
    std::atomic<uint64_t> sort_deref_escapes_{0};
    std::atomic<uint64_t> script_group_aborts_oom_{0};
    std::atomic<uint64_t> script_keys_armed_{0};
    std::atomic<uint64_t> script_keys_released_{0};
    std::atomic<uint64_t> script_write_tickets_forced_{0};
    std::atomic<uint64_t> script_intent_owners_{0};
    uint64_t spare_counter_ = 0;  // so that no member behind it moves
    std::atomic<uint64_t> pubsub_inflight_{0};
    std::atomic<uint64_t> pubsub_blobs_{0};
    std::atomic<uint64_t> pubsub_deliveries_{0};
    std::atomic<uint64_t> pubsub_delivery_batches_{0};
    std::atomic<uint64_t> pubsub_forwarded_stale_{0};
    std::atomic<uint64_t> pubsub_pending_{0};
    std::atomic<uint64_t> pubsub_home_entries_{0};
    std::atomic<uint64_t> pubsub_name_bytes_{0};
    std::atomic<uint64_t> pubsub_active_channels_{0};
    std::atomic<uint64_t> pubsub_subscriptions_{0};
    std::atomic<uint64_t> pubsub_pattern_subscriptions_{0};
    std::atomic<uint64_t> pubsub_shard_channels_{0};
    std::atomic<uint64_t> pubsub_shard_subscriptions_{0};
    std::atomic<uint64_t> tracking_forwarded_stale_{0};
    std::atomic<uint64_t> monitor_forwarded_stale_{0};
    // Security/DEBUG state belongs after hot atomics so it does not alter cache-line
    // sharing in dispatch, admission or pub/sub.
    std::atomic<uint8_t> security_flags_{0};
    std::atomic<uint32_t> acl_kill_broadcasts_{0};
    std::atomic<bool> acl_active_desired_{false};
    std::atomic<bool> protected_mode_{true};
    std::atomic<bool> active_expire_enabled_{true};
    std::atomic<uint64_t> auth_failures_{0};
    std::atomic<uint64_t> acl_perm_retired_{0};
    std::atomic<uint64_t> acl_pubsub_clients_killed_{0};
    std::atomic<uint64_t> rejected_connections_{0};
    std::atomic<uint64_t> notify_events_fired_{0};
    std::atomic<uint64_t> notify_events_dropped_{0};
    // Cold observability for proving CLIENT catalog work reached every IO owner.
    std::atomic<uint64_t> client_scatter_requests_{0};
    std::atomic<uint64_t> client_scatter_io_responses_{0};
    // Slow-log arming uses the eviction/notification mailboxes and is read once
    // per executor pass. Cold-tail placement keeps hot-field offsets fixed.
    std::atomic<int64_t> live_slowlog_us_{10000};
    std::atomic<uint32_t> live_latency_ms_{0};
    std::atomic<bool> live_latency_tracking_{false};  // Alignment before save_mu_.
    // Periodic snapshot policy is cold: one designated IO owner locks it once per second. Mutation
    // accounting remains per shard, so armed writes never contend on a process-global cache line.
    mutable std::mutex save_mu_;
    std::vector<SaveClause> save_clauses_;
    std::atomic<uint64_t> save_change_baseline_{0};
    std::atomic<bool> save_changed_{true};  // the schedule has not been looked at since a change
    std::atomic<uint32_t> save_cron_tid_{0};
    std::atomic<uint64_t> scheduled_save_triggers_{0};
    std::atomic<uint64_t> save_cron_checks_{0};
    // Read-local epoch state is absent when disabled. The owning pointer and test
    // knobs occupy cold-tail slots, keeping hot offsets fixed.
    std::unique_ptr<ReadLocalServerState> read_local_state_;
    std::unique_ptr<ModeScheduleStats[]> mode_schedule_stats_;
    // Cold test-only deadline; keep its position after production state.
    std::atomic<uint64_t> debug_atomic_conditional_deadline_{0};
    // Borrowed notification-pending pointers are registered at executor initialization,
    // including dormant roles, and read only while executors are quiesced for transfer.
    // Their pointed-to executor state must outlive every such transfer.
    bool* owner_notify_pending_[kMaxThreads] = {};
    // One physical-worker writer release-publishes pointer-scope entry/exit. Peer
    // acquire readers use the epoch to delay Client/map reclamation; each slot has
    // its own cache line and lives as long as Server.
    struct alignas(64) ClientWorkEpoch {
        std::atomic<uint64_t> epoch{0};
        std::atomic<uint64_t> close_waits{0};
        std::atomic<uint64_t> close_wait_max_us{0};
    };
    ClientWorkEpoch client_work_[kMaxThreads];
    // Fixed storage per physical worker plus one transfer consumer, allocated before workers start.
    // CONFIG copies into this storage; arbitrarily many updates or a stopped reader cannot grow it.
    std::unique_ptr<LiveConfigMailbox[]> live_config_mailboxes_;
    std::atomic<uint64_t> tracking_since_{0};
    std::atomic<uint64_t> tracking_fence_{0};
    std::atomic<uint64_t> tracking_none_left_[kMaxThreads]{};
    LiveConfigValues live_config_committed_{};  // serialized CONFIG writer only
    // Cold IO-tenure diagnostics have their own cache line and no normal-pass access.
    alignas(64) IoTenureHistory<kMaxThreads> io_accounting_history_;
    // High IO-mask halves occupy cold-tail slots to preserve hot-field offsets.
    static_assert(kMaxThreads == ClimonIoMask::kBits);
    std::atomic<uint64_t> climon_monitor_io_mask_high_{0};
    std::atomic<uint64_t> climon_tracking_io_mask_high_{0};
    std::mutex shutdown_mu_;
    std::atomic<bool> shutdown_snapshot_active_{false};
    std::atomic<uint32_t> shutdown_snapshot_holds_{0};
    std::atomic<uint64_t> live_client_query_buffer_limit_{1024ull * 1024 * 1024};
    std::atomic<uint64_t> signal_shutdown_deadline_ns_{0};
    // The connection move in progress. client_readers protects its record while a withdrawn
    // drain is still being read: a new move waits for a zero.
    struct LbPlan {
        std::atomic<uint32_t> client_readers{0};
        // Registration spans all IO walks of a single ACL or CLIENT broadcast.
        std::mutex census_mu;
        uint64_t scans = 0;
        // The destination reserves the whole prefix. Only one client
        // drains at a time. A failure stops the remaining purchases.
        // A lifted source can still finish its old control tail. Only
        // that physical worker ever touches its own drain marker.
        struct Drain {
            uint64_t epoch = 0, client = 0;
            bool draining = false;
        };
        std::array<Drain, kMaxThreads> sources{};
        std::vector<uint64_t> bundle;
        std::atomic<uint64_t> current{0}, allowance{LbAutotune::kMoveTimeoutNs};
        uint64_t paid_epoch = 0;
        size_t adopted = 0;
    };
    std::unique_ptr<LbPlan> lb_plan_;  // only with client balancing
    std::vector<uint8_t> core_kinds_;  // by worker, only with a balancer
    std::shared_ptr<ListenerState> listeners_;

    // Transaction-only counters occupy the cold tail. Each slot belongs to one physical
    // worker (see note_txn_own); INFO reads them with relaxed loads.
    TxnOwnerCounters txn_counters_[kMaxThreads];
    ExecPollCounters exec_poll_counters_[kMaxThreads];
    MultiRetryLane multi_retry_lanes_[kMaxThreads];
    atomic_window::Standing standing_[kMaxThreads];
    TxnLineEvents txn_line_events_[kMaxThreads];
    TxnRetryLine txn_retry_lines_[kMaxShards];
    std::atomic<uint32_t> debug_txn_place_defer_{0};
    // Cold client-cron policy occupies the tail, outside owner/publication fields.
    ClientHz client_hz_;
    DebugSleepCoordinator<kMaxThreads, Ring::kWaitTimeoutMs> debug_sleep_;
    MainWait main_wait_;

    // Cold script-escalation state stays at the tail, outside ordinary dispatch.
    std::atomic<uint64_t> script_crossshard_window_waits_{0};
    std::atomic<uint64_t> script_escalations_{0};
    std::atomic<uint64_t> script_escalated_commits_{0};
    std::atomic<uint64_t> script_waiters_peak_{0};
    std::atomic<uint32_t> debug_script_apply_defer_{0};
    // One cache line per physical worker, owned for this Server's lifetime.
    NotifyMask accept_waiters_;
    std::unique_ptr<IdleDeadlines[]> idle_deadlines_{new IdleDeadlines[kMaxThreads]};
    std::unique_ptr<IdleStats[]> idle_stats_{new IdleStats[kMaxThreads]};
    std::unique_ptr<StepSleepers> step_sleepers_{new StepSleepers};
    std::unique_ptr<WaitLine[]> wait_lines_{new WaitLine[Lines]};
    MemoryLeft memory_left_;
    std::atomic<uint64_t> version_waits_{0};
    // Read by every worker that publishes a floor, written only around such a wait: a line of their own.
    static_assert(kMaxThreads == 128);
    alignas(64) std::atomic<uint64_t> version_room_until_{0};
    std::atomic<uint64_t> version_rooms_[2]{};
    std::array<ScriptClaimFirstLane, kMaxThreads> script_claim_first_;
    std::atomic<bool> debug_script_escalate_force_{false};
    std::array<ScriptOnewaveLane, kMaxThreads> script_onewave_;
    std::array<ExecOnewaveLane, kMaxThreads> exec_onewave_;
    std::unique_ptr<r7::ReorderLearn> reorder_learn_storage_;

    // Each executor writes only its own cache line; DEBUG aggregates cold reads.
    struct alignas(64) UnitHistoryCounter {
        std::atomic<uint64_t> value{0};
    };
    UnitHistoryCounter unit_history_keys_[kMaxThreads];
    std::atomic<uint64_t> debug_script_stage_watch_{0};
    std::atomic<uint64_t> debug_script_stage_watch_tasks_{0};

    // Control-path diagnostics occupy the tail without shifting hot state.
    alignas(64) unsigned char boundary_tail_storage_[88];

    // DEBUG-only blocking-registration delay, consumed once in microseconds. It
    // widens the interval between the empty probe and registry add to test whether
    // a cross-owner committer can lose a wake. Zero is the production default.
    std::atomic<uint32_t> debug_blocking_register_defer_{0};
    // Completion-notice retry vectors stay in the cold tail with one physical owner each.
    std::vector<Client*> notify_retries_[kMaxThreads];
    std::atomic<uint64_t> atomic_cut_window_refusals_{0};
    // Armed inbox extension; cold tail preserves every existing member offset.
    std::unique_ptr<r7::HeldOwner[]> held_owners_;
    std::unique_ptr<TimeShare> time_share_;
    // Last on purpose: appended so that no existing member of Server changes its offset.
    std::unique_ptr<ScriptTimeState> script_time_state_;
    // Boot-only, absent at zero. Append to preserve all existing member offsets.
    std::unique_ptr<std::atomic<uint32_t>[]> accept_inflight_;
    // No allocation at strict-order 0; no pre-existing Server offset changes.
    std::unique_ptr<StrictOrderCounters[]> strict_order_counters_;
    // Fused only, one cache line per physical worker, independent of shard ownership.
    std::unique_ptr<FusedDrainBudget[]> fused_drain_budgets_;
    // txn_units_refused. A line of its own: every multi-key write reads the count, and an
    // owner writes it only when a refused unit joins or leaves. Append preserves member offsets.
    alignas(64) std::atomic<uint32_t> txn_refused_units_{0};
    std::unique_ptr<std::atomic<uint16_t>[]> txn_refused_keys_{
        new std::atomic<uint16_t>[kNumBuckets + 1] {}};
    // Notification accounting, touched only while events or tracking are armed. Appended.
    struct alignas(64) NotifyBacklog {
        std::atomic<uint64_t> bytes{0}, going{0};
    };
    NotifyBacklog notify_backlog_[kMaxThreads];
    std::atomic<uint64_t> notify_events_dropped_bytes_{0};
    std::atomic<uint64_t> tracking_flushes_{0};
    PubSubInbox pubsub_inbox_[kMaxThreads];
    void init_scatter_memory();
    std::shared_ptr<ScatterMemory[]> scatter_memory_;
    // By physical shard id, so a shard that changes its owner keeps its signals.
    alignas(64) BlockingSignal blocking_signals_[256];
#if !TOMO_STRICT_BUILD
    // What each committing thread has open (CommitSlot). Written by that thread alone, and read
    // only by whoever finds the watermark standing still. Appended.
    CommitSlot commit_slots_[kCommitSlots];
    // Threads beyond the slots, which only a fixture can have, count their commits here.
    std::atomic<uint32_t> commit_unslotted_{0};
    inline static std::atomic<uint32_t> commit_threads_{1};
#endif
    struct alignas(64) DecidingLine {
        std::atomic<uint64_t> steps{0};
    };
    DecidingLine deciding_[kMaxThreads];  // class Deciding. Appended.
    // Reserved for the private copies of running cross-owner scripts. Appended.
    alignas(64) std::atomic<uint64_t> script_copy_bytes_{0};
    NotifyLine notify_lines_[kMaxShards];

public:
    // Cold tail. No knob-specific heap, per-operation counter or new client field.
    alignas(64) ClientBudget<kMaxThreads> client_budget;
};

inline void Shard::owe_blocked_clients() const {
    if (!server_) return;
    std::atomic<bool>& owes = server_->blocking_signal(id_).owes;
    if (!owes.load(std::memory_order_relaxed)) owes.store(true, std::memory_order_seq_cst);
}
inline void Shard::set_blocking_dirty() {
    owe_blocked_clients();
    blocking_dirty_.store(true, std::memory_order_relaxed);
}
inline void Shard::signal_blocking_ready() const {
    server_->blocking_signal(id_).raised.fetch_add(1, std::memory_order_seq_cst);
    fence_beside_rmw();  // the caller looks next whether the owner sleeps
}
inline bool Shard::blocking_dirty_pending() const {
    if (blocking_dirty_.load(std::memory_order_relaxed)) return true;
    if (!server_) return false;
    const Server::BlockingSignal& signal = server_->blocking_signal(id_);
    return signal.raised.load(std::memory_order_seq_cst) != signal.seen;
}
#if TOMO_STRICT_BUILD
inline void Shard::read_until_seen(bool whole, uint64_t hash, uint64_t ticket, uint64_t conn) {
    const uint64_t seen = server_->atomic_snapshot();
    if (__builtin_expect(ticket <= seen, true)) return;
    // Without memory for the note it waits here: for a few instructions of other workers.
    if (!store_.strict_note_unseen(whole, hash, ticket, seen, conn))
        server_->atomic_commit_reach(ticket);
}
#endif
inline bool Shard::take_blocking_dirty() {
    if (!blocking_dirty_pending()) return false;
    if (server_) {  // what is raised after this load is still unseen afterwards
        Server::BlockingSignal& signal = server_->blocking_signal(id_);
        signal.seen = signal.raised.load(std::memory_order_seq_cst);
    }
    blocking_dirty_.store(false, std::memory_order_relaxed);
    return true;
}

}  // namespace tomo
