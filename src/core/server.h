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
#include "../cmd/debug_sleep.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <ctime>
#include <memory>
#include <mutex>
#include "cfgfix.h"
#include "strict_order.h"
#if TOMO_STRICT_BUILD
#include "order_watermark.h"
#endif
#include "reorder_learn.h"
#include "ex_weave_gate.h"
#include "idle_policy.h"
#include <new>
#include <sys/resource.h>
#include <unordered_map>
#include <vector>
#include "shard.h"
#include "thread.h"
#include "reorder_held.h"
#if TOMO_SPLIT_BUILD
#include "flipctl.h"
#endif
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
#include "../cmd/multi.h"
#include "../cmd/multidb.h"
#include "../snapshot/snapshot.h"
#include "climon_mask.h"
#include "../persist/aof.h"

#ifdef TOMO_RL_CACHE_DEBUG
#include <cstdio>
#endif

namespace tomo {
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
        key_admits.store(key_admits.load(std::memory_order_relaxed) + 1,
                         std::memory_order_relaxed);
    }
    [[gnu::cold, gnu::noinline]] void note_key_kept(uint32_t n) {
        key_kept.store(key_kept.load(std::memory_order_relaxed) + n,
                       std::memory_order_relaxed);
    }
    [[gnu::cold, gnu::noinline]] void note_key_drain_admit() {
        key_drain_admits.store(key_drain_admits.load(std::memory_order_relaxed) + 1,
                               std::memory_order_relaxed);
    }
};
static_assert(sizeof(RlDrainCounters) == 128);

// Value-only observation assembled by a connection owner and copied into the
// Server's mutex-protected signal fold; it borrows no Client pointer.
struct LbClientObservation {
    uint64_t id = 0;
    uint64_t dispatched_ops = 0;
    uint32_t pipeline_depth = 0;
};

// Per-connection history owned by Server::lb_clients_ under lb_signal_mu_. Its stable
// id key lets history follow IO moves; these fields do not publish independently.
struct LbClientSignal {
    uint64_t last_ops = 0;
    double weight = 0;
    uint64_t last_move_ms = 0;
    uint32_t owner = UINT32_MAX;
};

enum class FlipStage : uint8_t {
    Idle = 0,
#if !TOMO_SINGLE_DATABASE
    DatabaseIoDrain,
    DatabaseExDrain,
    DatabaseRun,
#endif
    Planning,
    IoDrain,
    IoPrepare,
    ExDrain,
    ClientPrepare,
    ClientCommit,
    ClientInstall,
    RoleReady,
    ShardCommit,
    ExInstall,
    Rollback,
#if TOMO_SINGLE_DATABASE
    // Single-database role-stage numeric values are fixed; database-only states follow them.
    DatabaseIoDrain,
    DatabaseExDrain,
    DatabaseRun,
#endif
};

enum class LbStage : uint8_t {
    Idle = 0,
    ExDrain,
    ClientDrain,
    ClientMoving,
    IoDrain,
    PlanReady,  // immutable monitor result; dispatch remains open until IO consumes it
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

#if TOMO_SPLIT_BUILD
struct FlipReport {
    uint32_t live_io = 0;
    uint32_t live_ex = 0;
    uint32_t target_io = 0;
    uint32_t target_ex = 0;
    uint32_t smt_mode = 0;
    uint32_t unit_threads = 1;
    uint32_t bucket_min = 0;
    uint32_t bucket_max = 0;
    uint32_t client_min = 0;
    uint32_t client_max = 0;
    uint64_t last_transfers = 0;
    bool moving = false;
};
#endif

struct ScriptTimeState {
    // One reader cell and one failure counter per worker; slot 128 is the cold
    // registration/serverless context. No command-path process-wide counter.
    std::atomic<int64_t> limits[129]{};
    // 16-ns aligned monotonic start | live(1), written(2), kill(4), function body(8)
    std::atomic<uint64_t> active[129]{};
    std::atomic<uint64_t> busy_passes[129]{};
    std::atomic<uint64_t> busy_replies[129]{};
    std::atomic<uint64_t> kills[129]{};
    std::atomic<uint64_t> refused[129]{};
    std::atomic<uint64_t> shutdown_unwinds[129]{};
    // FUNCTION STATS running_script: the command of a long FCALL/FCALL_RO, copied by its owner
    // at its first count hook. Cold on both sides; `start` ties the copy to the activation word.
    struct RunningCommand {
        std::mutex mu;
        uint64_t start = 0;
        std::vector<std::string> argv;
    };
    RunningCommand running[129];
    // H1 candidate: activations past busy-reply-threshold, process-wide. Low 32 bits count EVAL
    // bodies, high 32 bits function bodies. Written only when an activation crosses the threshold
    // and when that activation ends; every IO parse pass reads it (zero while no script is busy).
    alignas(64) std::atomic<uint64_t> busy_global{0};
    char busy_global_pad[56] = {};
};

// SCRIPT KILL kills EVAL bodies, FUNCTION KILL function bodies (Redis scriptKill's is_eval);
// Any is the kind-blind form kept for serverless fixtures.
enum class ScriptKillKind : uint8_t { Any, Eval, Function };

// Optional epoch state owned by Server only while read-local is boot-enabled. Workers
// use seq_cst loads/increments to order retirement stamps and rotation publications.
// The state is never resized after boot; allocation failure makes init return false.
struct ReadLocalServerState {
    std::atomic<uint64_t> epoch{1};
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

struct FlipListenerState;
bool fliplisten_reserve(/* TOMO_TOOL_BIND Server */ Server&, std::string&);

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
    friend struct FlipListenerState;
    friend bool fliplisten_reserve(Server&, std::string&);
    friend bool cfgfix_rebind(Server&, uint32_t, uint16_t, const std::string&, std::string&, int);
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
        ClientWorkScope(Server& server, uint32_t tid) : epoch_(server.client_work_[tid].epoch) {
            const uint64_t before = epoch_.load(std::memory_order_relaxed);
            outer_ = !(before & 1);
            if (outer_) {
                end_ = before + 2;
                epoch_.store(before + 1, std::memory_order_release);
            }
        }
        ~ClientWorkScope() {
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
            longest = std::max(longest, client_work_[tid].close_wait_max_us.load(std::memory_order_relaxed));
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
    DatabaseMap& databases() { return databases_; }
    const DatabaseMap& databases() const { return databases_; }
    bool database_boundary_begin(Client& client, uint32_t owner, uint64_t op_id);
    void database_boundary_end(Client& client, uint64_t op_id);
    bool database_boundary_active() const {
        if constexpr (kSingleDatabase) return false;
        const auto stage = flip_stage();
        return stage >= FlipStage::DatabaseIoDrain && stage <= FlipStage::DatabaseRun;
    }
    friend struct NetcmdRegression;
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Boot-thread preparation before recovery or worker startup. Owns topology/placement
    // construction, resolves cfg.shards, and reserves runtime role capacity. Requires an
    // unstarted Server and exclusive cfg access; no worker publication occurs.
    // False reports discovery/placement failures and can leave partial boot state;
    // allocation exceptions from dependencies are not caught here.
    bool prepare_boot(Config& cfg) {
        const char* domains = std::getenv("TOMOKV_L3_DOMAINS");
        if (domains && *domains) {
            if (!topo_.declare(domains)) {
                std::fprintf(stderr, "fatal: TOMOKV_L3_DOMAINS '%s' invalid\n", domains);
                return false;
            }
        } else if (!topo_.discover()) {
            std::fprintf(stderr, "fatal: could not discover any allowed cpu\n");
            return false;
        }
        if (!topo_.discover_thread_siblings()) {
            std::fprintf(stderr, "fatal: could not read Linux thread_siblings_list topology\n");
            return false;
        }
        smt_mode_ = topo_.allowed_sibling_pairs() != 0;
        bool placed = false;
        if (!thread_mode_split(cfg.thread_mode)) {
            placed = placement_.build_fused(topo_, cfg.place);
        } else {
            // Default split divides allowed CPUs evenly between IO and EX; IO receives
            // the odd remainder. SMT mode assigns complete sibling pairs.
            uint32_t di = cfg.even_ifid, de = cfg.even_ex;
            if (!cfg.place && !(di | de)) {
                uint32_t n = 0;
                for (uint32_t d = 0; d < topo_.ndomains(); d++)
                    n += static_cast<uint32_t>(topo_.cpus_in(d).size());
                if (smt_mode_) {
                    n = 2 * topo_.allowed_sibling_pairs();
                    de = (n / 4) * 2;
                } else
                    de = n / 2;
                di = n - de;
            }
            placed = cfg.place ? placement_.build_explicit(topo_, cfg.place)
                               : placement_.build_even(topo_, di, de, smt_mode_ != 0);
        }
        if (!placed) return false;
        if (!placement_.configure_smt_units(topo_, smt_mode_ != 0)) return false;
        if (!placement_.reserve_runtime_roles(placement_.total_threads())) return false;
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
    bool init(const Config& cfg, const AofReplayPlan* aof_replay = nullptr) {
        // Phase 1: validate prepared geometry and seed live configuration/admission state.
        if (placement_.total_threads() == 0) {
            std::fprintf(stderr, "server init requires prepare_boot before persistence recovery\n");
            return false;
        }
        cfg_ = cfg;
        if (cfg.strict_order)
            strict_order_counters_ = std::make_unique<StrictOrderCounters[]>(placement_.total_threads());
        if (cfg.wb_policy == 2) {
            wblat_threads_ = std::make_unique<wblat::Thread[]>(kMaxThreads);
            for (unsigned i = 0; i < kMaxThreads; ++i) {
                wblat_threads_[i].threads = wblat_threads_.get();
                wblat_threads_[i].nthreads = placement_.total_threads();
                wblat_threads_[i].scatter_queued = xshard_wb_queued;
            }
        }
        script_time_state_ = std::make_unique<ScriptTimeState>();
        set_script_time_limit(std::strtoll(cfg_process_value(cfg,
            cfg_process_find(Slice("busy-reply-threshold"))), nullptr, 10));
        shutdown_timeout_seconds_.store(cfg_shutdown_timeout(cfg), std::memory_order_relaxed);
        cfg_.reorder = reorder_available() ? cfg_.reorder : 0;
        if (cfg.shards == 0 || cfg.shards > 256) {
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
        live_maxmemory_policy_.store(static_cast<uint8_t>(cfg.maxmemory_policy),
                                     std::memory_order_relaxed);
        live_maxmemory_samples_.store(cfg.maxmemory_samples, std::memory_order_relaxed);
        live_maxclients_.store(cfg.maxclients, std::memory_order_relaxed);
        live_timeout_.store(cfg.timeout, std::memory_order_relaxed);
        client_hz_.configured.store(cfg.hz, std::memory_order_relaxed);
        client_hz_.dynamic.store(cfg.dynamic_hz != 0, std::memory_order_relaxed);
        live_tcp_keepalive_.store(cfg.tcp_keepalive, std::memory_order_relaxed);
        store_client_output_buffer_limits(cfg.client_output_buffer_limits);
        refresh_client_cron_armed();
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
        // Credit capacity derives from resolved shards: 16 per shard, capped at 1024.
        atomic_credits_.init(std::min<uint32_t>(16u * cfg.shards, 1024u));
        script_stage_bytes_ =
            cfg.maxmemory ? std::max<uint64_t>(4ull * 1024 * 1024,
                                               std::min<uint64_t>(cfg.maxmemory / cfg.shards / 16,
                                                                  64ull * 1024 * 1024))
                          : 4ull * 1024 * 1024;
        live_config_version_.store(2, std::memory_order_release);  // even versions are stable
        unix_owner_tid_ =
            cfg.unixsocket && *cfg.unixsocket ? placement_.ifid_threads().front() : UINT32_MAX;
        if (!adjust_open_files_limit()) return false;
        check_tcp_backlog_settings();
        // Shard maps are resolved exactly once at boot; parsing never leaks onto a request path.
        if (!placement_.assign_shard_homes(cfg.shards, cfg.shard_home)) return false;

        // Phase 2: allocate physical shards and their immutable bucket ranges.
        shards_.resize(cfg.shards);
        for (uint32_t i = 0; i < cfg.shards; i++) {
            const uint32_t b0 = Router::uniform_begin(i, cfg.shards);
            const uint32_t b1 = Router::uniform_begin(i + 1, cfg.shards);
            shards_[i] = std::make_unique<Shard>();
            shards_[i]->init(this, static_cast<int32_t>(i), b0, b1, cfg.zc_min,
                             cfg.encodings.type_limits(), cfg.stream_limits);
            shards_[i]->store().set_embed_budget(cfg.embed_budget);
            // Recovery inserts before the first owner pass applies maxmemory: the configured
            // limit must already choose the string layout (FlatStore::string_should_embed).
            shards_[i]->store().set_embed_memory_limit(
                cfg.maxmemory ? std::max<uint64_t>(1, cfg.maxmemory / cfg.shards) : 0);
            if (key_lb_signals_enabled() && !shards_[i]->enable_lb_signals()) {
                std::fprintf(stderr, "fatal: could not allocate weighted-placement signals\n");
                return false;
            }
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
        if (thread_mode() == ThreadMode::Fused)
            fused_drain_budgets_ = std::make_unique<FusedDrainBudget[]>(nthreads);
#if TOMO_STRICT_BUILD
        ord_configure(nthreads);
#endif
        if (cfg.accept_balance) {
            accept_inflight_.reset(new (std::nothrow) std::atomic<uint32_t>[nthreads]{});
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
#if TOMO_SPLIT_BUILD
        if (!flipctl_.init(cfg.thread_mode == ThreadMode::Split && cfg.flip_auto != 0, nthreads)) {
            std::fprintf(stderr, "fatal: could not allocate flip controller state\n");
            return false;
        }
#endif
        threads_.resize(nthreads);
        // One consumer per physical worker, plus the serialized ownership-transfer coordinator.
        live_config_mailboxes_.reset(new (std::nothrow) LiveConfigMailbox[nthreads + 1]);
        if (!live_config_mailboxes_) {
            std::fprintf(stderr, "fatal: could not allocate live configuration mailboxes\n");
            return false;
        }
        live_config_committed_ = capture_live_config(2);
        for (uint32_t i = 0; i <= nthreads; i++)
            live_config_mailboxes_[i].init(live_config_committed_);
        for (uint32_t i = 0; i < nthreads; i++) {
            threads_[i] = std::make_unique<ThreadCtx>();
            // Only the enabled flip controller arms its fingerprint writer. With
            // flip-auto off or in 1s it performs no fingerprint stores; the enabled
            // sampler uses the policy supplied by flip_fingerprint_window.
#if TOMO_SPLIT_BUILD
            threads_[i]->init(i, placement_.role_of(i), nthreads, 0,
                              flip_fingerprint_window(flipctl_.enabled()));
#else
            threads_[i]->init(i, placement_.role_of(i), nthreads, 0);
#endif
            threads_[i]->init_command_counts(command_registry_size());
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
            for (const auto& shard : shards_) {
                if (!shard->store().prepare_read_local()) {
                    std::fprintf(stderr, "fatal: could not allocate read-local store state\n");
                    return false;
                }
                if (!shard->store().prepare_read_local_hash_views(kHashViewAutoSlots)) {
                    std::fprintf(stderr, "fatal: could not allocate hash read views\n");
                    return false;
                }
            }
        }
        if (cfg_.reorder) {
#ifdef TOMO_R7_WITNESS
            if (cfg_.reorder) TOMO_R7_ALLOC();
#endif
            reorder_learn_storage_ = std::make_unique<r7::ReorderLearn>(nthreads);
            for (unsigned i = 0; i < command_registry_size(); ++i)
                if (const auto* spec = command_registry_at(i)) reorder_learn_storage_->register_command(*spec);
            held_owners_.reset(new (std::nothrow) r7::HeldOwner[nthreads]);
            if (!held_owners_) return false;
            mode_schedule_stats_.reset(new (std::nothrow) ModeScheduleStats[nthreads]);
            if (!mode_schedule_stats_) {
                std::fprintf(stderr, "fatal: could not allocate schedule witnesses\n");
                return false;
            }
        }
        if (lb_controller_enabled()) {
            lb_policy_ = std::make_unique<LbAutotune>();
            lb_plan_ = std::make_unique<LbPlan>();
            lb_policy_->last_fold_ns = now_ns();
            lb_policy_->bucket_fold_ns = lb_policy_->last_fold_ns;
        }
        if (key_lb_signals_enabled()) {
            try {
                lb_bucket_last_samples_.assign(kNumBuckets, 0);
                lb_bucket_weight_.assign(kNumBuckets, 0.0);
                lb_shard_last_move_ms_.assign(cfg.shards, 0);
                lb_policy_->shards.resize(cfg.shards);
                lb_key_damping_init();
            } catch (const std::bad_alloc&) {
                std::fprintf(stderr, "fatal: could not allocate weighted key-placement windows\n");
                return false;
            }
        }
        if (lb_controller_enabled()) {
            try {
                lb_thread_last_busy_.assign(nthreads, 0);
                lb_thread_last_idle_.assign(nthreads, 0);
                lb_thread_occupancy_.assign(nthreads, 0.0);
            } catch (const std::bad_alloc&) {
                std::fprintf(stderr, "fatal: could not allocate shared LB windows\n");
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
#if TOMO_SPLIT_BUILD
        flip_target_io_.store(static_cast<uint32_t>(placement_.ifid_threads().size()),
                              std::memory_order_relaxed);
        flip_target_ex_.store(static_cast<uint32_t>(placement_.ex_threads().size()),
                              std::memory_order_relaxed);
#endif

        // Phase 4: bind initial owners/routes, then snapshot and AOF state.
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
        snapshot_.init(nthreads, cfg.shards, static_cast<uint32_t>(placement_.ex_threads().size()),
                       cfg.dir, cfg.dbfilename, persistence_engine(cfg));
        aof_.init(*this, cfg, nthreads, cfg.shards, placement_.ifid_threads().back(), aof_replay);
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
    void set_script_time_limit(int64_t ms) {
        for (auto& cell : script_time_state_->limits) cell.store(ms, std::memory_order_relaxed);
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
        auto& slot = script_time_state_->running[tid < 128 ? tid : 128];
        std::lock_guard lock(slot.mu);
        slot.start = start & ~uint64_t(15);
        slot.argv = std::move(argv);
    }
    // FUNCTION STATS (Redis functionStatsCommand): 1 while an EVAL body is past the busy
    // threshold (BUSY), 2 with the busy function's command and elapsed ms, 0 otherwise.
    int script_running_command(std::vector<std::string>& argv, uint64_t& duration_ms) const {
        const auto now = now_ns();
        int found = 0;
        for (uint32_t tid = 0; tid < 129; ++tid) {
            const auto state = script_time_state_->active[tid].load(std::memory_order_acquire);
            const auto start = state & ~uint64_t(15);
            const auto limit = script_time_limit(tid);
            if (!(state & 1) || limit <= 0 || now < start || (now - start) / 1000000 < uint64_t(limit))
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
            if (cell.compare_exchange_weak(state, state | 2, std::memory_order_acq_rel)) return true;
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
    uint32_t script_busy_count(uint32_t worker = 129) const {
        uint32_t count = 0;
        const auto now = now_ns();
        for (uint32_t tid = 0; tid < 129; ++tid) {
            if (worker < 129 && worker != tid) continue;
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
        for (uint32_t tid = 0; tid < 129; ++tid) {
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
                if (state & 4) { accepted = true; break; }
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
        for (const auto& cell : script_time_state_->kills) count += cell.load(std::memory_order_relaxed);
        return count;
    }
    uint64_t script_kill_refused_written() const {
        uint64_t count = 0;
        for (const auto& cell : script_time_state_->refused) count += cell.load(std::memory_order_relaxed);
        return count;
    }
    // Boot-owned; absent entirely when --reorder 0 selects ordinary role bodies.
    r7::ReorderLearn* reorder_learning() const { return reorder_learn_storage_.get(); }
    std::string reorder_learning_debug(bool table) const {
        auto* p = reorder_learn_storage_.get();
        return p ? p->debug(table) : std::string();
    }

    // A compile-time constant in the default build (fused is its only mode), so every
    // split-mode branch on it folds away; tomokv-split reads the boot setting.
    ThreadMode thread_mode() const { return kSplitBuild ? cfg_.thread_mode : ThreadMode::Fused; }
    WbByteRow& wb_byte_row(uint32_t tid) { return wb_byte_rows_[tid]; }
    void wb_byte_stats(std::string& body) const {
        const char* names[] = {"complete", "half", "units", "large", "single", "deferred", "other", "held"};
        for (unsigned i = 0; i < static_cast<unsigned>(wb_rule::Reason::Count); ++i) {
            uint64_t sum = 0;
            for (uint32_t t = 0; t < nthreads(); ++t)
                sum += wb_byte_rows_[t].reasons[i].load(std::memory_order_relaxed);
            body += std::string(i == static_cast<unsigned>(wb_rule::Reason::Deferred)
                                    ? "wb_visits_" : "wb_served_") +
                    names[i] + ":" + std::to_string(sum) + "\r\n";
        }
    }
    void wb_policy_info(std::string& body) const {
        wb_rule::info(body, cfg_.wb_policy, cfg_.wb_small_pipe, cfg_.wb_complete_visits,
                      cfg_.wb_complete_wait_us);
        wblat::info(body, wblat_threads_.get(), nthreads());
    }
    wblat::Thread* wb_group_thread(unsigned tid) { return wblat_threads_ ? &wblat_threads_[tid] : nullptr; }
    const char* thread_mode_name() const {
        return thread_mode() == ThreadMode::Fused ? "1s" : "2s";
    }

    bool key_lb_signals_enabled() const { return cfg_.key_lb != 0; }
    bool client_lb_signals_enabled() const { return cfg_.client_lb != 0; }
    bool lb_controller_enabled() const {
        return key_lb_signals_enabled() || client_lb_signals_enabled();
    }

    uint32_t lb_sample_rate() const {
        return lb_policy_ ? lb_policy_->sample_rate.load(std::memory_order_relaxed) : 0;
    }
    static constexpr uint32_t lb_tick_ms() { return LbAutotune::kTickMs; }
    void lb_key_damping_init();
    void lb_key_damping_info(std::string& out) const;

    bool smt_units_enabled() const { return smt_mode_; }

#if TOMO_SPLIT_BUILD
    bool flipctl_available() const { return cfg_.thread_mode == ThreadMode::Split; }
    bool flipctl_enabled() const { return flipctl_.enabled(); }
    uint32_t flipctl_tick_ms() const { return LbAutotune::kTickMs; }
    bool flipctl_tick(uint64_t now_ms) { return flipctl_.tick(*this, now_ms); }
    uint32_t flipctl_signal_sample_rate() const { return flipctl_.signal_sample_rate(); }
    uint32_t effective_age_sample_rate() const { return flipctl_signal_sample_rate(); }
    void flipctl_force_trigger() { flipctl_.request_forced_trigger(); }
    uint32_t flipctl_wait_ms() const { return flipctl_.wait_ms(flipctl_tick_ms()); }
    bool flipctl_debug_seek(uint32_t target_io, bool force, std::string& error) {
        return flipctl_.debug_seek(target_io, force, error);
    }
    void flipctl_debug_cost(double commands_per_client) {
        flipctl_.debug_cost(commands_per_client);
    }
    FlipctlReport flipctl_report() const { return flipctl_.report(); }
    std::string flipctl_debug_dump() const {
        if (flipctl_available()) return flipctl_.debug_dump();
        return "state=unavailable\nphase=fused\navailable=0\n"
               "thread_mode=1s\nreason=threads_are_fused\n"
               "fused_threads=" +
               std::to_string(nthreads()) +
               "\nclient_threads=" + std::to_string(client_serving_thread_count()) +
               "\nowner_threads=" + std::to_string(shard_owner_count()) + "\n";
    }
#else
    // No FLIP controller: enqueue-age sampling is never armed.
    static constexpr uint32_t effective_age_sample_rate() { return 0; }
#endif

    // Client observations are gathered by the connection owner once per second. ROB dispatch
    // deltas are the operation-rate signal; live in-flight depth is a floor so a deep connection
    // that is temporarily backpressured does not look idle. The state is keyed by connection id,
    // hence survives an IO ownership move without turning that move into a signal discontinuity.
    void lb_publish_client_observations(uint32_t owner,
                                        const std::vector<LbClientObservation>& observations) {
        if (!client_lb_signals_enabled() || owner >= nthreads()) return;
        std::lock_guard<std::mutex> lock(lb_signal_mu_);
        double total = 0;
        for (const LbClientObservation& observation : observations) {
            LbClientSignal& signal = lb_clients_[observation.id];
            const uint64_t delta = observation.dispatched_ops - signal.last_ops;
            signal.last_ops = observation.dispatched_ops;
            const double sample = std::max<double>(delta, observation.pipeline_depth);
            signal.weight =
                signal.owner == UINT32_MAX ? sample : 0.25 * sample + 0.75 * signal.weight;
            signal.owner = owner;
            total += signal.weight;
        }
        lb_client_owner_weight_[owner].store(static_cast<uint64_t>(total * 1024.0 + 0.5),
                                             std::memory_order_release);
    }
    // Connection teardown removes client history under lb_signal_mu_. Keep this
    // noinline so the cold mutex/erase body does not consume notification callers'
    // inline budgets or alter unrelated atomic-scatter code layout.
    [[gnu::noinline]] void lb_forget_client(uint64_t id) {
        if (!client_lb_signals_enabled()) return;
        std::lock_guard<std::mutex> lock(lb_signal_mu_);
        lb_clients_.erase(id);
    }
    double lb_client_weight(uint64_t id) const {
        if (!client_lb_signals_enabled()) return 0.0;
        std::lock_guard<std::mutex> lock(lb_signal_mu_);
        const auto found = lb_clients_.find(id);
        return found == lb_clients_.end() ? 0.0 : found->second.weight;
    }

    // The admission fold reads shard counter publications and loop counters.
    // It does not walk stores/buckets, allocate, expire keys or add request-path writers.
    void lb_fold_signals(uint64_t now = now_ns()) {
        if (!lb_controller_enabled()) return;
        std::lock_guard<std::mutex> lock(lb_signal_mu_);
        if (key_lb_signals_enabled()) {
            uint64_t visits = 0;
            const double elapsed = now > lb_policy_->last_fold_ns
                                       ? double(now - lb_policy_->last_fold_ns)
                                       : LbAutotune::kTickMs * 1000000.0;
            const double scale = LbAutotune::kTickMs * 1000000.0 / elapsed;
            const uint32_t ticks =
                std::min(lb_policy_->window_ticks + 1, LbAutotune::kDecisionTicks);
            for (uint32_t sid = 0; sid < nshards(); sid++) {
                const Shard& physical = shard(static_cast<int32_t>(sid));
                auto& window = lb_policy_->shards[sid];
                const uint64_t current = __atomic_load_n(&physical.stats().ops, __ATOMIC_RELAXED);
                const uint64_t delta = current - window.last_ops;
                window.last_ops = current;
                visits += delta;
                window.ticks[lb_policy_->window_slot] = double(delta) * scale;
                window.weight = 0;
                for (double count : window.ticks) window.weight += count / ticks;
            }
            lb_policy_->window_ticks = ticks;
            lb_policy_->window_slot = (lb_policy_->window_slot + 1) % LbAutotune::kDecisionTicks;
            // Shard execution counts proxy key visits. Multi-key and retried fragments
            // can alter the achieved sample count; each sampled visit carries its latched
            // rate. Count live eligible owners, including empty destinations, so FLIP
            // does not leave the sample budget tied to boot geometry.
            uint32_t owners = 0;
            for (uint32_t tid = 0; tid < nthreads(); tid++) owners += owns_shards(tid);
            lb_policy_->observe_visits(visits, now, owners);
        }
        // Occupancy is booked busy / (busy + idle), smoothed below. IO covers its
        // whole loop tenure; EX counts productive/empty passes. FLIP selection and INFO
        // use this fold. cpu_ns is excluded: scheduled spinning need not be useful work.
        for (uint32_t tid = 0; tid < nthreads(); tid++) {
            const LoopSignals& signal = thread(tid).sig();
            const uint64_t busy = __atomic_load_n(&signal.busy_ns, __ATOMIC_RELAXED);
            const uint64_t idle = __atomic_load_n(&signal.idle_ns, __ATOMIC_RELAXED);
            const uint64_t db = busy - lb_thread_last_busy_[tid];
            const uint64_t di = idle - lb_thread_last_idle_[tid];
            lb_thread_last_busy_[tid] = busy;
            lb_thread_last_idle_[tid] = idle;
            const double occupancy =
                db + di ? static_cast<double>(db) / static_cast<double>(db + di) : 0.0;
            lb_thread_occupancy_[tid] = lb_occupancy_primed_
                                            ? 0.25 * occupancy + 0.75 * lb_thread_occupancy_[tid]
                                            : occupancy;
        }
        lb_occupancy_primed_ = true;
    }

    uint64_t lb_bucket_gathers() const {
        return lb_policy_ ? lb_policy_->bucket_gathers.load(std::memory_order_relaxed) : 0;
    }
    // Only admitted key/FLIP plans gather detailed evidence. One lock and one bucket pass
    // combine fold, shard weight/bytes, and the indivisible hot-bucket check. A skipped beat
    // does not turn accumulated samples into a one-second rate or extend EWMA retention.
    bool lb_gather_key_evidence(std::vector<WeightedLbItem>& items, uint64_t now_ms,
                                uint64_t cooldown_ms) {
        if (!key_lb_signals_enabled()) return false;
        items.reserve(nshards());
        std::lock_guard<std::mutex> lock(lb_signal_mu_);
        lb_policy_->bucket_gathers.fetch_add(1, std::memory_order_relaxed);
        const uint64_t now = now_ms * 1000000;
        const double elapsed = now > lb_policy_->bucket_fold_ns
                                   ? double(now - lb_policy_->bucket_fold_ns)
                                   : LbAutotune::kTickMs * 1000000.0;
        const double scale = LbAutotune::kTickMs * 1000000.0 / elapsed;
        const double retain =
            lb_bucket_primed_ ? std::pow(0.75, elapsed / (LbAutotune::kTickMs * 1000000.0)) : 0;
        double total = 0, hottest = 0;
        for (uint32_t sid = 0; sid < nshards(); sid++) {
            const Shard& physical = shard(static_cast<int32_t>(sid));
            double weight = 0;
            uint64_t bytes = 0;
            for (uint32_t bucket = physical.bucket_begin(); bucket < physical.bucket_end();
                 bucket++) {
                const uint32_t current = physical.lb_bucket_samples(bucket);
                const uint32_t delta = current - lb_bucket_last_samples_[bucket];
                lb_bucket_last_samples_[bucket] = current;
                double& sample = lb_bucket_weight_[bucket];
                sample = (1 - retain) * double(delta) * scale + retain * sample;
                weight += sample;
                hottest = std::max(hottest, sample);
                bytes += physical.lb_bucket_bytes(bucket);
            }
            total += weight;
            const uint64_t moved = lb_shard_last_move_ms_[sid];
            items.push_back({sid, worker_of_shard(static_cast<int32_t>(sid)), weight,
                             moved && now_ms - moved < cooldown_ms, static_cast<double>(bytes)});
        }
        lb_bucket_primed_ = true;
        lb_policy_->bucket_fold_ns = now;
        return total > 0 && hottest * 2.0 > total;
    }
    double lb_thread_occupancy(uint32_t tid) const {
        if (tid >= lb_thread_occupancy_.size()) return 0.0;
        std::lock_guard<std::mutex> lock(lb_signal_mu_);
        return lb_thread_occupancy_[tid];
    }
    const Topology& topo() const { return topo_; }
    Placement& placement() { return placement_; }
    Router& router() { return router_; }
    Shard& shard(int32_t i) { return *shards_[i]; }
    const Shard& shard(int32_t i) const { return *shards_[i]; }
    ThreadCtx& thread(uint32_t i) { return *threads_[i]; }
    uint32_t nthreads() const { return static_cast<uint32_t>(threads_.size()); }
    uint32_t nshards() const { return static_cast<uint32_t>(shards_.size()); }
    SnapshotManager& snapshot() { return snapshot_; }
    const SnapshotManager& snapshot() const { return snapshot_; }
    AofManager& aof() { return aof_; }
    const AofManager& aof() const { return aof_; }
    const ThreadCtx& thread(uint32_t i) const { return *threads_[i]; }

    // Role is the split-mode loop state and deliberately remains Ifid/Ex. Capabilities are the
    // mode-independent truth used by cold control/reporting surfaces: a fused thread serves
    // clients AND owns shards even though its operational loop role is encoded as Ifid.
    bool serves_clients(Role role) const {
        return role != Role::Idle && (thread_mode() == ThreadMode::Fused || role == Role::Ifid);
    }
    bool owns_shards(Role role) const {
        return role != Role::Idle && (thread_mode() == ThreadMode::Fused || role == Role::Ex);
    }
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

    ModeScheduleStats& mode_schedule_stats(uint32_t tid) { return mode_schedule_stats_[tid]; }
    const ModeScheduleStats* mode_schedule_stats() const { return mode_schedule_stats_.get(); }

    static bool read_local_enabled(const Config& cfg) {
        // Fused schedules consume local captures before publishing QSBR.
        return cfg.read_local != 0;
    }
    bool read_local_enabled() const { return read_local_enabled(cfg_); }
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

    uint32_t role_count(Role role, bool ready = false) const {
        uint32_t count = 0;
        for (const auto& thread : threads_)
            if ((ready ? thread->ready_role() : thread->role()) == role) count++;
        return count;
    }

#if TOMO_SPLIT_BUILD
    FlipReport flip_report() const {
        FlipReport report;
        report.live_io = role_count(Role::Ifid, true);
        report.live_ex = role_count(Role::Ex, true);
        report.target_io = flip_target_io_.load(std::memory_order_acquire);
        report.target_ex = flip_target_ex_.load(std::memory_order_acquire);
        report.smt_mode = smt_mode_;
        report.unit_threads = smt_mode_ ? 2u : 1u;
        uint32_t buckets[kMaxThreads] = {};
        for (uint32_t sid = 0; sid < nshards(); sid++) {
            const uint32_t owner = worker_of_shard(static_cast<int32_t>(sid));
            if (owner < nthreads()) buckets[owner]++;
        }
        report.bucket_min = UINT32_MAX;
        report.client_min = UINT32_MAX;
        for (uint32_t tid = 0; tid < nthreads(); tid++) {
            if (thread(tid).ready_role() == Role::Ex) {
                report.bucket_min = std::min(report.bucket_min, buckets[tid]);
                report.bucket_max = std::max(report.bucket_max, buckets[tid]);
            }
            if (thread(tid).ready_role() == Role::Ifid) {
                const uint32_t clients = thread(tid).client_count();
                report.client_min = std::min(report.client_min, clients);
                report.client_max = std::max(report.client_max, clients);
            }
        }
        if (report.bucket_min == UINT32_MAX) report.bucket_min = 0;
        if (report.client_min == UINT32_MAX) report.client_min = 0;
        report.last_transfers = flip_last_transfers_.load(std::memory_order_relaxed);
        report.moving = flip_stage_.load(std::memory_order_acquire) != FlipStage::Idle;
        return report;
    }
#endif

    FlipStage flip_stage() const { return flip_stage_.load(std::memory_order_acquire); }
    uint64_t flip_epoch() const { return flip_epoch_.load(std::memory_order_acquire); }
    bool flip_dispatch_paused() const { return flip_stage() != FlipStage::Idle; }
    LbStage lb_stage() const { return lb_stage_.load(std::memory_order_acquire); }
    uint64_t lb_epoch() const { return lb_epoch_.load(std::memory_order_acquire); }
    bool lb_dispatch_paused() const {
        const LbStage stage = lb_stage();
        return stage == LbStage::IoDrain || stage == LbStage::ExDrain;
    }
    bool placement_transition_active() const {
        return flip_dispatch_paused() || lb_stage() != LbStage::Idle;
    }
    uint32_t lb_coordinator() const { return lb_coordinator_.load(std::memory_order_relaxed); }
    // The io thread that owns the unix listener (UINT32_MAX without --unixsocket). Latched once
    // in init(); both boot paths and the FLIP candidate filter read this one value.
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
    // immutable until the read scope ends, even if FLIP/timeout withdraws the drain.
    LbClientMove lb_client_move() const { return lb_client_move_; }
    // One maximum deep-service allowance for BOTH shard drains. A whole
    // non-preemptible LPOS can outlast it, so any IO may end the attempt.
    uint64_t lb_move_timeout_ns(bool client) const {
        return !client && held_owners_ ? 4 * kLongYieldQuantumNs : LbAutotune::kMoveTimeoutNs;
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
    uint64_t lb_ticks() const { return lb_ticks_.load(std::memory_order_relaxed); }
    uint64_t lb_bucket_moves() const { return lb_bucket_moves_.load(std::memory_order_relaxed); }
    uint64_t lb_client_moves() const { return lb_client_moves_.load(std::memory_order_relaxed); }
    uint64_t lb_bucket_cross_domain_moves() const {
        return lb_bucket_cross_domain_moves_.load(std::memory_order_relaxed);
    }
    uint64_t lb_client_cross_domain_moves() const {
        return lb_client_cross_domain_moves_.load(std::memory_order_relaxed);
    }
    uint64_t lb_no_candidate() const { return lb_no_candidate_.load(std::memory_order_relaxed); }
    uint64_t lb_hysteresis_refused() const {
        return lb_hysteresis_refused_.load(std::memory_order_relaxed);
    }
    uint64_t lb_cooldown_refused() const {
        return lb_cooldown_refused_.load(std::memory_order_relaxed);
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
    uint64_t lb_hot_bucket_refused() const {
        return lb_hot_bucket_refused_.load(std::memory_order_relaxed);
    }
    double lb_bucket_weight_spread_current() const {
        return lb_bucket_weight_spread_current_.load(std::memory_order_relaxed) / 1024.0;
    }
    double lb_bucket_weight_spread_before() const {
        return lb_bucket_weight_spread_before_.load(std::memory_order_relaxed) / 1024.0;
    }
    double lb_bucket_weight_spread_after() const {
        return lb_bucket_weight_spread_after_.load(std::memory_order_relaxed) / 1024.0;
    }
    double lb_client_weight_spread_current() const {
        return lb_client_weight_spread_current_.load(std::memory_order_relaxed) / 1024.0;
    }
    double lb_client_weight_spread_before() const {
        return lb_client_weight_spread_before_.load(std::memory_order_relaxed) / 1024.0;
    }
    double lb_client_weight_spread_after() const {
        return lb_client_weight_spread_after_.load(std::memory_order_relaxed) / 1024.0;
    }
    uint64_t lb_bucket_bytes_spread_current() const {
        return lb_bucket_bytes_spread_current_.load(std::memory_order_relaxed);
    }
    uint64_t lb_bucket_bytes_spread_before() const {
        return lb_bucket_bytes_spread_before_.load(std::memory_order_relaxed);
    }
    uint64_t lb_bucket_bytes_spread_after() const {
        return lb_bucket_bytes_spread_after_.load(std::memory_order_relaxed);
    }
    // Serializes only the two publication edges which begin a snapshot or a FLIP. The long-running
    // operations never hold this mutex: after either publishes Preparing/Planning, the other's
    // atomic state check is sufficient to refuse it.
    std::mutex& shape_transition_mutex() { return shape_transition_mu_; }
#if TOMO_SPLIT_BUILD  // FLIP maneuver counters (tomokv-split)
    uint32_t flip_coordinator() const { return flip_coordinator_; }
    uint32_t flip_target_io() const { return flip_target_io_.load(std::memory_order_acquire); }
    uint32_t flip_target_ex() const { return flip_target_ex_.load(std::memory_order_acquire); }
    uint64_t flip_completed() const { return flip_completed_.load(std::memory_order_relaxed); }
    uint64_t flip_refused() const { return flip_refused_.load(std::memory_order_relaxed); }
    uint64_t flip_last_transfers() const {
        return flip_last_transfers_.load(std::memory_order_relaxed);
    }
    uint64_t flip_clients_transferred() const {
        return flip_clients_transferred_.load(std::memory_order_relaxed);
    }
    uint64_t flip_skipped_class(unsigned kind) const {
        return flip_skipped_class_[kind].load(std::memory_order_relaxed);
    }
    uint64_t flip_refused_class(unsigned kind) const {
        return flip_refused_class_[kind].load(std::memory_order_relaxed);
    }
    void flip_note_immovable_refusal(unsigned kind, const char* reason);
    bool flip_blocked_dispatch_allowed(uint32_t tid) const;
    uint64_t flip_late_output() const { return flip_late_output_.load(std::memory_order_relaxed); }
    uint64_t flip_output_transferred() const {
        return flip_output_transferred_.load(std::memory_order_relaxed);
    }
    uint64_t flip_session_clients_transferred() const {
        return flip_session_clients_transferred_.load(std::memory_order_relaxed);
    }
    uint64_t flip_refused_s2() const { return flip_refused_s2_.load(std::memory_order_relaxed); }
    uint64_t flip_refused_close() const {
        return flip_refused_close_.load(std::memory_order_relaxed);
    }
    void flip_note_session_transferred() {
        flip_session_clients_transferred_.fetch_add(1, std::memory_order_relaxed);
    }
    // One reason/counter per refused episode. A close racing ClientCommit either
    // wins this lock and requests rollback, or holds its pin until completion.
    // Cleanup must not publish into executor lanes that have already acknowledged.
    void flip_note_session_refusal(bool s2) {
        std::lock_guard<std::mutex> lock(flip_error_mu_);
        const auto stage = flip_stage();
        if (stage < FlipStage::IoDrain || stage >= FlipStage::ClientCommit) return;
        bool expected = false;
        if (!flip_failed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            return;
        flip_error_ = s2 ? "ERR FLIP refused: prepared but unpublished MULTI/WATCH state"
                         : "ERR FLIP refused: a pinned connection closed";
        (s2 ? flip_refused_s2_ : flip_refused_close_).fetch_add(1, std::memory_order_relaxed);
    }
    double flip_bucket_weight_spread_before() const {
        return flip_bucket_weight_spread_before_.load(std::memory_order_relaxed) / 1024.0;
    }
    double flip_bucket_weight_spread_after() const {
        return flip_bucket_weight_spread_after_.load(std::memory_order_relaxed) / 1024.0;
    }
    double flip_client_weight_spread_before() const {
        return flip_client_weight_spread_before_.load(std::memory_order_relaxed) / 1024.0;
    }
    double flip_client_weight_spread_after() const {
        return flip_client_weight_spread_after_.load(std::memory_order_relaxed) / 1024.0;
    }
    uint64_t flip_bucket_bytes_spread_before() const {
        return flip_bucket_bytes_spread_before_.load(std::memory_order_relaxed);
    }
    uint64_t flip_bucket_bytes_spread_after() const {
        return flip_bucket_bytes_spread_after_.load(std::memory_order_relaxed);
    }
    void flip_note_client_transferred(uint64_t id, uint32_t destination) {
        flip_clients_transferred_.fetch_add(1, std::memory_order_relaxed);
        if (flip_stage() != FlipStage::Idle)
            flip_active_transfers_.fetch_add(1, std::memory_order_relaxed);
        if (client_lb_signals_enabled()) {
            std::lock_guard<std::mutex> lock(lb_signal_mu_);
            const auto found = lb_clients_.find(id);
            if (found != lb_clients_.end()) found->second.owner = destination;
        }
    }
    void flip_note_refused() { flip_refused_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t flip_conservation_checks() const {
        return flip_conservation_checks_.load(std::memory_order_relaxed);
    }
    uint64_t flip_conservation_violations() const {
        return flip_conservation_violations_.load(std::memory_order_relaxed);
    }
#endif
    void set_loading(bool loading) { loading_.store(loading ? 1u : 0u, std::memory_order_release); }
    bool loading_begin() {
        // Runtime DEBUG loads and placement transitions use the same short admission edge as
        // snapshots. This makes "refuse while loading" exact even when two IO owners parse the
        // commands concurrently.
        std::lock_guard<std::mutex> transition_lock(shape_transition_mu_);
        if (placement_transition_active()) return false;
        loading_.fetch_add(1, std::memory_order_acq_rel);
        return true;
    }
    void loading_end() {
        if (loading_.fetch_sub(1, std::memory_order_acq_rel) == 0) std::abort();
    }
    bool loading() const { return loading_.load(std::memory_order_acquire) != 0; }

#if TOMO_SPLIT_BUILD  // FLIP plan accessors (tomokv-split)
    bool flip_is_candidate(uint32_t tid) const {
        return tid < nthreads() && flip_convert_[tid] != Role::Idle;
    }
    Role flip_candidate_target(uint32_t tid) const {
        return tid < nthreads() ? flip_convert_[tid] : Role::Idle;
    }
    Role flip_final_role(uint32_t tid) const {
        if (tid >= nthreads()) return Role::Idle;
        return flip_convert_[tid] == Role::Idle ? thread(tid).role() : flip_convert_[tid];
    }
    uint32_t flip_incoming_clients(uint32_t tid) const {
        return tid < nthreads() ? flip_incoming_clients_[tid].load(std::memory_order_acquire) : 0;
    }
    uint32_t flip_client_destination(uint32_t source, uint32_t ordinal) const {
        if (source >= nthreads() || ordinal >= flip_client_destinations_[source].size())
            return UINT32_MAX;
        return flip_client_destinations_[source][ordinal];
    }
    // Only the source IO reads its own row, at ClientPrepare. Every planned Client* stays allocated
    // until then: the source holds each close before it leaves ThreadCtx::clients from its IoDrain
    // acknowledgement on (IoLoop::flip_close_pin_), so no planned connection can be reaped.
    Client* flip_client_at(uint32_t source, uint32_t ordinal) const {
        if (source >= nthreads() || ordinal >= flip_client_plan_[source].size()) return nullptr;
        return flip_client_plan_[source][ordinal];
    }
    uint32_t flip_client_quota(uint32_t tid) const {
        return tid < nthreads() ? flip_client_quota_[tid].load(std::memory_order_acquire) : 0;
    }
    // A planned connection that was already closing at its source's ClientPrepare never moves.
    // Its destination expects one connection fewer; a surviving source keeps it (pinned until the
    // FLIP retires), while a converting source finishes its close before ClientInstall.
    void flip_drop_planned_client(uint32_t source, uint32_t destination, bool source_keeps) {
        if (source >= nthreads() || destination >= nthreads()) std::abort();
        if (flip_client_quota_[destination].fetch_sub(1, std::memory_order_relaxed) == 0)
            std::abort();
        if (source_keeps) flip_client_quota_[source].fetch_add(1, std::memory_order_relaxed);
        flip_dropped_client_transfers_.fetch_add(1, std::memory_order_relaxed);
    }
    // The source's own row is private to it from ClientPrepare on; a forgotten entry is never
    // dereferenced again, so a dropped connection may finish closing and be reaped.
    void flip_forget_planned_client(uint32_t source, uint32_t ordinal) {
        if (source >= nthreads() || ordinal >= flip_client_plan_[source].size()) std::abort();
        flip_client_plan_[source][ordinal] = nullptr;
    }
#endif
    // Signal-safe read of a pending SIGTERM/SIGINT stop that the save cron has not yet served.
    bool signal_shutdown_pending() const {
        return live_save_armed_.load(std::memory_order_acquire) & kSignalShutdown;
    }
#if TOMO_SPLIT_BUILD  // FLIP planning (tomokv-split)
    uint32_t flip_shard_destination(uint32_t sid) const {
        return sid < nshards() ? flip_shard_destination_[sid] : UINT32_MAX;
    }
    void flip_note_bucket_transferred() {
        if (flip_stage() == FlipStage::Idle) std::abort();
        flip_active_transfers_.fetch_add(1, std::memory_order_relaxed);
    }
    // Called after acquiring every IoDrain ack: no acceptor can create another
    // reservation, but a handoff posted after its target's ack may still be landing.
    // Acquire each landing release before the coordinator reads private client vectors.
    // The disabled knob has no array and needs neither a scan nor an allocation.
    bool flip_accept_handoffs_drained() const {
        if (!accept_inflight_) return true;
        uint64_t pending = 0;
        for (uint32_t tid : placement_.ifid_threads()) pending += accept_inflight(tid);
        return pending == 0;
    }

    // The FLIP coordinator builds client assignments after acquiring every IoDrain ack
    // and observing zero outstanding accept reservations. IO client vectors then remain
    // frozen and close-pinned until plan publication;
    // coordinator_client is borrowed and, if present, stays on its source. This writes
    // Server plan vectors/quotas for a later release stage, without moving clients.
    // Returns false with error on conservation, capacity, partition or allocation failure;
    // partial plan state remains for refusal/rollback. Impossible assignment ids abort.
    bool flip_build_client_plan(Client* coordinator_client, std::string& error) {
        if (!flip_surviving_io_count_) {
            error = "ERR FLIP would leave no connection owner";
            return false;
        }

        uint64_t total64 = 0;
        for (uint32_t tid = 0; tid < nthreads(); tid++) {
            if (thread(tid).role() != Role::Ifid) continue;
            total64 += thread(tid).client_count();
        }
        if (total64 > UINT32_MAX || total64 != live_clients()) {
            error = "ERR FLIP connection ownership count is not conserved";
            return false;
        }
        const uint32_t total = static_cast<uint32_t>(total64);
        // Every IO releases its IoDrain ack after its own accepts, closes, pending
        // handoffs and ordered LB/UNIX moves settle. With accept balancing, another
        // IO may have posted to an already-acked target. The coordinator acquires all
        // acks and waits for those reservations to land before reading these vectors.
        // flip_close_pin_ holds closes before remove_client and new accepted fds are
        // retained. The next vector write follows this plan's IoPrepare publication.
        flip_dropped_client_transfers_.store(0, std::memory_order_relaxed);
        try {
            for (uint32_t tid = 0; tid < nthreads(); tid++) {
                flip_client_destinations_[tid].clear();
                flip_client_plan_[tid].clear();
                flip_client_quota_[tid].store(0, std::memory_order_relaxed);
                flip_incoming_clients_[tid].store(0, std::memory_order_relaxed);
                flip_source_clients_[tid].store(0, std::memory_order_relaxed);
            }
            std::vector<uint32_t> targets(flip_surviving_io_,
                                          flip_surviving_io_ + flip_surviving_io_count_);
            std::vector<WeightedLbItem> items;
            std::vector<Client*> clients;
            items.reserve(total);
            clients.reserve(total);
            const bool weighted_client = client_lb_signals_enabled();
            bool coordinator_seen = coordinator_client == nullptr;
            for (uint32_t owner = 0; owner < nthreads(); owner++) {
                if (thread(owner).role() != Role::Ifid) continue;
                for (Client* client : thread(owner).clients()) {
                    const bool pinned = coordinator_client && client == coordinator_client;
                    coordinator_seen |= pinned;
                    items.push_back({client->id(), owner,
                                     weighted_client ? lb_client_weight(client->id()) : 0.0,
                                     pinned});
                    clients.push_back(client);
                }
            }
            if (items.size() != total || !coordinator_seen) {
                error = "ERR FLIP coordinator connection left the ownership set";
                return false;
            }
            std::vector<WeightedLbAssignment> assignments;
            if (!weighted_lb_partition(items, targets, assignments) ||
                assignments.size() != items.size()) {
                error = "ERR FLIP cannot satisfy weighted client and coordinator constraints";
                return false;
            }

            uint32_t lanes[kMaxThreads][kMaxThreads] = {};
            double before[kMaxThreads] = {};
            double after[kMaxThreads] = {};
            uint32_t planned = 0;
            for (uint32_t i = 0; i < assignments.size(); i++) {
                const WeightedLbAssignment& assignment = assignments[i];
                if (assignment.id != clients[i]->id() || assignment.source >= nthreads() ||
                    assignment.destination >= nthreads())
                    std::abort();
                before[assignment.source] += assignment.weight;
                after[assignment.destination] += assignment.weight;
                flip_client_quota_[assignment.destination].fetch_add(1, std::memory_order_relaxed);
                if (assignment.source == assignment.destination) continue;
                flip_client_plan_[assignment.source].push_back(clients[i]);
                flip_client_destinations_[assignment.source].push_back(assignment.destination);
                lanes[assignment.source][assignment.destination]++;
                flip_incoming_clients_[assignment.destination].fetch_add(1,
                                                                         std::memory_order_relaxed);
                planned++;
            }
            const uint32_t low = total / flip_surviving_io_count_;
            const uint32_t high = low + (total % flip_surviving_io_count_ != 0);
            double before_min = 0, before_max = 0, after_min = 0, after_max = 0;
            bool before_first = true, after_first = true;
            for (uint32_t tid = 0; tid < nthreads(); tid++) {
                if (thread(tid).role() == Role::Ifid) {
                    if (before_first)
                        before_min = before_max = before[tid];
                    else {
                        before_min = std::min(before_min, before[tid]);
                        before_max = std::max(before_max, before[tid]);
                    }
                    before_first = false;
                }
            }
            for (uint32_t target : targets) {
                const uint32_t quota = flip_client_quota_[target].load(std::memory_order_relaxed);
                if (quota < low || quota > high) {
                    error = "ERR FLIP weighted client plan violates count balance";
                    return false;
                }
                if (after_first)
                    after_min = after_max = after[target];
                else {
                    after_min = std::min(after_min, after[target]);
                    after_max = std::max(after_max, after[target]);
                }
                after_first = false;
            }
            flip_client_weight_spread_before_.store(
                static_cast<uint64_t>((before_max - before_min) * 1024.0 + 0.5),
                std::memory_order_relaxed);
            flip_client_weight_spread_after_.store(
                static_cast<uint64_t>((after_max - after_min) * 1024.0 + 0.5),
                std::memory_order_relaxed);
            for (uint32_t source = 0; source < nthreads(); source++) {
                if (flip_client_plan_[source].size() != flip_client_destinations_[source].size())
                    std::abort();
                for (uint32_t destination : targets) {
                    if (lanes[source][destination] >
                        thread(destination).client_transfer_free_slots(source)) {
                        error = "ERR FLIP connection-transfer inbox capacity is insufficient";
                        return false;
                    }
                }
                flip_source_clients_[source].store(
                    static_cast<uint32_t>(flip_client_plan_[source].size()),
                    std::memory_order_relaxed);
            }
            flip_planned_client_transfers_ = planned;
            return true;
        } catch (const std::bad_alloc&) {
            error = "ERR FLIP could not allocate client balance plan";
            return false;
        }
    }
    uint32_t flip_source_clients(uint32_t source) const {
        return source < nthreads() ? flip_source_clients_[source].load(std::memory_order_acquire)
                                   : 0;
    }
    // The FLIP coordinator plans whole-shard moves while ownership is quiesced and
    // flip_convert_ names the proposed roles. Requires an intact one-owner partition
    // and cleared quotas from flip_begin. Writes destinations/quotas and reserves
    // worker vector capacity before any ownership edge; a later stage publishes them.
    // False plus error refuses invalid ownership, partition/capacity or allocation
    // failures, leaving partial plan data. Impossible assignment ids abort.
    bool flip_reserve_shard_plan(std::string& error) {
        if (!flip_shard_ownership_conserved()) {
            error = "ERR FLIP shard ownership is not a complete one-owner partition";
            return false;
        }
        try {
            std::vector<uint32_t> executors;
            for (uint32_t tid = 0; tid < nthreads(); tid++)
                if (flip_final_role(tid) == Role::Ex) executors.push_back(tid);
            if (executors.empty()) {
                error = "ERR FLIP would leave no bucket owner";
                return false;
            }
            std::vector<WeightedLbItem> items;
            items.reserve(nshards());
            const bool weighted_key = key_lb_signals_enabled();
            if (weighted_key) {
                lb_gather_key_evidence(items, now_ns() / 1000000, 0);
            } else {
                for (uint32_t sid = 0; sid < nshards(); sid++)
                    items.push_back(
                        {sid, worker_of_shard(static_cast<int32_t>(sid)), 0.0, false, 0.0});
            }
            for (const auto& item : items) {
                if (item.owner >= nthreads()) {
                    error = "ERR FLIP shard ownership names an invalid thread";
                    return false;
                }
            }
            std::sort(executors.begin(), executors.end());
            std::vector<WeightedLbAssignment> assignments;
            if (!weighted_lb_partition(items, executors, assignments) ||
                assignments.size() != items.size()) {
                error = "ERR FLIP cannot satisfy weighted bucket and count constraints";
                return false;
            }

            uint32_t incoming[kMaxThreads] = {};
            double before_weight[kMaxThreads] = {};
            double after_weight[kMaxThreads] = {};
            double before_bytes[kMaxThreads] = {};
            double after_bytes[kMaxThreads] = {};
            for (uint32_t sid = 0; sid < nshards(); sid++)
                flip_shard_destination_[sid] = UINT32_MAX;
            uint32_t moves = 0;
            for (const WeightedLbAssignment& assignment : assignments) {
                if (assignment.id >= nshards() || assignment.destination >= nthreads())
                    std::abort();
                const uint32_t sid = static_cast<uint32_t>(assignment.id);
                flip_shard_destination_[sid] = assignment.destination;
                flip_bucket_quota_[assignment.destination]++;
                before_weight[assignment.source] += assignment.weight;
                after_weight[assignment.destination] += assignment.weight;
                before_bytes[assignment.source] += assignment.secondary;
                after_bytes[assignment.destination] += assignment.secondary;
                if (assignment.source != assignment.destination) {
                    incoming[assignment.destination]++;
                    moves++;
                }
            }
            const uint32_t low = nshards() / static_cast<uint32_t>(executors.size());
            const uint32_t high = low + (nshards() % executors.size() != 0);
            double bw_min = 0, bw_max = 0, aw_min = 0, aw_max = 0;
            double bb_min = 0, bb_max = 0, ab_min = 0, ab_max = 0;
            bool before_first = true, after_first = true;
            for (uint32_t tid = 0; tid < nthreads(); tid++) {
                if (thread(tid).role() != Role::Ex) continue;
                if (before_first) {
                    bw_min = bw_max = before_weight[tid];
                    bb_min = bb_max = before_bytes[tid];
                } else {
                    bw_min = std::min(bw_min, before_weight[tid]);
                    bw_max = std::max(bw_max, before_weight[tid]);
                    bb_min = std::min(bb_min, before_bytes[tid]);
                    bb_max = std::max(bb_max, before_bytes[tid]);
                }
                before_first = false;
            }
            for (uint32_t tid : executors) {
                if (flip_bucket_quota_[tid] < low || flip_bucket_quota_[tid] > high) {
                    error = "ERR FLIP weighted bucket plan violates count balance";
                    return false;
                }
                if (after_first) {
                    aw_min = aw_max = after_weight[tid];
                    ab_min = ab_max = after_bytes[tid];
                } else {
                    aw_min = std::min(aw_min, after_weight[tid]);
                    aw_max = std::max(aw_max, after_weight[tid]);
                    ab_min = std::min(ab_min, after_bytes[tid]);
                    ab_max = std::max(ab_max, after_bytes[tid]);
                }
                after_first = false;
                if (!reserve_shard_capacity(tid, incoming[tid])) {
                    error = "ERR FLIP could not reserve executor shard ownership";
                    return false;
                }
            }
            flip_bucket_weight_spread_before_.store(
                static_cast<uint64_t>((bw_max - bw_min) * 1024.0 + 0.5), std::memory_order_relaxed);
            flip_bucket_weight_spread_after_.store(
                static_cast<uint64_t>((aw_max - aw_min) * 1024.0 + 0.5), std::memory_order_relaxed);
            flip_bucket_bytes_spread_before_.store(static_cast<uint64_t>(bb_max - bb_min + 0.5),
                                                   std::memory_order_relaxed);
            flip_bucket_bytes_spread_after_.store(static_cast<uint64_t>(ab_max - ab_min + 0.5),
                                                  std::memory_order_relaxed);
            flip_planned_shard_transfers_ = moves;
            return true;
        } catch (const std::bad_alloc&) {
            error = "ERR FLIP could not allocate bucket balance plan";
            return false;
        }
    }

#endif
    // The monitor alone gathers and searches. The IO tail only installs a finished result.
    bool lb_controller_tick(uint32_t coordinator, uint64_t now_ms);
    bool lb_consume_plan(uint32_t coordinator);
    // DEBUG-only admission from the destination IO thread; ordinary LB uses its controller.
    bool lb_debug_move_client(uint64_t id, uint32_t destination, std::string& error);
    void monitor_controllers();

    // Offline kind-A behavior-control targets; production does not call these bodies.
    // tools/lbplanner_pad.py verifies each retarget and all other executable bytes.
    bool lb_controller_tick_pad(uint32_t coordinator, uint64_t now_ms);
    void monitor_controllers_pad();
    bool /* TOMO_TOOL_BIND lb_cron_writer_pad */ lb_cron_writer_pad(uint32_t tid) const {
        if (!lb_controller_enabled() || flip_dispatch_paused()) return false;
        for (uint32_t candidate = 0; candidate < nthreads(); candidate++)
            if (thread(candidate).role() == Role::Ifid) return candidate == tid;
        return false;
    }
    bool /* TOMO_TOOL_BIND lb_should_pause_pad */ lb_should_pause_pad(uint32_t owner,
                                                                      uint64_t id) const {
        const LbStage stage = lb_stage();
        return stage == LbStage::IoDrain || stage == LbStage::ExDrain ||
               (stage == LbStage::ClientDrain && lb_client_move_.source == owner &&
                lb_client_move_.id == id);
    }
    LbClientMove /* TOMO_TOOL_BIND lb_client_move_pad */ lb_client_move_pad() const {
        return lb_client_move_;
    }

    bool lb_commit_shard_plan(uint64_t now_ms) {
        std::lock_guard<std::mutex> transition_lock(shape_transition_mu_);
        if (lb_stage() != LbStage::ExDrain || !lb_all_ex_acked()) return false;
        uint32_t incoming[kMaxThreads] = {};
        for (const LbShardMove& move : lb_shard_moves_) incoming[move.destination]++;
        for (uint32_t tid = 0; tid < nthreads(); tid++) {
            if (!incoming[tid]) continue;
            if (!reserve_shard_capacity(tid, incoming[tid])) {
                lb_capacity_refused_.fetch_add(1, std::memory_order_relaxed);
                lb_stage_.store(LbStage::Idle, std::memory_order_release);
                lb_deadline_ns_.store(0, std::memory_order_release);
                return false;
            }
        }
        for (const LbShardMove& move : lb_shard_moves_) {
            if (!transfer_shard_quiesced(static_cast<int32_t>(move.sid), move.source,
                                         move.destination))
                std::abort();
            {
                std::lock_guard<std::mutex> lock(lb_signal_mu_);
                lb_shard_last_move_ms_[move.sid] = now_ms;
            }
            lb_bucket_moves_.fetch_add(1, std::memory_order_relaxed);
            if (placement_.domain_of_thread(move.source) !=
                placement_.domain_of_thread(move.destination))
                lb_bucket_cross_domain_moves_.fetch_add(1, std::memory_order_relaxed);
        }
        lb_note_transfer(static_cast<uint32_t>(lb_shard_moves_.size()));
        lb_stage_.store(LbStage::Idle, std::memory_order_release);
        lb_deadline_ns_.store(0, std::memory_order_release);
        return true;
    }

    void lb_note_transfer(uint32_t count) {
        const uint64_t deadline = lb_deadline_ns();
        if (!lb_policy_ || !deadline) return;
        const uint64_t started = deadline - lb_move_timeout_ns(lb_stage() == LbStage::ClientMoving);
        const uint64_t finished = now_ns();
        if (finished >= started) lb_policy_->note_transfer(finished - started, count);
    }

    bool lb_client_move_started(uint64_t id, uint64_t now_ms) {
        std::lock_guard<std::mutex> transition_lock(shape_transition_mu_);
        if (lb_client_move_.id != id) return false;
        LbStage expected = LbStage::ClientDrain;
        if (!lb_stage_.compare_exchange_strong(expected, LbStage::ClientMoving,
                                               std::memory_order_acq_rel))
            return false;
        {
            std::lock_guard<std::mutex> lock(lb_signal_mu_);
            const auto found = lb_clients_.find(id);
            if (found != lb_clients_.end()) found->second.last_move_ms = now_ms;
        }
        lb_client_inflight_id_.store(id, std::memory_order_release);
        return true;
    }
    void lb_refuse_client_request() {
        std::lock_guard<std::mutex> transition_lock(shape_transition_mu_);
        if (lb_stage() != LbStage::ClientDrain) return;
        lb_client_refused_.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(lb_signal_mu_);
        const auto found = lb_clients_.find(lb_client_move_.id);
        if (found != lb_clients_.end()) found->second.last_move_ms = now_ns() / 1000000ull;
        lb_stage_.store(LbStage::Idle, std::memory_order_release);
        lb_deadline_ns_.store(0, std::memory_order_release);
    }
    void lb_client_move_committed(uint64_t id, uint32_t source, uint32_t destination) {
        uint64_t expected = id;
        if (!lb_client_inflight_id_.compare_exchange_strong(expected, 0, std::memory_order_acq_rel))
            return;
        lb_client_moves_.fetch_add(1, std::memory_order_relaxed);
        if (placement_.domain_of_thread(source) != placement_.domain_of_thread(destination))
            lb_client_cross_domain_moves_.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(lb_signal_mu_);
        const auto found = lb_clients_.find(id);
        if (found != lb_clients_.end()) found->second.owner = destination;
        lb_note_transfer(1);
        lb_stage_.store(LbStage::Idle, std::memory_order_release);
        lb_deadline_ns_.store(0, std::memory_order_release);
    }
    void lb_client_move_cancelled(uint64_t id) {
        uint64_t expected = id;
        if (lb_client_inflight_id_.compare_exchange_strong(expected, 0,
                                                           std::memory_order_acq_rel)) {
            lb_client_refused_.fetch_add(1, std::memory_order_relaxed);
            lb_stage_.store(LbStage::Idle, std::memory_order_release);
            lb_deadline_ns_.store(0, std::memory_order_release);
        }
    }
    bool lb_timed_out() const {
        const uint64_t deadline = lb_deadline_ns();
        return deadline && now_ns() >= deadline;
    }
    // Only IO control tails and (in debug builds) the already-taken parse hold call these.
    bool lb_drain_pass_expired(uint32_t tid, LbStage stage);
    bool lb_refuse_stalled(uint64_t epoch, LbStallReason reason);
    void lb_debug_park(uint32_t tid, uint64_t bytes);
    void lb_stall_info(std::string& out) const;
    void lb_stage_timed_out();
#if TOMO_SPLIT_BUILD  // FLIP admission (tomokv-split)
    bool flip_timed_out() const {
        return flip_deadline_ns_.load(std::memory_order_acquire) != 0 &&
               now_ns() >= flip_deadline_ns_.load(std::memory_order_acquire);
    }
    // Admit a split-mode role change. The FLIP command calls on its IO coordinator;
    // the automatic controller calls on the monitor thread and names an IO coordinator.
    // The coordinator's request-side reservation hook therefore runs on the caller's thread.
    // Serializes with other shape transitions; coordinator must remain IO and target counts must conserve
    // threads/SMT pairs. Publishes Planning, then an epoch-tagged IoDrain plan with release
    // ordering; it does not move clients or shards. Supersedes uncommitted LB plans.
    // Returns false with error on refusal, retaining the requested target for reporting
    // after admission. A same-shape request completes immediately. Allocation exceptions
    // are not generally caught; the stage machine handles subsequent drains/timeouts.
    bool flip_begin(uint32_t target_io, uint32_t target_ex, uint32_t coordinator,
                    std::string& error, uint64_t observed_completed = UINT64_MAX) {
        // Phase 1: serialize admission and refuse incompatible runtime state.
        if (cfg_.thread_mode == ThreadMode::Fused) {
            error = "ERR FLIP is unavailable with --thread-mode 1s: threads are fused";
            return false;
        }
        std::lock_guard<std::mutex> transition_lock(shape_transition_mu_);
        if (cfgfix_control_busy(*this)) {
            error = "ERR FLIP is not allowed during a listener reconfiguration";
            return false;
        }
        // The automatic controller's evidence belongs to this completion epoch.
        // Check under admission's lock so a manual completion between its sample
        // and this call cannot be silently acknowledged as part of the new move.
        if (observed_completed != UINT64_MAX && flip_completed() != observed_completed) {
            error = "ERR FLIP controller evidence was superseded by a completed FLIP";
            return false;
        }
        const LbStage live_lb_stage = lb_stage();
        if (live_lb_stage == LbStage::IoDrain || live_lb_stage == LbStage::ExDrain ||
            live_lb_stage == LbStage::ClientDrain || live_lb_stage == LbStage::PlanReady) {
            // An explicit shape change wins over an uncommitted cron candidate. No ownership edge
            // exists in either stage, so withdrawing it is exact. A ClientMoving request has
            // already crossed its reversible preflight; FLIP admits it and IoDrain waits for that
            // in-flight transfer to settle before it counts or moves any connection.
            lb_transition_refused_.fetch_add(1, std::memory_order_relaxed);
            lb_stage_.store(LbStage::Idle, std::memory_order_release);
            lb_deadline_ns_.store(0, std::memory_order_release);
        }
        if (coordinator < nthreads() && thread(coordinator).role() == Role::Ifid &&
            flip_stage() == FlipStage::Idle && !thread(coordinator).reserve_listener_handover()) {
            error = "ERR FLIP could not reserve listener and descriptor state";
            return false;
        }
        FlipStage expected = FlipStage::Idle;
        if (!flip_stage_.compare_exchange_strong(expected, FlipStage::Planning,
                                                 std::memory_order_acq_rel)) {
            error = "ERR a FLIP is already in progress";
            flip_refused_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Publish target intent before validation so a refused request remains visible
        // as live != target in the report.
        flip_target_io_.store(target_io, std::memory_order_release);
        flip_target_ex_.store(target_ex, std::memory_order_release);
        auto refuse = [&](const std::string& message) {
            error = message;
            flip_refused_.fetch_add(1, std::memory_order_relaxed);
            flip_stage_.store(FlipStage::Idle, std::memory_order_release);
            return false;
        };
        if (!target_io || !target_ex)
            return refuse("ERR FLIP requires at least one io and one ex thread");
        if (static_cast<uint64_t>(target_io) + static_cast<uint64_t>(target_ex) != nthreads())
            return refuse("ERR FLIP io + ex must equal the existing total thread count");
        if (smt_mode_ && ((target_io & 1u) || (target_ex & 1u)))
            return refuse(flip_smt_pairing_error(target_io));
        if (coordinator >= nthreads() || thread(coordinator).role() != Role::Ifid)
            return refuse("ERR FLIP coordinator is not a live io thread");
        if (loading()) return refuse("ERR FLIP is not allowed while loading");
        if (snapshot_.in_progress()) return refuse("ERR FLIP is not allowed during a snapshot");
        if (role_count(Role::Ifid) + role_count(Role::Ex) != nthreads())
            return refuse("ERR FLIP thread conservation is already violated");
        flip_conservation_check();
        if (lb_controller_enabled()) lb_fold_signals();

        // Phase 2: reset the plan and complete a same-shape request without migration.
        const uint32_t live_io = role_count(Role::Ifid);
        for (uint32_t tid = 0; tid < kMaxThreads; tid++) {
            flip_convert_[tid] = Role::Idle;
            flip_client_plan_[tid].clear();
            flip_client_destinations_[tid].clear();
            flip_client_quota_[tid] = 0;
            flip_bucket_quota_[tid] = 0;
            flip_incoming_clients_[tid].store(0, std::memory_order_relaxed);
            flip_source_clients_[tid].store(0, std::memory_order_relaxed);
            // Release: a control pass that reads this cleared token must then see the Planning
            // CAS above (flip_stage_owed). A plain store on x86; the order is the C++ contract.
            flip_ack_[tid].store(0, std::memory_order_release);
        }
        for (uint32_t sid = 0; sid < 256; sid++) flip_shard_destination_[sid] = UINT32_MAX;
        flip_planned_client_transfers_ = 0;
        flip_planned_shard_transfers_ = 0;
        flip_active_transfers_.store(0, std::memory_order_relaxed);
        const uint32_t conversions =
            live_io > target_io ? live_io - target_io : target_io - live_io;
        if (conversions == 0) {
            // A same-split request completes without rebalancing; weighted moves belong
            // to LB with hysteresis/cooldown. The stage machine checks quotas, RoleReady
            // acks and completion balance that a no-op does not establish. Complete here
            // so the caller can acknowledge Idle without running an empty migration plan.
            flip_last_transfers_.store(0, std::memory_order_relaxed);
            flip_completed_.fetch_add(1, std::memory_order_relaxed);
            flip_target_io_.store(target_io, std::memory_order_release);
            flip_target_ex_.store(target_ex, std::memory_order_release);
            flip_stage_.store(FlipStage::Idle, std::memory_order_release);
            return true;
        }
        // Phase 3: rank eligible workers/SMT pairs and distribute conversions across domains.
        struct RoleUnit {
            uint32_t first = UINT32_MAX;
            uint32_t second = UINT32_MAX;
            double occupancy = 0;
        };
        RoleUnit units[kMaxThreads];
        uint32_t unit_count = 0;
        uint32_t selected = 0;
        if (target_io < live_io) {
            // The AOF writer and its SMT sibling cannot convert IO-to-EX: only IO
            // services AofIo CQEs during normal operation. Physical-worker shutdown
            // drains it after owners stop posting. The UNIX-listener owner also stays IO
            // because it cannot leave that role without transferring its listener.
            const uint32_t aof_writer = aof_.writer_tid();
            for (uint32_t tid : placement_.ifid_threads()) {
                if (!smt_mode_) {
                    if (tid == coordinator || tid == aof_writer || tid == unix_owner_tid_) continue;
                    units[unit_count++] = {tid, UINT32_MAX, lb_thread_occupancy(tid)};
                    continue;
                }
                const uint32_t peer = placement_.smt_peer(tid);
                if (peer >= nthreads() || tid < peer) continue;
                if (tid == coordinator || peer == coordinator || tid == aof_writer ||
                    peer == aof_writer || tid == unix_owner_tid_ || peer == unix_owner_tid_)
                    continue;
                units[unit_count++] = {
                    tid, peer, (lb_thread_occupancy(tid) + lb_thread_occupancy(peer)) * 0.5};
            }
        } else {
            for (uint32_t tid : placement_.ex_threads()) {
                if (!smt_mode_) {
                    units[unit_count++] = {tid, UINT32_MAX, lb_thread_occupancy(tid)};
                    continue;
                }
                const uint32_t peer = placement_.smt_peer(tid);
                if (peer >= nthreads() || tid < peer) continue;
                units[unit_count++] = {
                    tid, peer, (lb_thread_occupancy(tid) + lb_thread_occupancy(peer)) * 0.5};
            }
        }
        std::sort(units, units + unit_count, [](const RoleUnit& a, const RoleUnit& b) {
            if (a.occupancy != b.occupancy) return a.occupancy < b.occupancy;
            return a.first > b.first;  // Zero/equal occupancy breaks ties by descending thread id.
        });
        // Distribute conversions across L3 domains: choose the domain with the fewest
        // selected units, breaking ties by remaining candidates. Occupancy ranks units
        // within that domain. This prevents cold/equal signals and reverse-id ties from
        // concentrating all conversions in the highest-numbered domain.
        const Role target_role = target_io < live_io ? Role::Ex : Role::Ifid;
        uint32_t unit_domain[kMaxThreads];
        uint32_t domain_taken[kMaxThreads] = {};
        uint32_t domain_left[kMaxThreads] = {};
        bool unit_used[kMaxThreads] = {};
        uint32_t max_domain = 0;
        for (uint32_t i = 0; i < unit_count; i++) {
            unit_domain[i] = placement_.domain_of_thread(units[i].first);
            if (unit_domain[i] >= kMaxThreads) unit_domain[i] = 0;
            domain_left[unit_domain[i]]++;
            max_domain = std::max(max_domain, unit_domain[i]);
        }
        while (selected < conversions) {
            uint32_t pick_domain = UINT32_MAX;
            for (uint32_t d = 0; d <= max_domain; d++) {
                if (!domain_left[d]) continue;
                if (pick_domain == UINT32_MAX || domain_taken[d] < domain_taken[pick_domain] ||
                    (domain_taken[d] == domain_taken[pick_domain] &&
                     domain_left[d] > domain_left[pick_domain]))
                    pick_domain = d;
            }
            if (pick_domain == UINT32_MAX) break;  // no candidates anywhere: caught below
            for (uint32_t i = 0; i < unit_count; i++) {
                if (unit_used[i] || unit_domain[i] != pick_domain) continue;
                unit_used[i] = true;
                domain_taken[pick_domain]++;
                domain_left[pick_domain]--;
                flip_convert_[units[i].first] = target_role;
                selected++;
                if (units[i].second != UINT32_MAX) {
                    flip_convert_[units[i].second] = target_role;
                    selected++;
                }
                break;
            }
        }
        if (selected != conversions)
            return refuse(
                "ERR FLIP cannot select enough movable threads (coordinator/AOF/UNIX owner pinned)");
        if (!flip_candidate_pairs_conserved())
            return refuse("ERR FLIP candidate plan would split an SMT sibling pair");

        flip_surviving_io_count_ = 0;
        for (uint32_t tid = 0; tid < nthreads(); tid++)
            if (flip_final_role(tid) == Role::Ifid)
                flip_surviving_io_[flip_surviving_io_count_++] = tid;
        if (!flip_surviving_io_count_) return refuse("ERR FLIP would leave no connection owner");

        // Phase 4: publish coordinator, epoch, deadline and the IO drain stage.
        flip_coordinator_ = coordinator;
        flip_target_io_.store(target_io, std::memory_order_release);
        flip_target_ex_.store(target_ex, std::memory_order_release);
        flip_failed_.store(false, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(flip_error_mu_);
            flip_error_.clear();
        }
        flip_epoch_.fetch_add(1, std::memory_order_acq_rel);
        flip_deadline_ns_.store(now_ns() + 5ull * 1000 * 1000 * 1000, std::memory_order_release);
        flip_stage_.store(FlipStage::IoDrain, std::memory_order_release);
        return true;
    }

#endif
    void flip_set_stage(FlipStage stage) {
        if (stage == FlipStage::Idle) std::abort();
        flip_stage_.store(stage, std::memory_order_release);
    }
    void flip_ack(uint32_t tid, FlipStage stage) {
        const uint64_t token = (flip_epoch() << 8) | static_cast<uint8_t>(stage);
        flip_ack_[tid].store(token, std::memory_order_release);
    }
    bool flip_acked(uint32_t tid, FlipStage stage) const {
        const uint64_t token = (flip_epoch() << 8) | static_cast<uint8_t>(stage);
        return flip_ack_[tid].load(std::memory_order_acquire) == token;
    }
    // A control pass can be delayed after sampling a stage while that FLIP completes
    // and another begins. Testing only that stage against the new epoch could replay
    // ExInstall outside quiescence while IO refills the remasked lanes. A stage is owed
    // only if it is still live in a consistent epoch and this worker has not acked it.
    // Read the token first: flip_begin clears it with release after publishing Planning,
    // so observing the clear forces the later stage load to see Planning or later.
    // Reading the token after validation would lose that ordering.
    // Planning precedes the epoch increment and later stages follow it; a database
    // boundary increments from Idle. Matching epoch loads around the stage load pin it
    // to one epoch. An owed stage cannot advance without this worker's ack; failure can
    // only enter Rollback of that epoch, so the caller's eventual ack still names it.
    __attribute__((noinline)) bool flip_stage_owed(uint32_t tid, FlipStage stage) const {
        uint64_t token = flip_ack_[tid].load(std::memory_order_acquire);
        const uint64_t epoch = flip_epoch();
        const bool live = flip_stage() == stage && flip_epoch() == epoch;
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if (test_flip_owed_validated_) test_flip_owed_validated_(tid, stage);
        // Planted regression for the serverless negative control: a token read after validation.
        if (test_flip_owed_late_token_) token = flip_ack_[tid].load(std::memory_order_acquire);
#endif
        if (__builtin_expect(live, true))
            return token != ((epoch << 8) | static_cast<uint8_t>(stage));
        // Count a stale sample whose current epoch does not contain that stage token.
        if (token != ((flip_epoch() << 8) | static_cast<uint8_t>(stage)))
            flip_stale_stage_refusals_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
#ifdef TOMO_CORE_CONCURRENCY_TEST
    // Test callback inside flip_stage_owed after epoch/stage validation.
    inline static void (*test_flip_owed_validated_)(uint32_t, FlipStage) = nullptr;
    inline static bool test_flip_owed_late_token_ = false;
#endif
    uint64_t flip_stale_stage_refusals() const {
        return flip_stale_stage_refusals_.load(std::memory_order_relaxed);
    }
#if TOMO_SPLIT_BUILD  // FLIP stage-hold diagnostic (tomokv-split)
    // DEBUG FLIP-STAGE-HOLD delays an executor that samples an already-acked ExInstall
    // before its owed check, until another FLIP is admitted or the bound expires.
    // This makes stale-stage validation deterministic on both engines. Read only in
    // a matching non-Idle control branch; zero disables the hold.
    void set_debug_flip_stage_hold(uint16_t microseconds) {
        debug_flip_stage_hold_us_.store(microseconds, std::memory_order_relaxed);
    }
    uint16_t debug_flip_stage_hold_us() const {
        return debug_flip_stage_hold_us_.load(std::memory_order_relaxed);
    }
#endif
    bool flip_all_role_acked(Role role, FlipStage stage) const {
        for (uint32_t tid = 0; tid < nthreads(); tid++)
            if (thread(tid).role() == role && !flip_acked(tid, stage)) return false;
        return true;
    }
#if TOMO_SPLIT_BUILD  // FLIP failure, roles and completion (tomokv-split)
    void flip_note_failure(const std::string& error) {
        bool expected = false;
        if (!flip_failed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            return;
        std::lock_guard<std::mutex> lock(flip_error_mu_);
        flip_error_ = error;
    }
    bool flip_failed(std::string& error) const {
        if (!flip_failed_.load(std::memory_order_acquire)) return false;
        std::lock_guard<std::mutex> lock(flip_error_mu_);
        error = flip_error_;
        return true;
    }
    void flip_conservation_check(bool ready = false) {
        flip_conservation_checks_.fetch_add(1, std::memory_order_relaxed);
        if (role_count(Role::Ifid, ready) + role_count(Role::Ex, ready) == nthreads() &&
            flip_live_pairs_conserved(ready))
            return;
        flip_conservation_violations_.fetch_add(1, std::memory_order_relaxed);
        std::abort();
    }
    void flip_change_role(uint32_t tid, Role role) {
        flip_conservation_check();
        auto change = [&](uint32_t id) {
            placement_.set_runtime_role(id, role);
            thread(id).set_role(role);
        };
        if (!smt_mode_) {
            change(tid);
        } else {
            const uint32_t peer = placement_.smt_peer(tid);
            if (peer >= nthreads() || flip_candidate_target(peer) != role) std::abort();
            change(tid);
            change(peer);
        }
        flip_conservation_check();
    }
    void flip_refuse_active() {
        flip_refused_.fetch_add(1, std::memory_order_relaxed);
        // Retain the requested target. The no-argument report then exposes live != target after a
        // refusal instead of erasing the only witness that the requested shape was not reached.
        flip_stage_.store(FlipStage::Idle, std::memory_order_release);
        flip_deadline_ns_.store(0, std::memory_order_release);
    }
    void flip_complete_active() {
        flip_validate_active();
        flip_finish_active();
    }
    void flip_validate_active() {
        flip_conservation_check();
        flip_conservation_check(true);
        if (!flip_shard_ownership_conserved()) std::abort();
        if (role_count(Role::Ifid, true) != flip_target_io() ||
            role_count(Role::Ex, true) != flip_target_ex()) {
            flip_conservation_violations_.fetch_add(1, std::memory_order_relaxed);
            std::abort();
        }
        uint32_t buckets[kMaxThreads] = {};
        for (uint32_t sid = 0; sid < nshards(); sid++) {
            const uint32_t owner = worker_of_shard(static_cast<int32_t>(sid));
            if (owner >= nthreads()) std::abort();
            buckets[owner]++;
        }
        uint32_t bucket_min = UINT32_MAX, bucket_max = 0;
        uint32_t client_min = UINT32_MAX, client_max = 0;
        // Every IO holds its closes from its IoDrain acknowledgement until this FLIP retires, so
        // counts are exact here; only planned connections that were already closing at
        // ClientPrepare moved a quota unit (destination -1, surviving source +1).
        const uint32_t dropped = flip_dropped_client_transfers_.load(std::memory_order_relaxed);
        for (uint32_t tid = 0; tid < nthreads(); tid++) {
            if (thread(tid).role() == Role::Ex) {
                if (buckets[tid] != flip_bucket_quota_[tid]) std::abort();
                bucket_min = std::min(bucket_min, buckets[tid]);
                bucket_max = std::max(bucket_max, buckets[tid]);
            } else if (thread(tid).role() == Role::Ifid) {
                const uint32_t clients = thread(tid).client_count();
                if (clients != flip_client_quota_[tid].load(std::memory_order_relaxed))
                    std::abort();
                client_min = std::min(client_min, clients);
                client_max = std::max(client_max, clients);
            }
        }
        if (bucket_min == UINT32_MAX || client_min == UINT32_MAX || bucket_max - bucket_min > 1 ||
            client_max - client_min > 1 + 2 * static_cast<uint64_t>(dropped))
            std::abort();
        const uint64_t transfers = flip_active_transfers_.load(std::memory_order_relaxed);
        if (transfers + dropped !=
            static_cast<uint64_t>(flip_planned_shard_transfers_) + flip_planned_client_transfers_)
            std::abort();
    }
    void flip_finish_active() {
        flip_last_transfers_.store(flip_active_transfers_.load(std::memory_order_relaxed),
                                   std::memory_order_relaxed);
        flip_completed_.fetch_add(1, std::memory_order_relaxed);
        flip_stage_.store(FlipStage::Idle, std::memory_order_release);
        flip_deadline_ns_.store(0, std::memory_order_release);
    }

private:
#endif
#if TOMO_SINGLE_DATABASE
    // Single-database identity object: no mutable mapping allocation/publication and
    // no per-Server field. The configured multi-database runtime owns its mutable map.
    inline static DatabaseMap databases_;
#else
    DatabaseMap databases_;
#endif
#if TOMO_SPLIT_BUILD  // FLIP conservation checks (tomokv-split)
    std::string flip_smt_pairing_error(uint32_t requested_io) const {
        std::string nearest;
        auto add = [&](uint32_t io) {
            if (io < 2 || io + 2 > nthreads()) return;
            if (!nearest.empty()) nearest += " and ";
            nearest += std::to_string(io) + ":" + std::to_string(nthreads() - io);
        };
        add(requested_io & ~1u);
        add((requested_io & ~1u) + 2);
        return "ERR FLIP SMT sibling pairs require even io/ex counts; nearest achievable splits are " +
               nearest;
    }

    bool flip_live_pairs_conserved(bool ready) const {
        if (!smt_mode_) return true;
        for (uint32_t tid = 0; tid < nthreads(); tid++) {
            const uint32_t peer = placement_.smt_peer(tid);
            if (peer >= nthreads()) return false;
            const Role role = ready ? thread(tid).ready_role() : thread(tid).role();
            const Role peer_role = ready ? thread(peer).ready_role() : thread(peer).role();
            if (role != peer_role) return false;
        }
        return true;
    }

    bool flip_candidate_pairs_conserved() const {
        if (!smt_mode_) return true;
        for (uint32_t tid = 0; tid < nthreads(); tid++) {
            const uint32_t peer = placement_.smt_peer(tid);
            if (peer >= nthreads()) return false;
            const Role role =
                flip_convert_[tid] == Role::Idle ? thread(tid).role() : flip_convert_[tid];
            const Role peer_role =
                flip_convert_[peer] == Role::Idle ? thread(peer).role() : flip_convert_[peer];
            if (role != peer_role) return false;
        }
        return true;
    }

    bool flip_shard_ownership_conserved() const {
        if (nshards() > 256 || router_.transfer_phase() != Router::TransferPhase::Idle)
            return false;
        uint8_t seen[256] = {};
        for (uint32_t tid = 0; tid < nthreads(); tid++) {
            const auto& owned = thread(tid).shards();
            if (thread(tid).role() != Role::Ex && !owned.empty()) return false;
            for (Shard* shard : owned) {
                if (!shard || shard->id() < 0 || static_cast<uint32_t>(shard->id()) >= nshards() ||
                    shard != shards_[static_cast<uint32_t>(shard->id())].get() ||
                    seen[static_cast<uint32_t>(shard->id())]++ ||
                    worker_of_shard(shard->id()) != tid)
                    return false;
                for (uint32_t bucket = shard->bucket_begin(); bucket < shard->bucket_end();
                     bucket++)
                    if (router_.shard_of_bucket(bucket) != shard->id() ||
                        router_.owner_of_bucket(bucket) != tid)
                        return false;
            }
        }
        for (uint32_t sid = 0; sid < nshards(); sid++)
            if (seen[sid] != 1) return false;
        return true;
    }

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
        return cfg_shutdown_deadline(now, shutdown_timeout_seconds_.load(std::memory_order_relaxed));
    }
    std::atomic<uint64_t> shutdown_unlimited_saves{0};
    // Separate post-stop supervisor grace, retained for stalled worker detection.
    static constexpr uint64_t kShutdownSaveWaitNs = 10'000'000'000ull;
    // Signal-safe request. The elected IO owns allocation and IO, woken by the signal doorbell.
    // Keeping request and policy in the same byte prevents CONFIG SET save from losing a stop.
    bool request_signal_shutdown(bool interrupt = false);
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
    uint32_t save_cron_pass(ThreadCtx& writer, Ring& ring) {
        if (!save_cron_writer(writer.id())) return 0;
        if (live_save_armed_.load(std::memory_order_acquire) & kSignalShutdown)
            return shutdown_from_cron(writer, ring);
        if (live_save_armed_.load(std::memory_order_relaxed) & (kScheduledBgsave | kOfflineRewrite))
            return persistence_command_cron(writer, ring);
        if (snapshot_.in_progress()) return 0;
        save_cron_checks_.fetch_add(1, std::memory_order_relaxed);
        const uint64_t changes = save_changes_since_last_save();
        const std::time_t now_time = std::time(nullptr);
        const uint64_t now_s = now_time > 0 ? static_cast<uint64_t>(now_time) : 0;
        const int64_t last_signed = snapshot_.last_save_time();
        const uint64_t last_s = last_signed > 0 ? static_cast<uint64_t>(last_signed) : 0;
        bool eligible = false;
        {
            std::lock_guard<std::mutex> lock(save_mu_);
            for (const SaveClause& clause : save_clauses_) {
                if (changes >= clause.changes && now_s >= last_s &&
                    now_s - last_s > clause.seconds) {
                    eligible = true;
                    break;
                }
            }
        }
        if (!eligible) return 0;
        std::string error;
        const SnapshotManager::StartResult result =
            snapshot_.start(*this, writer, ring, false, error);
        if (result != SnapshotManager::StartResult::Started) return 0;
        scheduled_save_triggers_.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }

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
        Shard& sh = *shards_[static_cast<uint32_t>(shard_id)];
        router_.set_initial_owner(sh.bucket_begin(), sh.bucket_end(), thread_id);
        shard_owner_[shard_id].store(thread_id, std::memory_order_release);
        if (wblat_threads_) wblat_threads_[0].routes.value.fetch_add(1, std::memory_order_release);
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
        if (lb_stage() != LbStage::Idle || flip_stage() != FlipStage::Idle) return;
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
    // bindings abort; optional idle-clock allocation failure warns and transfer continues.
    bool transfer_bucket_range_quiesced(uint32_t begin, uint32_t end, uint32_t source,
                                        uint32_t destination) {
        if (begin >= end || end > kNumBuckets || source >= threads_.size() ||
            destination >= threads_.size() || source == destination)
            return false;
        if (!live_executor(source) || !live_executor(destination)) return false;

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
        router_.commit_transfer();
        for (Shard* shard : moving)
            shard_owner_[shard->id()].store(destination, std::memory_order_release);
        router_.finish_transfer();
        if (wblat_threads_) wblat_threads_[0].routes.value.fetch_add(1, std::memory_order_release);
        for (Shard* shard : moving) shard->note_migration(placement_.domain_of_thread(destination));
        return true;
    }

    bool transfer_shard_quiesced(int32_t shard_id, uint32_t source, uint32_t destination) {
        if (shard_id < 0 || static_cast<uint32_t>(shard_id) >= shards_.size()) return false;
        Shard& shard = *shards_[static_cast<uint32_t>(shard_id)];
        if (source >= threads_.size() || destination >= threads_.size() || source == destination ||
            !live_executor(source) ||
#if TOMO_SPLIT_BUILD
            (!live_executor(destination) &&
             !(flip_stage() != FlipStage::Idle && flip_final_role(destination) == Role::Ex)) ||
#else
            !live_executor(destination) ||  // no FLIP-prepared executor exists
#endif
            worker_of_shard(shard_id) != source)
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
        router_.commit_transfer();  // THE single bucket ownership edge
        shard_owner_[shard_id].store(destination, std::memory_order_release);
        router_.finish_transfer();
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
        adopt_read_local_retire_sink(shard, destination);
        // Pending atomic records stop sharing the source executor's per-owner record counter:
        // their new owner's cleanup must never write it (FlatStore::atomic_rehome_owner_refs).
        shard.store().atomic_rehome_owner_refs();
        // A destination may already have cached this version while the source's last
        // pass used the previous one. Configure the incoming store at the ownership
        // edge; an unchanged destination version must never leave it on stale limits.
        // Transfers are serialized by the shape transition, but IO-side tracking/ACL publication
        // may continue while executors are quiesced. The coordinator has its OWN mailbox: neither
        // the writer's mutable committed copy nor the destination's consumer slot is safe here.
        const LiveConfigSnapshot config =
            live_config_mailboxes_[nthreads()].read(live_config_version_).live;
        if (!shard.configure_maxmemory(config.maxmemory != 0, config.maxmemory / nshards(),
                                       config.policy, config.samples))
            std::fprintf(stderr,
                         "WARNING: maxmemory idle clock allocation failed for shard %d; "
                         "OBJECT IDLETIME reports 0 for its keys\n",
                         shard.id());
        shard.set_notify_mask(config.notify_events |
                              (config.tracking_armed ? NOTIFY_TRACKING : 0u) |
                              (config.save_armed ? NOTIFY_SAVE : 0u));
        bool* pending = owner_notify_pending_[destination];
        if (!pending) std::abort();
        shard.bind_notify_pending(pending);
        *pending = true;  // service any output carried with the shard on the first owner pass
    }

    bool live_executor(uint32_t tid) const {
        if (tid >= nthreads()) return false;
        return thread_mode() == ThreadMode::Fused ? placement_.is_executor(tid)
                                                     : thread(tid).role() == Role::Ex;
    }
    uint32_t executor_slot(uint32_t thread_id) const {
        // Atomic-group arrays use stable physical thread IDs, including across role changes.
        return thread_id < nthreads() ? thread_id : UINT8_MAX;
    }

    std::atomic<uint64_t>& next_client_id() { return next_client_id_; }
    std::atomic<bool>& shutting_down() { return shutting_down_; }

    uint32_t maxclients() const { return live_maxclients_.load(std::memory_order_relaxed); }
    [[gnu::cold, gnu::noinline]] bool validate_maxclients(uint32_t value,
                                                          std::string& error) const {
        const uint64_t capacity = open_file_client_capacity(value);
        if (value <= capacity) return true;
        error =
            "The operating system is not able to handle the specified number of clients, try with " +
            std::to_string(capacity);
        return false;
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
    void client_released() {
        if (live_clients_.fetch_sub(1, std::memory_order_relaxed) == 0) std::abort();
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
        for (const auto& counts : s1a_counts_) sum += counts.values[kind].load(std::memory_order_relaxed);
        return sum;
    }
    void debug_sleep_poll(uint32_t tid) {
        if (__builtin_expect(debug_sleep_.pending(), false)) debug_sleep_.park(tid);
    }
    uint64_t debug_sleep_start(uint64_t us, uint32_t tid) {
        if (signal_shutdown_pending() || shutting_down().load(std::memory_order_relaxed)) return 0;
        const uint64_t ticket = debug_sleep_.start(us);
        if (ticket) {
            // The signal publishes its stop request before interrupting a sleeper. Recheck
            // after start resets the old interrupt latch, closing the signal/start race.
            if (signal_shutdown_pending() || shutting_down().load(std::memory_order_relaxed))
                debug_sleep_.interrupt();
            if (Ring* source = thread(tid).ring()) {
                for (uint32_t other = 0; other < nthreads(); ++other)
                    if (other != tid)
                        if (Ring* target = thread(other).ring())
                            source->msg_to(*target, ur_tag(UrKind::Wake, nullptr));
                source->submit_and_reap();
            }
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
            if (other != tid)
                if (Ring* target = thread(other).ring())
                    source->msg_to(*target, ur_tag(UrKind::Wake, nullptr));
        if (submit) source->submit();
    }
    uint32_t client_hz() const {
        return client_hz_.effective(live_clients_.load(std::memory_order_relaxed));
    }
    void set_hz(uint32_t hz) { client_hz_.configured.store(hz, std::memory_order_relaxed); }
    void set_dynamic_hz(bool dynamic) {
        client_hz_.dynamic.store(dynamic, std::memory_order_relaxed);
    }
    bool client_cron_armed() const { return client_cron_armed_.load(std::memory_order_relaxed); }
    const std::atomic<uint8_t>* client_obuf_armed_ptr() const { return &client_obuf_armed_; }
    bool client_obuf_armed() const { return client_obuf_armed_.load(std::memory_order_relaxed); }
    bool client_obuf_class_armed(bool subscriber) const {
        return client_obuf_armed_.load(std::memory_order_acquire) & (subscriber ? 2 : 1);
    }
    void set_timeout(uint32_t value) {
        const uint64_t version = begin_live_config_update();
        live_timeout_.store(value, std::memory_order_relaxed);
        refresh_client_cron_armed();
        end_live_config_update(version);
    }

    ClientLimitsConfigSnapshot client_limits_snapshot(uint32_t reader_tid) const {
        return live_config_mailboxes_[reader_tid].read(live_config_version_).clients;
    }
    void set_client_output_buffer_limits(const ClientOutputBufferLimits& limits) {
        const uint64_t version = begin_live_config_update();
        store_client_output_buffer_limits(limits);
        refresh_client_cron_armed();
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
        return /* TOMO_TOOL_BIND climon_armed_ */ climon_armed_.load(std::memory_order_relaxed);
    }

    void climon_monitor_added() {
        climon_monitors_.fetch_add(1, std::memory_order_relaxed);
        refresh_climon_armed();
    }
    void climon_monitor_removed() {
        if (climon_monitors_.fetch_sub(1, std::memory_order_relaxed) == 0) std::abort();
        refresh_climon_armed();
    }
    uint64_t climon_monitors() const { return climon_monitors_.load(std::memory_order_relaxed); }

    // Tracking arms shard-side write observation, so it publishes through the same mailboxes
    // executors already poll (one version compare per pass when nothing changed).
    void climon_tracking_added() {
        const uint64_t version = begin_live_config_update();
        climon_tracking_.fetch_add(1, std::memory_order_relaxed);
        refresh_climon_armed();
        end_live_config_update(version);
    }
    void climon_tracking_removed() {
        const uint64_t version = begin_live_config_update();
        if (climon_tracking_.fetch_sub(1, std::memory_order_relaxed) == 0) std::abort();
        refresh_climon_armed();
        end_live_config_update(version);
    }
    uint64_t climon_tracking_clients() const {
        return climon_tracking_.load(std::memory_order_relaxed);
    }

    void climon_reply_added() {
        climon_reply_.fetch_add(1, std::memory_order_relaxed);
        refresh_climon_armed();
    }
    void climon_reply_removed() {
        if (climon_reply_.fetch_sub(1, std::memory_order_relaxed) == 0) std::abort();
        refresh_climon_armed();
    }

    // CLIENT PAUSE: one global deadline, checked per batch by every io owner.
    static constexpr uint8_t kPauseAll = 0;
    static constexpr uint8_t kPauseWrite = 1;
    void climon_set_pause(uint64_t end_ms, uint8_t mode) {
        climon_pause_mode_.store(mode, std::memory_order_relaxed);
        uint64_t previous = climon_pause_end_ms_.load(std::memory_order_relaxed);
        while (previous < end_ms && !climon_pause_end_ms_.compare_exchange_weak(
                                        previous, end_ms, std::memory_order_relaxed)) {
        }
        refresh_climon_armed();
    }
    void climon_clear_pause() {
        climon_pause_end_ms_.store(0, std::memory_order_relaxed);
        refresh_climon_armed();
    }
    uint64_t climon_pause_end_ms() const {
        return climon_pause_end_ms_.load(std::memory_order_relaxed);
    }
    const std::atomic<uint64_t>* climon_pause_clock() const { return &climon_pause_end_ms_; }
    uint8_t climon_pause_mode() const { return climon_pause_mode_.load(std::memory_order_relaxed); }
    // Called by an io owner that observed the deadline pass; disarming is idempotent and racy-safe
    // because every consumer also compares the deadline against its own clock.
    void climon_expire_pause(uint64_t now_ms) {
        uint64_t end = climon_pause_end_ms_.load(std::memory_order_relaxed);
        if (!end || now_ms < end) return;
        if (climon_pause_end_ms_.compare_exchange_strong(end, 0, std::memory_order_relaxed))
            refresh_climon_armed();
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
    void climon_note_no_touch() { climon_no_touch_ops_.fetch_add(1, std::memory_order_relaxed); }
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

    // The disabled AUTH fast path is one acquire load plus one predicted-not-taken branch in the
    // IO parser. Password bytes remain in the cold CONFIG table; only AUTH and live CONFIG changes
    // ever take its lock.
    static constexpr uint8_t kSecurityAuth = 1u << 0;
    static constexpr uint8_t kSecurityAcl = 1u << 1;
    uint8_t security_flags() const { return security_flags_.load(std::memory_order_acquire); }
    bool requirepass_enabled() const { return (security_flags() & kSecurityAuth) != 0; }
    bool acl_active() const { return (security_flags() & kSecurityAcl) != 0; }
    void set_auth_config(bool required) {
        const uint64_t write_version = begin_live_config_update();
        uint8_t flags = security_flags_.load(std::memory_order_relaxed);
        flags = required ? static_cast<uint8_t>(flags | kSecurityAuth)
                         : static_cast<uint8_t>(flags & ~kSecurityAuth);
        security_flags_.store(flags, std::memory_order_relaxed);
        end_live_config_update(write_version);
    }
    void set_acl_active(bool active) {
        acl_active_desired_.store(active, std::memory_order_release);
        if (!active && acl_kill_broadcasts_.load(std::memory_order_acquire) != 0) return;
        const uint64_t write_version = begin_live_config_update();
        uint8_t flags = security_flags_.load(std::memory_order_relaxed);
        flags = active ? static_cast<uint8_t>(flags | kSecurityAcl)
                       : static_cast<uint8_t>(flags & ~kSecurityAcl);
        security_flags_.store(flags, std::memory_order_relaxed);
        end_live_config_update(write_version);
    }
    void acl_kill_broadcast_started(uint32_t targets) {
        acl_kill_broadcasts_.fetch_add(targets, std::memory_order_acq_rel);
    }
    void acl_kill_broadcast_finished() {
        if (acl_kill_broadcasts_.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
        if (!acl_active_desired_.load(std::memory_order_acquire)) set_acl_active(false);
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
        if (enabled) {
            atomic_activity_.fetch_or(kAtomicEnabledBit, std::memory_order_release);
        } else {
            atomic_activity_.fetch_and(~kAtomicEnabledBit, std::memory_order_release);
        }
    }
    bool atomic_tracking_active() const { return atomic_mode_state() != 0; }
    bool atomic_can_admit(uint32_t /*owner_io*/, bool force = false) const {
        // seq_cst, like AtomicAdmissionCredits::can_admit(): atomic_credit_wait_arm() re-checks
        // through this predicate after publishing its waiter bit (same mov on x86-64).
        if (snapshot_atomic_barrier_.load(std::memory_order_seq_cst)) return false;
        if (!force && !(atomic_mode_state() & kAtomicEnabledBit)) return true;
        return atomic_credits_.can_admit();
    }
    bool atomic_try_admit(uint32_t owner_io, uint64_t& admission_token, bool force = false) {
        admission_token = 0;
        if (snapshot_atomic_barrier_.load(std::memory_order_acquire)) return false;
        if (!force && !(atomic_mode_state() & kAtomicEnabledBit)) return false;
        const auto attempt = atomic_credits_.try_admit();
        if (attempt != AtomicAdmissionCredits::Attempt::Admitted) {
            if (attempt == AtomicAdmissionCredits::Attempt::Full)
                atomic_window_stalls_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        AtomicAdmissionState& local = thread(owner_io).atomic_admission_state();
        const bool first = local.active++ == 0;
        if (first) atomic_activity_.fetch_add(1, std::memory_order_release);
        if (snapshot_atomic_barrier_.load(std::memory_order_acquire) ||
            (!force && !(atomic_mode_state() & kAtomicEnabledBit))) {
            local.active--;
            if (first) atomic_activity_.fetch_sub(1, std::memory_order_release);
            atomic_credits_.retire();
            return false;
        }
        thread(owner_io).note_atomic_group();
        // EXEC/scatter receipts carry admission_generation with fixed representation/layout.
        // Credit accounting does not depend on that receipt value.
        admission_token = 1;
        return true;
    }
    // BUGS9: the default (and switch-off strict) engine's full-window waiver, STRICT7STARVE's rule
    // for the lean engine: a frame of a connection that holds no admitted group (the caller tests
    // Client::has_atomic_group_io) is not refused by a full window. Admission to a full window was
    // unordered: the credits a retirement freed went to the fresh frames parsed first, on this IO
    // or another, and a connection whose whole pipeline waited unparsed with nothing in flight was
    // refused for up to 10 s (docs/fix/bugs9). Buffered default-engine MSETs can first wait
    // for normal credits until their FIFO deadline (capacity_wait.inc). Every admission path
    // that serves a connection applies the waiver (scatter groups and scripts, resumed blocking
    // moves, EXEC, FLUSH), so none of them is starved by a
    // window the others hold above its limit. Overshoot: one credit per connection without a
    // group, and at most the limit in total (admit_over_bounded); the snapshot barrier and atomic
    // mode refuse exactly as atomic_try_admit does.
    // INT10A: this is the ONE waiver of every engine. The lean strict engine's own copy
    // (STRICT7STARVE: an unbounded admit_over, reached only where an origin client was passed, so a
    // resumed blocking move or a FLUSH of the lean engine had no waiver -- the blockwake f8 shape)
    // is gone; the lean engine keeps only its telemetry (StrictOrderEvent::LeanWindowOver) and its
    // negative-control build (TOMO_STRICT7STARVE_NC_UNFAIR: no waiver on any path).
    bool atomic_window_full_only(bool force = false) const {
        return !snapshot_atomic_barrier_.load(std::memory_order_seq_cst) &&
               (force || (atomic_mode_state() & kAtomicEnabledBit));
    }
    bool atomic_over_room() const { return atomic_credits_.over_room(); }
    [[gnu::cold, gnu::noinline]] bool atomic_admit_over(uint32_t owner_io, uint64_t& admission_token,
                                                       bool force = false) {
        admission_token = 0;
#if TOMO_STRICT_BUILD && defined(TOMO_STRICT7STARVE_NC_UNFAIR)
        (void)owner_io; (void)force;
        return false;  // negative-control: the unfixed window (refused until a credit is free)
#else
        bool over = false;
        if (!atomic_window_full_only(force) || !atomic_credits_.admit_over_bounded(over))
            return false;
        AtomicAdmissionState& local = thread(owner_io).atomic_admission_state();
        const bool first = local.active++ == 0;
        if (first) atomic_activity_.fetch_add(1, std::memory_order_release);
        if (snapshot_atomic_barrier_.load(std::memory_order_acquire) ||
            (!force && !(atomic_mode_state() & kAtomicEnabledBit))) {
            local.active--;
            if (first) atomic_activity_.fetch_sub(1, std::memory_order_release);
            atomic_credits_.retire();
            return false;
        }
        thread(owner_io).note_atomic_group();
        if (over)  // above the limit (a lost CAS race can also land here, within the limit)
            local.window_over.store(local.window_over.load(std::memory_order_relaxed) + 1,
                                    std::memory_order_relaxed);
#if TOMO_STRICT_BUILD
        strict_order_note(*this, owner_io, StrictOrderEvent::LeanWindowOver);
#endif
        admission_token = 1;
        return true;
#endif
    }
    void set_snapshot_atomic_barrier(bool enabled) {
        if (enabled)
            snapshot_atomic_barrier_.fetch_or(1, std::memory_order_acq_rel);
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
    // and the unit's registered cut kept every owner's version list growing (docs/strict/info11).
    // While such a reader waits for its claims, bits 1..7 of snapshot_atomic_barrier_ count it
    // (bit 0 stays the snapshot's): every admission refuses a NEW atomic group exactly as the
    // snapshot barrier does (atomic_try_admit, atomic_can_admit, atomic_window_full_only,
    // atomic_admit_over test the whole byte; txn_retry_held tests bit 0 only), the admitted groups
    // decide, and the claims place. The reader lowers its count when its last claim is placed, or
    // when it is destroyed first, and rings every IO parked behind the barrier when it can.
    bool census_barrier_raise() {
        uint8_t value = snapshot_atomic_barrier_.load(std::memory_order_relaxed);
        do {
            if ((value >> 1) == 127) return false;  // saturated: this reader waits without a count
        } while (!snapshot_atomic_barrier_.compare_exchange_weak(value, static_cast<uint8_t>(value + 2),
                                                                 std::memory_order_seq_cst,
                                                                 std::memory_order_relaxed));
        return true;
    }
    // Ring only from self_tid's own thread (its ring); a refused IO also re-checks on any credit
    // retirement's doorbell and on its park timeout.
    void census_barrier_lower(uint32_t self_tid, bool ring) {
        snapshot_atomic_barrier_.fetch_sub(2, std::memory_order_seq_cst);
        if (ring) atomic_ring_credit_waiters(self_tid, nullptr, true);
    }
    void atomic_retire_group(uint32_t owner_io, uint64_t admission_token) {
        AtomicAdmissionState& local = thread(owner_io).atomic_admission_state();
        if (admission_token != 1 || !local.active) std::abort();
        local.active--;
        atomic_credits_.retire();
        if (!local.active) atomic_activity_.fetch_sub(1, std::memory_order_release);
    }
    // CREDIT DOORBELL, retirer half: call right after atomic_retire_group() wherever an admitted
    // group finishes (xshard_destroy, EXEC's release_admission). A frame refused by the window
    // stays unconsumed on its IO, and that IO may have nothing else that will ever wake it: its
    // client is waiting for replies and its own groups have retired. This retirement is the event
    // it waits for. One load of the word beside atomic_credits_ (the line retire() just wrote) and
    // one predicted-false branch; the ring runs only while an IO is published. The OOM rollbacks
    // of a just-admitted group do not ring: a waiter that saw the window full also saw at least
    // fifteen other admitted groups (the window is at least 16), and each of those rings here.
    void atomic_credit_doorbell(uint32_t owner_io) {
        if (__builtin_expect(atomic_credit_waiters_.load(std::memory_order_seq_cst) != 0, false))
            atomic_ring_credit_waiters(owner_io);
    }
    // CREDIT DOORBELL, waiter half. An IO calls this on its park path, AFTER arm_blocked(), only
    // when its pre-park sweep left a connection refused by the window. Publish, then re-check:
    // either the re-check observes a retirement (or barrier clear) that preceded the publication,
    // or that retirement's seq_cst load of the waiter word observes the bit and rings this IO.
    // True means room (or no barrier) already exists: the caller must not park. Out of line: it
    // runs once per park, never per command. There is no disarm: a ringer consumes the bit, and a
    // bit left by an IO that woke on its own costs the next retirement one claim and at most one
    // spurious Wake.
    [[gnu::cold, gnu::noinline]] bool atomic_credit_wait_arm(uint32_t io) {
        atomic_credit_waiters_.fetch_or(uint64_t{1} << (io & 63), std::memory_order_seq_cst);
        return atomic_can_admit(io);
    }
    // Runs on self_tid's own thread (a retiring IO, whose AtomicAdmissionState is owner-written,
    // or the snapshot writer), so the Wake is prepared on that thread's own ring and leaves with
    // its next submit. A retirement frees one credit, so it rings one published bit; `all` rings
    // every one (the snapshot barrier clear releases them all at once). Bit b stands for thread
    // ids b and b+64, and every parked holder of a claimed bit is woken. The scan starts one past
    // the bit this thread rang last, so waiters are rung in turn and one that re-publishes quickly
    // cannot take every wake from another. A claimed bit whose holders are all awake (timeout or
    // another CQE) needs no wake, since they re-check on their own next pass; it passes on.
    [[gnu::cold, gnu::noinline]] void atomic_ring_credit_waiters(uint32_t self_tid,
                                                                 Ring* mine = nullptr,
                                                                 bool all = false) {
        ThreadCtx& self = thread(self_tid);
        if (!mine) mine = self.ring();
        if (!mine) return;
        uint8_t& cursor = self.atomic_admission_state().credit_ring_cursor;
        const uint32_t shift = cursor & 63u;
        const uint64_t raw = atomic_credit_waiters_.load(std::memory_order_seq_cst);
        uint64_t bits = shift ? (raw >> shift) | (raw << (64u - shift)) : raw;
        while (bits) {
            const uint32_t pos = (static_cast<uint32_t>(__builtin_ctzll(bits)) + shift) & 63u;
            bits &= bits - 1;
            const uint64_t bit = uint64_t{1} << pos;
            if (!(atomic_credit_waiters_.fetch_and(~bit, std::memory_order_acq_rel) & bit))
                continue;  // another ringer consumed it
            bool rang = false;
            for (uint32_t io = pos; io < nthreads(); io += 64) {
                ThreadCtx& waiter = thread(io);
                if (io == self_tid || !waiter.ring() || !waiter.parked()) continue;
                // Send one msg_ring Wake (eventfd mail under epoll) using this thread's ring
                // and count it in wakes_sent.
                waiter.wake_if_parked(*mine, self.sig());
                rang = true;
            }
            if (!rang) continue;
            cursor = static_cast<uint8_t>(pos + 1);
            if (!all) return;
        }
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
    uint64_t atomic_commit_reserve(uint64_t tickets = 1) {
#if TOMO_STRICT_BUILD
        order::assert_draw("commit reserve");
#endif
        if (!tickets) std::abort();
#if TOMO_STRICT_BUILD && defined(TOMO_ORDER_COUNT_M)
        return ord_commit_.reserve(tickets);
#else
#if !TOMO_STRICT_BUILD
        atomic_commit_inflight_.fetch_add(1, std::memory_order_seq_cst);
#endif
        return commit_seq_.fetch_add(tickets, std::memory_order_seq_cst) + 1;
#endif
    }
#ifdef TOMO_PUBLISHFIX_TEST
    inline static void (*test_after_drawn)(Server&) = nullptr;
#endif
#if TOMO_STRICT_BUILD
    void atomic_commit_publish() = delete;
    void atomic_commit_publish(uint64_t first, uint64_t n = 1) {
        if (ord_commit_.publish(first, n)) strict_iop_.m_advanced(order::current_owner);
        else if (atomic_commit_safe_.load(std::memory_order_relaxed) < first + n - 1)
            atomic_commit_windows_.fetch_add(1, std::memory_order_relaxed);
    }
#else
    void atomic_commit_publish() {
        // Loaded BEFORE the decrement on purpose: it is the value whose publication the count
        // still proves. Reading it after would let a ticket drawn by a newcomer ride in.
        uint64_t drawn = commit_seq_.load(std::memory_order_seq_cst);
#ifdef TOMO_PUBLISHFIX_TEST
        if (test_after_drawn) test_after_drawn(*this);
#endif
        if (atomic_commit_inflight_.fetch_sub(1, std::memory_order_acq_rel) != 1) {
            // Another committer is still between its draw and its store, so the watermark stays
            // where it is and every reader's cut stays below that undecided ticket. Counting it is
            // how the regression battery proves the guarded window actually opened.
            atomic_commit_windows_.fetch_add(1, std::memory_order_relaxed);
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
            if (newer <= drawn || atomic_commit_inflight_.load(std::memory_order_seq_cst) != 0)
                return;
            drawn = newer;
        }
    }
#endif
    // Reserve consecutive tickets in one commit bracket. The callback must publish every
    // decision word before atomic_commit_publish advances the safe watermark. DEBUG
    // hop delay stalls before the first store (zero in production), widening this closed
    // window for a single ticket or a batch without adding a per-read retry.
    template <typename StoreTickets>
    uint64_t atomic_commit_batch(uint64_t tickets, StoreTickets&& store_tickets) {
        const uint64_t first = atomic_commit_reserve(tickets);
        const uint32_t stall = debug_hop_delay_.load(std::memory_order_relaxed);
        if (__builtin_expect(stall != 0, false)) debug_stall_us(stall);
        store_tickets(first);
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
    template <typename PublishMembers>
    uint64_t atomic_commit_group_cas(std::atomic<uint64_t>& epoch,
                                     PublishMembers&& publish_members) {
        const uint64_t ticket = atomic_commit_reserve();
        const uint32_t stall = debug_hop_delay_.load(std::memory_order_relaxed);
        if (__builtin_expect(stall != 0, false)) debug_stall_us(stall);
        uint64_t undecided = 0;
        const bool won =
            epoch.compare_exchange_strong(undecided, ticket, std::memory_order_acq_rel);
        if (won) publish_members(ticket);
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
    void sample_retention(uint32_t owner, TxnCounter counter, uint64_t bytes) {
        txn_counters_[owner].values[static_cast<unsigned>(counter)].store(bytes, std::memory_order_relaxed);
    }
    uint64_t txn_counter(TxnCounter counter) const {
        uint64_t total = 0;
        const bool retention_gauge = counter == TxnCounter::RetainedExecBytes ||
                                     counter == TxnCounter::RetainedReplyBytes;
        for (uint32_t owner = 0; owner < nthreads(); ++owner) {
            // A split IO->EX flip stops client cron on the former IO owner.
            // Its last sample must not remain in the process gauge forever.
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
    MultiRetryLane& multi_retry_lane(uint32_t io) { return multi_retry_lanes_[io]; }
    // Worker tid alone owns its completion-notice retry vector. For a full EX-to-IO
    // channel without a ready-mask slot, keep retire_queued claimed so the Client can
    // be neither released nor migrated, and repost on later owner passes counted as
    // work. Dropping the claim leaves progress to the IO's periodic serve backstop.
    // If retry-vector allocation fails, policies 0/1 retain that backstop. Policy
    // 2 publishes a cold recovery event: dormant clients are not scanned per pass.
    std::vector<Client*>& notify_retries(uint32_t tid) { return notify_retries_[tid]; }
    void defer_completion_notice(uint32_t tid, Client* client) {
        try {
            notify_retries_[tid].push_back(client);
        } catch (const std::bad_alloc&) {
            const auto io = client->ifid_thread();
            auto* groups = wb_group_thread(io);
            client->retire_queued().store(
                false,
                std::
                    memory_order_release);
            // Do not touch client after dropping its lifetime claim. The IO
            // sidecar belongs to the physical thread and survives migration.
            if (groups) {
                groups->routes.missed_notice.store(true, std::memory_order_seq_cst);
                if (auto* producer = thread(tid).ring())
                    thread(io).wake_if_parked(*producer, thread(tid).sig());
            }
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
    bool ord_prepare_park(unsigned owner) { return strict_iop_.prepare_park(owner, atomic_commit_safe_); }
    bool strict_m_wait(unsigned owner, uint64_t target) {
        return strict_iop_.m_waiters().arm(owner, target, atomic_commit_safe_);
    }
    void strict_m_hold(bool on) { strict_iop_.hold_m(on, ord_commit_, order::current_owner); }
    order::Iop& strict_iop() { return strict_iop_; }
    const order::Iop& strict_iop() const { return strict_iop_; }
    uint64_t order_commit_overflows() const { return ord_commit_.overflows.load(); }
#endif
    uint64_t atomic_snapshot() const { return atomic_commit_safe_.load(std::memory_order_seq_cst); }
    uint64_t script_crossshard_max_bytes() const { return script_stage_bytes_; }
    uint64_t script_crossshard_workbench_bytes() const { return 2 * script_stage_bytes_; }
    uint32_t script_crossshard_conflict_retries() const { return 8; }
    uint32_t script_crossshard_cut_slots() const { return 4; }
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
    IdleStats& idle_stats(uint32_t tid) { return idle_stats_[tid]; }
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
    uint64_t script_front_runs() const {
        uint64_t total = 0;
        for (const auto& lane : script_claim_first_) total += lane.front_runs.load();
        return total;
    }
    // Each IO owns its hints; each running thread owns its front-run counter writes.
    // INFO only reads the per-thread atomics.
    struct alignas(64) ScriptClaimFirstLane {
        struct Hint { uint64_t identity = 0; bool wrote = true; bool valid = false; };
        std::array<Hint, 64> hints{};  // fixed storage, accessed only by this IO
        std::atomic<uint64_t> starts{0}, commits{0}, readonly_uses{0}, front_runs{0};
        std::atomic<uint64_t> wave_inline_runs{0}, wave_arenas{0};
    };
    ScriptClaimFirstLane& script_claim_first_lane(uint32_t io) { return script_claim_first_[io]; }
    uint64_t script_claim_first_stat(unsigned which) const {
        uint64_t total = 0;
        for (const auto& lane : script_claim_first_)
            total += (which == 0 ? lane.starts : which == 1 ? lane.commits : lane.readonly_uses)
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
    enum class ScriptOnewaveCounter : unsigned { Place, ArrivalParks, WaitPolls, BlindRestarts, Wounds, Count };
    struct alignas(64) ScriptOnewaveLane {
        std::atomic<uint64_t> counters[static_cast<unsigned>(ScriptOnewaveCounter::Count)]{};
    };
    void note_script_onewave(uint32_t tid, ScriptOnewaveCounter counter) {
        script_onewave_[tid].counters[static_cast<unsigned>(counter)].fetch_add(1, std::memory_order_relaxed);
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
        script_keys_released_.fetch_add(1, std::memory_order_relaxed);
    }
    void note_script_forced_write() {
        script_write_tickets_forced_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t script_keys_armed() const { return script_keys_armed_.load(); }
    uint64_t script_keys_released() const { return script_keys_released_.load(); }
    uint64_t script_intents_live() const {
        const uint64_t armed = script_keys_armed_.load(std::memory_order_acquire);
        return armed - script_keys_released_.load(std::memory_order_acquire);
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
    bool script_try_certification() {
        bool expected = false;
        return script_certification_active_.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel, std::memory_order_relaxed);
    }
    void script_finish_certification() {
        if (!script_certification_active_.exchange(false, std::memory_order_release)) std::abort();
    }
    // The raw drawn sequence. NOT a read cut: it may already name a group whose epoch word still
    // reads zero. Only the instrumentation compares the two.
    uint64_t atomic_commit_drawn() const { return commit_seq_.load(std::memory_order_seq_cst); }
    void publish_atomic_read_floor(uint32_t thread, uint64_t floor) {
        atomic_read_floors_[thread].store(floor, std::memory_order_seq_cst);
    }
#if TOMO_STRICT_BUILD
    // POOL20 (xshard.h): the IO thread's list of pools holding a finite floor, and the value it last
    // stored in its slot. IO thread `thread` only (ScatterArenaPool::publish_snapshot_floor).
    ScatterArenaPool*& strict_floor_pools(uint32_t thread) { return strict_floor_io_[thread].pools; }
    uint64_t& strict_floor_slot(uint32_t thread) { return strict_floor_io_[thread].slot; }
#endif
    void note_atomic_snapshot_complete(uint32_t thread) {
        atomic_snapshot_completions_[thread].fetch_add(1, std::memory_order_release);
    }
    uint64_t atomic_snapshot_completions(uint32_t thread) const {
        return atomic_snapshot_completions_[thread].load(std::memory_order_acquire);
    }
    uint64_t atomic_read_floor() const {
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
    uint64_t atomic_groups() const {
        uint64_t groups = 0;
        for (uint32_t io : placement_.ifid_threads()) groups += thread(io).atomic_groups();
        return groups;
    }
    uint64_t atomic_inflight() const { return atomic_credits_.active(); }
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
            opened += atomic_apply_slots_[tid].opened.load(std::memory_order_acquire);
        if (closed > opened) std::abort();
        return opened - closed;
    }
    void atomic_apply_open(uint32_t tid, std::atomic<bool>& flag) {
        if (tid >= nthreads()) std::abort();
        // Publish the counter before making the close claim available to another thread.
        atomic_apply_slots_[tid].opened.fetch_add(1, std::memory_order_release);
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
        return atomic_window_stalls_.load(std::memory_order_relaxed);
    }
    // BUGS9 INFO witnesses: groups the full-window waiver admitted above the limit
    // (atomic_admit_over), and connections that joined an IO's capacity FIFO (a frame refused by a
    // full atomic window or a full owner inbox; IoLoop::capacity_wait_join).
    uint64_t atomic_window_over() const {
        uint64_t total = 0;
        for (uint32_t tid = 0; tid < nthreads(); ++tid)
            total += thread(tid).atomic_admission_state().window_over.load(std::memory_order_relaxed);
        return total;
    }
    uint64_t io_capacity_waits() const {
        uint64_t total = 0;
        for (uint32_t tid = 0; tid < nthreads(); ++tid)
            total += thread(tid).atomic_admission_state().capacity_waits.load(std::memory_order_relaxed);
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
    const RlDrainCounters& rl_drain_counters(uint32_t tid) const {
        return rl_drain_counters_[tid];
    }
    // TEST HOOK: effective local-read LANE CAPACITY for admission. 0 means
    // derive, which is kInboxSlots and is what production always runs. A non-zero value only makes
    // the armed parser stop admitting sooner; the physical ring keeps its kInboxSlots entries and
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
        ExWeaveGate gate; // Written only by this worker; never read by INFO.
        alignas(64) std::atomic<uint64_t> feedback[7]{};
        void publish_gate() {
            const uint64_t v[] = {gate.mode, gate.switches[1], gate.switches[0],
                                  gate.probes, gate.cost[0], gate.cost[1], gate.outliers};
            for (unsigned i = 0; i < 7; ++i) feedback[i].store(v[i], std::memory_order_relaxed);
        }
        alignas(64) std::atomic<uint64_t> counts[12]{}; // objects, value lines, batches, tag misses, write lines
    };
    ExWeaveStats& ex_weave_stats(uint32_t worker) { return ex_weave_stats_[worker]; }
    uint64_t ex_weave_total(unsigned index) const {
        uint64_t total = 0;
        for (const auto& stat : ex_weave_stats_)
            total += stat.counts[index].load(std::memory_order_relaxed);
        return total;
    }
    FusedDrainBudget& fused_drain_budget(uint32_t worker) {
        return fused_drain_budgets_[worker];
    }
#if TOMO_SPLIT_BUILD  // split executors' capped-drain statistics (tomokv-split)
    struct alignas(64) SplitDrainStats {
        // Single owner writes; INFO reads. No atomic RMW on the command path.
        std::atomic<uint64_t> bounded{0}, max_tasks{0};
        uint64_t pass_tasks = 0; // Owner-only scratch, never read by INFO.
    };
    SplitDrainStats& split_drain_stats(uint32_t worker) { return split_drain_stats_[worker]; }
#endif
    struct alignas(64) ScanSpreadStats {
        uint64_t sequence = 0; // Only this IFID producer advances it.
        std::atomic<uint64_t> walks{0}, spread{0}, split_drains{0};
        std::atomic<uint64_t> starts[256]{};
    };
    ScanSpreadStats& scan_spread_stats(uint32_t worker) { return scan_spread_stats_[worker]; }
    struct alignas(64) LongYieldStats {
        std::atomic<uint64_t> commands{0}, slices{0}, resumptions{0}, pins{0}, bounded{0};
    };
    LongYieldStats& long_yield_stats(uint32_t worker) { return long_yield_stats_[worker]; }
    LongYieldStats& long_yield_scan_stats(uint32_t worker) { return long_yield_scan_stats_[worker]; }
    struct alignas(64) LongYieldServiceStats {
        std::atomic<uint64_t> slices{0}, timed{0}, drained{0}, max_ns{0};
        std::atomic<uint64_t> rule_slices[3]{};
    };
    LongYieldServiceStats& long_yield_service_stats(uint32_t worker) { return long_yield_service_stats_[worker]; }
    struct alignas(64) ExChainStats {
        std::atomic<uint64_t> batches{0}, tasks{0};
    };
    ExChainStats& ex_chain_stats(uint32_t worker) { return ex_chain_stats_[worker]; }
    uint64_t ex_chain_total(bool tasks) const {
        uint64_t total = 0;
        for (const auto& stat : ex_chain_stats_)
            total += (tasks ? stat.tasks : stat.batches).load(std::memory_order_relaxed);
        return total;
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
    // half of this hook (ExLoopT::debug_fanout_stall_local). That path never loads this atomic --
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
    uint32_t atomic_credit_pool() const { return atomic_credits_.pool(); }
    uint32_t atomic_credit_debt() const { return atomic_credits_.debt(); }

    // A mailbox belongs to a physical worker, across fused/split roles and shard migrations.
    // Callers copy the result before their next snapshot call; only the consumer-owned slot is read.
    LiveConfigSnapshot live_config_snapshot(uint32_t reader_tid) const {
        return live_config_mailboxes_[reader_tid].read(live_config_version_).live;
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
        // This unfinished IO command itself holds the IO drain. Owners can
        // apply configuration during that drain; waiting for Idle would form
        // a cycle. A later ownership transfer installs the current mask in
        // adopt_shard_owner_state before publishing the new owner.
        for (uint32_t sid = 0; sid < nshards(); ++sid)
            if (live_config_mailboxes_[worker_of_shard(sid)].applied() < version) return false;
        return true;
    }
    void set_maxmemory_config(uint64_t memory, MaxmemoryPolicy policy, uint32_t samples,
                              bool set_memory = true, bool set_policy = true,
                              bool set_samples = true) {
        const uint64_t write_version = begin_live_config_update();
        if (set_memory) live_maxmemory_.store(memory, std::memory_order_relaxed);
        if (set_policy)
            live_maxmemory_policy_.store(static_cast<uint8_t>(policy), std::memory_order_relaxed);
        if (set_samples) live_maxmemory_samples_.store(samples, std::memory_order_relaxed);
        end_live_config_update(write_version);
    }
    // A gate only: whether maxmemory is configured at all. Readers that need the limit and
    // policy together take the committed mailbox copy (live_config_snapshot).
    bool maxmemory_configured() const {
        return live_maxmemory_.load(std::memory_order_acquire) != 0;
    }
    void set_notify_events(uint32_t value) {
        const uint64_t write_version = begin_live_config_update();
        live_notify_events_.store(value, std::memory_order_relaxed);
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
    void notify_event_fired() { notify_events_fired_.fetch_add(1, std::memory_order_relaxed); }
    void notify_event_dropped(uint64_t count = 1) {
        notify_events_dropped_.fetch_add(count, std::memory_order_relaxed);
    }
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
        if (pubsub_inflight_.fetch_sub(1, std::memory_order_relaxed) == 0) std::abort();
    }
    // Fanout reporting: blobs is a lifetime gauge that must drain to zero.
    // deliveries / delivery_batches witnesses batching; one event per delivery
    // would yield a ratio of 1. Tests must observe real batching to validate that path.
    void pubsub_blob_created() { pubsub_blobs_.fetch_add(1, std::memory_order_relaxed); }
    void pubsub_blob_retired() {
        if (pubsub_blobs_.fetch_sub(1, std::memory_order_relaxed) == 0) std::abort();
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
    bool pubsub_notification_reserve(uint64_t count, uint64_t limit) {
        uint64_t current = pubsub_inflight_.load(std::memory_order_relaxed);
        while (count <= limit && current <= limit - count) {
            if (pubsub_inflight_.compare_exchange_weak(
                    current, current + count, std::memory_order_relaxed, std::memory_order_relaxed))
                return true;
        }
        return false;
    }
    void pubsub_notification_retire(uint64_t count) {
        const uint64_t previous = pubsub_inflight_.fetch_sub(count, std::memory_order_relaxed);
        if (previous < count) std::abort();
    }
    void pubsub_pending_started() { pubsub_pending_.fetch_add(1, std::memory_order_relaxed); }
    void pubsub_pending_finished() {
        if (pubsub_pending_.fetch_sub(1, std::memory_order_relaxed) == 0) std::abort();
    }
    void pubsub_home_entry_added() { pubsub_home_entries_.fetch_add(1, std::memory_order_relaxed); }
    void pubsub_home_entry_removed() {
        if (pubsub_home_entries_.fetch_sub(1, std::memory_order_relaxed) == 0) std::abort();
    }
    void pubsub_active_channel_added(bool shard = false) {
        (shard ? pubsub_shard_channels_ : pubsub_active_channels_)
            .fetch_add(1, std::memory_order_relaxed);
    }
    void pubsub_active_channel_removed(bool shard = false) {
        auto& value = shard ? pubsub_shard_channels_ : pubsub_active_channels_;
        if (value.fetch_sub(1, std::memory_order_relaxed) == 0) std::abort();
    }
    void pubsub_subscription_added(bool pattern, bool shard = false) {
        (shard ? pubsub_shard_subscriptions_
               : (pattern ? pubsub_pattern_subscriptions_ : pubsub_subscriptions_))
            .fetch_add(1, std::memory_order_relaxed);
    }
    void pubsub_subscription_removed(bool pattern, bool shard = false) {
        auto& value = shard ? pubsub_shard_subscriptions_
                            : (pattern ? pubsub_pattern_subscriptions_ : pubsub_subscriptions_);
        if (value.fetch_sub(1, std::memory_order_relaxed) == 0) std::abort();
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
    uint64_t reserved_file_descriptors() const {
        return 32 +
               placement_.total_threads() *
                   (2ull + (cfg_.net_io == NetIoEngine::Epoll) + !kSingleDatabase +
                    (cfg_.port != 0) + (cfg_.tls_port != 0)) +
               (cfg_.unixsocket && *cfg_.unixsocket ? 1 : 0);
    }

    [[gnu::cold, gnu::noinline]] uint64_t open_file_client_capacity(uint32_t requested) const {
        rlimit limit{};
        if (::getrlimit(RLIMIT_NOFILE, &limit) != 0) return 0;
        const uint64_t reserve = reserved_file_descriptors();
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

    void check_tcp_backlog_settings() const {
        std::FILE* file = std::fopen("/proc/sys/net/core/somaxconn", "r");
        if (!file) return;
        int somaxconn = 0;
        const bool read = std::fscanf(file, "%d", &somaxconn) == 1;
        std::fclose(file);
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
    }

    void refresh_climon_armed() {
        const auto snapshot = [this] {
            uint32_t armed = 0;
            if (climon_monitors_.load(std::memory_order_relaxed)) armed |= kClimonMonitor;
            if (climon_tracking_.load(std::memory_order_relaxed)) armed |= kClimonTracking;
            if (climon_pause_end_ms_.load(std::memory_order_relaxed)) armed |= kClimonPause;
            if (climon_reply_.load(std::memory_order_relaxed)) armed |= kClimonReply;
            return armed;
        };
        uint32_t armed = snapshot();
        for (;;) {
            // The acquire half observes all mutations preceding earlier refreshes
            // in the word's modification order. Recheck AFTER publishing so a
            // delayed remover cannot leave its stale zero after a newer armer.
            // Only this cold writer retries; per-batch readers retain one load.
            climon_armed_.exchange(armed, std::memory_order_acq_rel);
            const uint32_t current = snapshot();
            if (current == armed) return;
            armed = current;
        }
    }

    void refresh_client_cron_armed() {
        const bool normal = live_obuf_normal_hard_.load(std::memory_order_relaxed) != 0 ||
                            live_obuf_normal_soft_.load(std::memory_order_relaxed) != 0;
        const bool pubsub = live_obuf_pubsub_hard_.load(std::memory_order_relaxed) != 0 ||
                            live_obuf_pubsub_soft_.load(std::memory_order_relaxed) != 0;
        client_obuf_armed_.store(uint8_t(normal) | (uint8_t(pubsub) << 1), std::memory_order_release);
        // Buffer reclamation is unconditional, even when timeout and output limits are off.
        client_cron_armed_.store(true, std::memory_order_release);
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
    void end_live_config_update(uint64_t write_version) {
        const LiveConfigValues next = capture_live_config(write_version + 1);
        if (live_config_mailboxes_)
            for (uint32_t tid = 0; tid <= nthreads(); tid++)
                live_config_mailboxes_[tid].publish(live_config_committed_, next);
        live_config_committed_ = next;
        live_config_version_.store(write_version + 1, std::memory_order_release);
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
#if TOMO_SPLIT_BUILD
    FlipController flipctl_;
#else
    // splitout: every FLIP-only member below is compiled out of the default build. Its bytes stay
    // as inert padding of exactly the same size, so every other Server member keeps its offset
    // (the split build static_asserts each size against the real members; I-2 checks offsets).
    alignas(8) unsigned char flipctl_storage_[1752];
#endif

    // Router is authoritative at bucket granularity. This commit-only derivative exists solely so
    // shard-granularity dispatch remains one flat-array load.
    std::atomic<uint32_t> shard_owner_[256] = {};

    // FLIP is a cold, manually driven control-plane transaction.  The stage store is the global
    // dispatch barrier; acknowledgements are tagged with the transaction epoch so a late wakeup
    // from an earlier attempt cannot satisfy a later stage.
    std::mutex shape_transition_mu_;
    std::atomic<FlipStage> flip_stage_{FlipStage::Idle};
    std::atomic<uint64_t> flip_epoch_{0};
#if TOMO_SPLIT_BUILD
    std::atomic<uint64_t> flip_deadline_ns_{0};
    std::atomic<uint32_t> flip_target_io_{0};
    std::atomic<uint32_t> flip_target_ex_{0};
#else
    alignas(8) unsigned char flip_target_storage_[16];
#endif
    std::atomic<uint64_t> flip_ack_[kMaxThreads] = {};
#if TOMO_SPLIT_BUILD
    Role flip_convert_[kMaxThreads] = {};
    uint32_t flip_surviving_io_[kMaxThreads] = {};
    uint32_t flip_surviving_io_count_ = 0;
    // Count planned transfers dropped because a source finds a closing client during
    // ClientPrepare. The counter occupies the slot after flip_surviving_io_count_.
    std::atomic<uint32_t> flip_dropped_client_transfers_{0};
    std::vector<Client*> flip_client_plan_[kMaxThreads];
    std::vector<uint32_t> flip_client_destinations_[kMaxThreads];
    // Final count per surviving IO: the planner writes it, then sources adjust it
    // when dropping a closing planned client. Atomic quotas permit those updates.
    std::atomic<uint32_t> flip_client_quota_[kMaxThreads] = {};
    uint32_t flip_bucket_quota_[kMaxThreads] = {};
    uint32_t flip_shard_destination_[256] = {};
    std::atomic<uint32_t> flip_incoming_clients_[kMaxThreads] = {};
    std::atomic<uint32_t> flip_source_clients_[kMaxThreads] = {};
    uint32_t flip_planned_client_transfers_ = 0;
    uint32_t flip_planned_shard_transfers_ = 0;
    uint32_t flip_coordinator_ = UINT32_MAX;
#else
    alignas(8) unsigned char flip_plan_storage_[9876];
#endif
    uint32_t unix_owner_tid_ = UINT32_MAX;
#if TOMO_SPLIT_BUILD
    std::atomic<bool> flip_failed_{false};
    // DEBUG FLIP-STAGE-HOLD defaults to zero; occupies padding after flip_failed_.
    std::atomic<uint16_t> debug_flip_stage_hold_us_{0};
#else
    unsigned char flip_failed_storage_[4];
#endif
    // Diagnostic stale-stage refusals from flip_stage_owed; wraps at 2^32. Shares
    // the fixed padding after flip_failed_ with the stage-hold hook.
    mutable std::atomic<uint32_t> flip_stale_stage_refusals_{0};
#if TOMO_SPLIT_BUILD
    mutable std::mutex flip_error_mu_;
    std::string flip_error_;
    std::atomic<uint64_t> flip_completed_{0};
    std::atomic<uint64_t> flip_refused_{0};
    std::atomic<uint64_t> flip_clients_transferred_{0};
    std::atomic<uint64_t> flip_active_transfers_{0};
    std::atomic<uint64_t> flip_last_transfers_{0};
    std::atomic<uint64_t> flip_bucket_weight_spread_before_{0};  // fixed point, /1024
    std::atomic<uint64_t> flip_bucket_weight_spread_after_{0};
    std::atomic<uint64_t> flip_client_weight_spread_before_{0};
    std::atomic<uint64_t> flip_client_weight_spread_after_{0};
    std::atomic<uint64_t> flip_bucket_bytes_spread_before_{0};
    std::atomic<uint64_t> flip_bucket_bytes_spread_after_{0};
    std::atomic<uint64_t> flip_conservation_checks_{0};
    std::atomic<uint64_t> flip_conservation_violations_{0};
#else
    alignas(8) unsigned char flip_error_storage_[176];
#endif

    // The monitor publishes PlanReady; the IO coordinator alone starts drains.
    // EX movement uses FLIP quiescence; client movement pauses the selected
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
    uint32_t lb_bucket_hot_streak_ = 0;
    uint32_t lb_client_hot_streak_ = 0;
    bool lb_prefer_client_ = false;
    std::atomic<uint64_t> lb_ticks_{0};
    std::atomic<uint64_t> lb_bucket_moves_{0};
    std::atomic<uint64_t> lb_client_moves_{0};
    std::atomic<uint64_t> lb_bucket_cross_domain_moves_{0};
    std::atomic<uint64_t> lb_client_cross_domain_moves_{0};
    std::atomic<uint64_t> lb_no_candidate_{0};
    std::atomic<uint64_t> lb_hysteresis_refused_{0};
    std::atomic<uint64_t> lb_cooldown_refused_{0};
    std::atomic<uint64_t> lb_transition_refused_{0};
    std::atomic<uint64_t> lb_capacity_refused_{0};
    std::atomic<uint64_t> lb_client_refused_{0};
    std::atomic<uint64_t> lb_hot_bucket_refused_{0};
    std::atomic<uint64_t> lb_bucket_weight_spread_current_{0};
    std::atomic<uint64_t> lb_bucket_weight_spread_before_{0};
    std::atomic<uint64_t> lb_bucket_weight_spread_after_{0};
    std::atomic<uint64_t> lb_client_weight_spread_current_{0};
    std::atomic<uint64_t> lb_client_weight_spread_before_{0};
    std::atomic<uint64_t> lb_client_weight_spread_after_{0};
    std::atomic<uint64_t> lb_bucket_bytes_spread_current_{0};
    std::atomic<uint64_t> lb_bucket_bytes_spread_before_{0};
    std::atomic<uint64_t> lb_bucket_bytes_spread_after_{0};

    // Weighted-placement state is absent when both key-lb and client-lb are 0. Bucket arrays
    // are indexed by the immutable routing id; client state is keyed by the immutable connection id. The mutex is a
    // once-per-controller-beat/read-side lock and is never acquired on an operation path.
    std::unique_ptr<LbAutotune> lb_policy_;
    mutable std::mutex lb_signal_mu_;
    std::vector<uint32_t> lb_bucket_last_samples_;
    std::vector<double> lb_bucket_weight_;
    std::vector<uint64_t> lb_shard_last_move_ms_;  // physical shard is the transfer unit
    std::vector<uint64_t> lb_thread_last_busy_;
    std::vector<uint64_t> lb_thread_last_idle_;
    std::vector<double> lb_thread_occupancy_;
    bool lb_bucket_primed_ = false;
    bool lb_occupancy_primed_ = false;
    std::unordered_map<uint64_t, LbClientSignal> lb_clients_;
    std::atomic<uint64_t> lb_client_owner_weight_[kMaxThreads] = {};
    // Boot-derived cold state, separate from the user configuration.
    bool smt_mode_ = false;
    uint64_t script_stage_bytes_ = 4ull * 1024 * 1024;
    std::atomic<uint32_t> loading_{0};

    std::atomic<uint64_t> next_client_id_{1};
    std::atomic<bool> shutting_down_{false};
    std::atomic<uint64_t> live_clients_{0};
    std::atomic<uint64_t> rejected_conns_{0};
    std::atomic<uint64_t> client_output_buffer_limit_disconnections_{0};
    std::atomic<uint64_t> blocked_clients_{0};
    std::atomic<uint64_t> blocking_waiters_{0};
    std::atomic<uint64_t> live_config_version_{0};
    std::atomic<uint64_t> live_maxmemory_{0};
    std::atomic<uint8_t> live_maxmemory_policy_{static_cast<uint8_t>(MaxmemoryPolicy::NoEviction)};
    std::atomic<uint32_t> live_maxmemory_samples_{5};
    std::atomic<uint32_t> live_maxclients_{10000};
    std::atomic<uint32_t> live_timeout_{0};
    std::atomic<uint32_t> live_tcp_keepalive_{300};
    std::atomic<bool> client_cron_armed_{true};
    std::atomic<uint8_t> client_obuf_armed_{2};
    std::atomic<uint64_t> live_obuf_normal_hard_{0};
    std::atomic<uint64_t> live_obuf_normal_soft_{0};
    std::atomic<uint32_t> live_obuf_normal_seconds_{0};
    std::atomic<uint64_t> live_obuf_pubsub_hard_{32ull * 1024 * 1024};
    std::atomic<uint64_t> live_obuf_pubsub_soft_{8ull * 1024 * 1024};
    std::atomic<uint32_t> live_obuf_pubsub_seconds_{60};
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
    order::Iop strict_iop_;
#endif
    std::atomic<uint8_t> snapshot_atomic_barrier_{0};  // bit 0: snapshot
    AtomicApplySlot atomic_apply_slots_[kMaxThreads] = {};
    std::atomic<uint64_t> atomic_window_stalls_{0};
    std::atomic<uint32_t> debug_atomic_direct_defer_{0};
    WbByteRow wb_byte_rows_[kMaxThreads];
    std::unique_ptr<wblat::Thread[]> wblat_threads_;  // policy 2 only, boot allocation
    RlDrainCounters rl_drain_counters_[kMaxThreads];
    std::atomic<uint32_t> debug_read_local_lane_cap_{0};  // 0 = derive (kInboxSlots)
    std::atomic<uint32_t> debug_hop_delay_{0};
    std::atomic<bool> debug_atomic_commit_hold_{false};
    std::atomic<uint32_t> debug_atomic_read_delay_{0};
    std::atomic<uint32_t> debug_atomic_fanout_defer_{0};
    ExWeaveStats ex_weave_stats_[kMaxThreads];
    ExChainStats ex_chain_stats_[kMaxThreads];
#if TOMO_SPLIT_BUILD
    SplitDrainStats split_drain_stats_[kMaxThreads];
#else
    alignas(64) unsigned char split_drain_storage_[64 * kMaxThreads];  // inert, same offsets
#endif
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
    AtomicAdmissionCredits atomic_credits_;
    // Credit waiters: bit b names physical ids b and b+64. The word shares the
    // atomic_credits_ cache line, so retirement reads a line its RMW already writes.
    // The word and padding occupy a fixed 16-byte slot before atomic_activity_.
    std::atomic<uint64_t> atomic_credit_waiters_{0};
    uint32_t atomic_credit_layout_padding_[2] = {};
    static_assert(kMaxThreads <= 128, "atomic_credit_waiters_ maps two thread ids to each bit");
    // Enabled is the high bit; every IO with admitted groups and every live record contributes
    // one low-bit unit. Exact group counts belong to atomic_credits_.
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
    std::atomic<bool> script_certification_active_{false};
    std::atomic<uint64_t> pubsub_inflight_{0};
    std::atomic<uint64_t> pubsub_blobs_{0};
    std::atomic<uint64_t> pubsub_deliveries_{0};
    std::atomic<uint64_t> pubsub_delivery_batches_{0};
    std::atomic<uint64_t> pubsub_forwarded_stale_{0};
    std::atomic<uint64_t> pubsub_pending_{0};
    std::atomic<uint64_t> pubsub_home_entries_{0};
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
    // Owned only when LB is enabled. The monitor fills vectors/epochs under the
    // shape-transition lock and seq_cst-publishes PlanReady; the IO coordinator
    // acquires and consumes it. client_readers protects the separate active drain
    // record during cancellation. Allocation failure refuses planning; a stale
    // epoch or a live reader defers/discards consumption before record reuse.
    struct LbPlan {
        uint64_t flip_epoch = 0, lb_epoch = 0;
        bool choose_client = false;
        LbClientMove client;
        std::vector<LbShardMove> shards;
        double shard_before = 0, shard_after = 0, bytes_before = 0, bytes_after = 0;
        double client_before = 0, client_after = 0;
        std::atomic<uint32_t> client_readers{0};  // cold record lifetime; absent when LB=0
    };
    std::unique_ptr<LbPlan> lb_plan_;                    // absent with both balancers off
    // Listener records shared by FLIP (tomokv-split) and CONFIG port/bind rebinds (both builds).
    std::shared_ptr<FlipListenerState> flip_listeners_;  // first real FLIP; never on an operation

    // Transaction-only counters occupy the cold tail. Each slot has one physical
    // owner writer; INFO reads them with relaxed loads.
    TxnOwnerCounters txn_counters_[kMaxThreads];
    ExecPollCounters exec_poll_counters_[kMaxThreads];
    MultiRetryLane multi_retry_lanes_[kMaxThreads];
    std::atomic<uint32_t> debug_txn_place_defer_{0};
    // Cold client-cron policy occupies the tail, outside owner/publication fields.
    ClientHz client_hz_;
    DebugSleepCoordinator<kMaxThreads, Ring::kWaitTimeoutMs> debug_sleep_;

    // Cold script-escalation state stays at the tail, outside ordinary dispatch.
    std::atomic<uint64_t> script_crossshard_window_waits_{0};
    std::atomic<uint64_t> script_escalations_{0};
    std::atomic<uint64_t> script_escalated_commits_{0};
    std::atomic<uint64_t> script_waiters_peak_{0};
    std::atomic<uint32_t> debug_script_apply_defer_{0};
    // One cache line per physical worker, owned for this Server's lifetime.
    std::unique_ptr<IdleStats[]> idle_stats_{new IdleStats[kMaxThreads]};
    std::array<ScriptClaimFirstLane, kMaxThreads> script_claim_first_;
    std::atomic<bool> debug_script_escalate_force_{false};
    std::array<ScriptOnewaveLane, kMaxThreads> script_onewave_;
    std::array<ExecOnewaveLane, kMaxThreads> exec_onewave_;
    std::unique_ptr<r7::ReorderLearn> reorder_learn_storage_;

    // Each executor writes only its own cache line; DEBUG aggregates cold reads.
    struct alignas(64) UnitHistoryCounter { std::atomic<uint64_t> value{0}; };
    UnitHistoryCounter unit_history_keys_[kMaxThreads];
    std::atomic<uint64_t> debug_script_stage_watch_{0};
    std::atomic<uint64_t> debug_script_stage_watch_tasks_{0};

    // Control-path diagnostics occupy the tail without shifting hot state.
#if TOMO_SPLIT_BUILD
    alignas(64) std::atomic<uint64_t> flip_session_clients_transferred_{0};
    std::atomic<uint64_t> flip_refused_s2_{0};
    std::atomic<uint64_t> flip_refused_close_{0};
    std::atomic<uint64_t> flip_late_output_{0};
    std::atomic<uint64_t> flip_output_transferred_{0};
    std::atomic<uint64_t> flip_skipped_class_[3]{};
    std::atomic<uint64_t> flip_refused_class_[3]{};
#else
    alignas(64) unsigned char flip_tail_storage_[88];
#endif

    // DEBUG-only blocking-registration delay, consumed once in microseconds. It
    // widens the interval between the empty probe and registry add to test whether
    // a cross-owner committer can lose a wake. Zero is the production default.
    std::atomic<uint32_t> debug_blocking_register_defer_{0};
    // Completion-notice retry vectors stay in the cold tail with one physical owner each.
    std::vector<Client*> notify_retries_[kMaxThreads];
    std::atomic<uint64_t> atomic_cut_window_refusals_{0};
    // Armed inbox extension; cold tail preserves every existing member offset.
    std::unique_ptr<r7::HeldOwner[]> held_owners_;
    // Last on purpose: appended so that no existing member of Server changes its offset.
    std::unique_ptr<ScriptTimeState> script_time_state_;
    // Boot-only, absent at zero. Append to preserve all existing member offsets.
    std::unique_ptr<std::atomic<uint32_t>[]> accept_inflight_;
    // No allocation at strict-order 0; no pre-existing Server offset changes.
    std::unique_ptr<StrictOrderCounters[]> strict_order_counters_;
    // Fused only, one cache line per physical worker, independent of shard ownership.
    std::unique_ptr<FusedDrainBudget[]> fused_drain_budgets_;
};

}  // namespace tomo
