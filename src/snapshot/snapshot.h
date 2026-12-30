// snapshot.h — process-wide epoch coordination, the one IO-side writer, and boot loading.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "format.h"
#include "../persist/recovery_stream.h"
#include "../persist/storage_io.h"
#include "../cmd/multidb.h"
#include "../core/signal.h"

namespace tomo {

struct SnapshotPace {
    uint32_t work = kSnapshotChunkBytes;
    uint32_t previous = 0;
    uint64_t elapsed = 0;
    void observe(uint32_t done, uint64_t ns, uint64_t slack_ns);
};

class Op;
class AofManager;
enum class PersistIoEngine : uint8_t;
class Ring;
class Server;
class Shard;
class FlatStore;
class ThreadCtx;

struct BootRecovery;

class SnapshotLoadPlan : public RecoveryStreams {
public:
    // The db0 dispatch unit needs cold metadata cleanup out of line to preserve
    // its ordinary-path register allocation. The normal unit retains inlining;
    // both choices are checked by the command-scope PRE/POST census.
#if defined(TOMO_SINGLE_DATABASE) && TOMO_SINGLE_DATABASE
    [[gnu::noinline]] ~SnapshotLoadPlan() = default;
#endif
    uint32_t routing_version = 1;
    DatabaseMap::Map database_map;
    uint32_t shard_count = 0;
    uint32_t hash_kind = 0;
    uint64_t epoch = 0;
    int64_t cut_ms = 0;
    uint64_t hash_seed = 0;
    uint64_t sip_k0 = 0;
    uint64_t sip_k1 = 0;
    std::vector<uint8_t> functions;
    bool flush = true;
    bool merge = false;
    bool metadata_loaded = false;  // a DEBUG loader publishes the map and libraries itself, once
};

// Whoever writes a file under a temporary name, <name>.tmp.<pid>.<n>, holds a lock on it until it is
// complete and has its own name. A file that nobody holds was being written when its process died. It
// is unfinished, so nobody was promised anything that is in it. Removes those of `name`, and with
// `parts` those of the files whose names begin with it and a dot.
void lock_unfinished_file(int fd);
void remove_unfinished_files(const std::string& directory, const std::string& name, bool parts);

std::unique_ptr<SnapshotLoadPlan> snapshot_read_plan(const char* path, uint32_t expected_shards,
                                                     std::string& error,
                                                     BootRecovery* boot = nullptr);
bool snapshot_load_owned(const SnapshotLoadPlan& plan, Server& server, ThreadCtx& owner,
                         std::string& error);
bool snapshot_load_shard(const SnapshotLoadPlan& plan, Server& server, Shard& shard,
                         std::string& error);
// Decode the owner's section into an unpublished private shard. Runs on that owner.
bool snapshot_decode_shard(const SnapshotLoadPlan& plan, Server& server, Shard& owner,
                           Shard& scratch, std::string& error);
struct ReloadOptions {
    bool save = true, flush = true, merge = false;
};
// Both answer the client when they return false. Options are checked before any traffic stops.
bool debug_reload_options(Op&, ReloadOptions&);
bool prepare_debug_reload(Server&, Op&, uint32_t owner_io, std::unique_ptr<SnapshotLoadPlan>&);

class SnapshotManager {
public:
    enum class Phase : uint8_t { Idle, Preparing, Freeze, Mark, Capture, Failed, Finalizing };
    enum class StartResult : uint8_t { Started, Busy, Failed };

    // One absolute operator budget follows the admitted stop through cancellation
    // and capture, including time already spent retrying signal admission.
    class ShutdownBudget {
    public:
        explicit ShutdownBudget(uint64_t deadline) : previous_(current_) { current_ = deadline; }
        ~ShutdownBudget() { current_ = previous_; }
        static uint64_t deadline(const Server& server);

    private:
        static inline thread_local uint64_t current_ = UINT64_MAX;
        const uint64_t previous_;
    };

    SnapshotManager() = default;
    ~SnapshotManager();
    SnapshotManager(const SnapshotManager&) = delete;
    SnapshotManager& operator=(const SnapshotManager&) = delete;

    // Declared before the AOF lifetime guard: AOF drains first, then the
    // snapshot writer reaps its own ring before the physical worker exits.
    class WorkerLifetime {
    public:
        WorkerLifetime(SnapshotManager& manager, ThreadCtx& writer)
            : manager_(manager), writer_(writer) {}
        ~WorkerLifetime() { manager_.worker_shutdown(writer_); }
        WorkerLifetime(const WorkerLifetime&) = delete;
        WorkerLifetime& operator=(const WorkerLifetime&) = delete;

    private:
        SnapshotManager& manager_;
        ThreadCtx& writer_;
    };

    void init(uint32_t nthreads, uint32_t nshards, uint32_t executor_count, const char* dir,
              const char* dbfilename, PersistIoEngine engine);

    StartResult start(Server& server, ThreadCtx& writer, Ring& writer_ring, bool blocking,
                      std::string& error, AofManager* rewrite = nullptr,
                      const char* target_dir = nullptr, const char* target_filename = nullptr,
                      bool shutdown = false);
    // Last FLUSHALL participant publishes on its own file, never on the writer's ring.
    bool publish_empty(Server& server);
    uint32_t writer_pass(ThreadCtx& writer, Ring& writer_ring, bool drain_all = false);
    void on_io_complete(ThreadCtx& writer, Ring& writer_ring, void* request, int result);
    // All workers joined, their rings/pools still alive; precedes atomic-record release.
    void cancel_after_join(Server& server);
    StartResult cancel_for_shutdown(Server& server, ThreadCtx& writer, Ring& ring,
                                    std::string& error);

    Phase phase() const { return phase_.load(std::memory_order_acquire); }
    uint64_t epoch() const { return epoch_.load(std::memory_order_acquire); }
    int64_t cut_ms() const { return cut_ms_.load(std::memory_order_acquire); }
    uint64_t cut_ticket() const { return cut_ticket_.load(std::memory_order_relaxed); }
    bool blocking() const { return blocking_.load(std::memory_order_relaxed); }
    uint32_t save_current_shard() const {
        return save_current_shard_.load(std::memory_order_acquire);
    }
    bool writer_is(uint32_t tid) const {
        return writer_tid_.load(std::memory_order_relaxed) == tid && phase() != Phase::Idle;
    }
    bool writer_runnable(uint32_t tid) const;
    // AOF normally runs first. On a shared tiny ring return one missed
    // opportunity to the image, only on the same issuer's ordinary loop.
    bool image_turn(uint32_t tid, Ring& ring) {
        if (!writer_is(tid) || writer_ring_.load(std::memory_order_acquire) != &ring) return false;
        if (io_inflight_) return true;
        if (!writer_->deferred) return false;
        writer_->deferred = false;
        return writer_runnable(tid);
    }
    bool in_progress() const { return phase() != Phase::Idle; }
    // For observers outside the issuer: receipts and owner milestones, never staging counters.
    // Any change is progress.
    uint64_t shutdown_progress(const Server& server) const;
    // Only the kernel can end this wait: the final file syncs, or a request it still holds.
    bool device_pending() const { return phase() == Phase::Finalizing || requests_pending(); }
    // One blocking write or sync by the writer, by FLUSHALL's last owner or by the log. It counts as
    // a kernel request, so another thread can tell a slow device from an owner that does not answer.
    // The log's own units run without an initialised manager: there it does nothing.
    class DeviceCall {
    public:
        explicit DeviceCall(SnapshotManager& manager) : manager_(manager) {
            if (manager_.writer_)
                manager_.writer_->submissions.fetch_add(1, std::memory_order_release);
        }
        ~DeviceCall() {
            if (manager_.writer_)
                manager_.writer_->completions.fetch_add(1, std::memory_order_release);
        }
        DeviceCall(const DeviceCall&) = delete;
        DeviceCall& operator=(const DeviceCall&) = delete;

    private:
        SnapshotManager& manager_;
    };
    uint64_t requests_pending() const {
        if (!writer_) return 0;
        // Receipts first. A request is submitted before it completes.
        const uint64_t done = writer_->completions.load(std::memory_order_acquire);
        return writer_->submissions.load(std::memory_order_acquire) - done;
    }
    int writer_tid() const { return static_cast<int>(writer_tid_.load(std::memory_order_relaxed)); }
    // With the log on, a worker that has left its loop is noted here before the final drain. Main
    // reads this record, never the log's channels: CONFIG SET appendonly rebuilds those in place.
    void note_worker_left(uint32_t tid) {
        if (writer_) writer_->left[tid].store(true, std::memory_order_release);
    }
    int running_worker() const {
        for (uint32_t tid = 0; writer_ && tid < nthreads_; ++tid)
            if (!writer_->left[tid].load(std::memory_order_acquire)) return static_cast<int>(tid);
        return -1;
    }
    std::atomic<int64_t> last_bgsave_duration_sec{-1};
    uint64_t save_started_ns_ = 0;  // Writer-owned; sampled only at snapshot lifecycle boundaries.
    int64_t last_save_time() const { return last_save_time_.load(std::memory_order_relaxed); }
    std::string failure_reason() {
        std::lock_guard<std::mutex> lock(error_mu_);
        return error_;
    }

    // Cut/atomic-barrier instrumentation. cuts_waited() is the FIRED proof for the group drain:
    // a drain that never blocks looks exactly like a missing one from the outside.
    uint64_t cuts_armed() const { return cuts_armed_.load(std::memory_order_relaxed); }
    uint64_t cuts_waited() const { return cuts_waited_.load(std::memory_order_relaxed); }
    uint64_t drained_groups() const { return drained_groups_.load(std::memory_order_relaxed); }

    void owner_ready(uint64_t epoch);
    // Between ready and frozen: no group is open any more, and the owner's tables show for every key
    // what the newest state reads (FlatStore::atomic_settled).
    bool groups_drained() const { return groups_drained_.load(std::memory_order_acquire); }
    void owner_settled(uint64_t epoch);
    void owner_frozen(uint64_t epoch);
    void owner_marked(uint64_t epoch);
    void owner_cancelled(uint64_t epoch, ThreadCtx& owner);
    // An owner is through with this save, or has given it up. The last one to say so wakes the writer.
    void owner_finished(uint64_t epoch, ThreadCtx& owner);
    void fail(uint64_t epoch, const char* reason);

    uint32_t produce(uint32_t producer, FlatStore& store, uint64_t slack_ns);
    bool post_chunk(uint32_t producer, std::unique_ptr<SnapshotChunk>& chunk, Ring& producer_ring,
                    LoopSignals& signals);
    storage::Room room_wait(uint32_t producer);
    // For the park of the writer: nobody rings when that manifest is on the device.
    bool publishing() const { return writer_ && writer_->publishing; }

    const std::string& dir() const { return dir_; }
    const std::string& dbfilename() const { return dbfilename_; }

private:
    friend struct CoreConcurrencyTest;  // serverless finalization/owner-hold witness
    struct ChunkChan : storage::Channel<SnapshotChunk, kSnapshotChunkBytes> {
        SnapshotPace pace;  // producer-private copy and scan allowance
    };
    bool write_header_normal();
    bool finish_file_normal(Ring& ring);
    bool validate_frame(const SnapshotChunk& chunk, uint8_t* header);
    bool submit_header_uring(Ring& ring);
    bool submit_footer_uring(Ring& ring);
    bool submit_sync(Ring& ring, int fd, uint8_t role);
    void note_submission() {
        io_inflight_++;
        writer_->submissions.fetch_add(1, std::memory_order_release);
    }
    bool finish_file_metadata(Ring* ring);
    bool complete_file_success();
    void finalization_failed();
    void owner_left(std::atomic<uint32_t>& count, uint64_t epoch, ThreadCtx& owner);
    bool all_owners_left() const;
    bool footer_due() const;
    uint32_t pump_io_completions(ThreadCtx& writer, Ring& ring);
    bool drain_atomic_groups(Server& server, ThreadCtx& writer, uint64_t deadline_ns = 0);
    void worker_shutdown(ThreadCtx& writer);
    void abort_file();
    void discard_chunks();
    void set_error(const char* text);

    // The channel and writer windows share the cold capture lifetime.
    struct WriterState {
        explicit WriterState(uint32_t count)
            : channels(std::make_unique<ChunkChan[]>(count)),
              left(std::make_unique<std::atomic<bool>[]>(count)) {}
        std::unique_ptr<ChunkChan[]> channels;
        std::unique_ptr<std::atomic<bool>[]> left;  // by worker: its loop has ended
        storage::Window window;
        storage::Limits limits{};
        uint32_t cursor = 0;
        bool deferred = false;
        std::atomic_flag starting{};
        std::atomic<uint64_t> completed_bytes{0}, completed_frames{0};
        std::atomic<uint64_t> submissions{0}, completions{0};  // one each per kernel request
        std::atomic<uint64_t> retry_ns{0};
        // File generations are assigned at the cut. An older request can still
        // own kernel buffers after FLUSHALL has published its replacement.
        std::mutex publication;
        uint64_t image_epoch = 0, empty_epoch = 0;
        bool scheduled = false;
        bool publishing = false;  // the log files the manifest that names this base: ask again
        Phase failed_phase = Phase::Idle;
    };
    std::unique_ptr<WriterState> writer_;
    bool advance(Phase from, Phase to);
    void report_failure(const char* fallback);
    uint64_t file_epoch() const { return rewrite_ ? epoch() : writer_->image_epoch; }

    NotifyMask chunk_notify_;
    uint32_t nthreads_ = 0;
    uint32_t nshards_ = 0;
    uint32_t executor_count_ = 0;

    std::atomic<Phase> phase_{Phase::Idle};
    std::atomic<uint64_t> epoch_{0};
    std::atomic<int64_t> cut_ms_{0};
    std::atomic<uint64_t> cut_ticket_{0};
    std::atomic<uint32_t> ready_owners_{0};
    std::atomic<uint32_t> frozen_owners_{0};
    std::atomic<uint32_t> settled_owners_{0};
    std::atomic<bool> groups_drained_{false};
    std::atomic<uint32_t> marked_owners_{0};
    std::atomic<uint32_t> cancelled_owners_{0};
    std::atomic<uint32_t> finished_owners_{0};
    std::atomic<uint32_t> writer_tid_{UINT32_MAX};
    std::atomic<bool> blocking_{false};
    std::atomic<uint32_t> save_current_shard_{0};
    std::atomic<int64_t> last_save_time_{0};
    std::atomic<bool> writer_failed_{false};
    std::atomic<uint64_t> cuts_armed_{0};
    std::atomic<uint64_t> cuts_waited_{0};
    std::atomic<uint64_t> drained_groups_{0};
    std::atomic<Ring*> writer_ring_{nullptr};
#if TOMO_SINGLE_DATABASE
    inline static const DatabaseMap::Map database_map_;
    inline static constexpr bool database_map_extended_ = false;
#else
    DatabaseMap::Map database_map_;
    bool database_map_extended_ = false;
#endif
    Server* server_ = nullptr;  // snapshot command lifetime; process-wide Server is stable

    std::string dir_;
    std::string dbfilename_;
    std::string active_dir_;
    std::string final_path_;
    std::string temp_path_;
    std::string error_;
    // Empty when no function libraries exist. Present extensions start with the
    // unchanged 256-byte database map, followed by Redis FUNCTION2 source records.
    std::vector<uint8_t> function_metadata_;
    std::mutex error_mu_;
    int fd_ = -1;  // designated writer thread only
    uint64_t frame_count_ = 0;
    uint32_t ended_shards_ = 0;
    std::vector<uint32_t> next_sequence_;  // designated writer thread only
    std::vector<uint8_t> saw_begin_;
    std::vector<uint8_t> saw_end_;
    AofManager* rewrite_ = nullptr;
    uint64_t save_change_cut_ = 0;
    PersistIoEngine engine_;
    uint64_t file_offset_ = 0;
    uint32_t io_inflight_ = 0;
    bool header_complete_ = false;
    bool footer_submitted_ = false;
    int directory_fd_ = -1;
};

// Main's supervision of a stop, ticked while it waits for the workers (DatabaseMap::join_workers).
// A silent interval of unfinished persistence is reported once, with whoever is awaited. A running
// command holds up a stop and is never ended by it. The device finishes kernel IO, not a clock, so
// that wait has no bound of its own. The operator can end it, with shutdown-timeout or a second
// SIGINT. Both exit with an error, and neither runs code that would release a buffer or file the
// kernel may still be writing.
class StopSupervisor {
public:
    explicit StopSupervisor(Server& server) : server_(server) {}
    // True while only the device is awaited, or if persistence has moved since the last tick.
    bool waiting(uint64_t now);

private:
    Server& server_;
    std::array<uint64_t, 6> mark_{};
    uint64_t since_ = 0, deadline_ = 0;
    bool started_ = false, reported_ = false;
};

struct SnapshotIoContext {
    ThreadCtx* thread = nullptr;
    Ring* ring = nullptr;
};
void snapshot_bind_io(ThreadCtx* thread, Ring* ring);
SnapshotIoContext snapshot_io_context();
// Process-wide persistence telemetry, touched only on initialization/finalization/INFO.
uint64_t snapshot_completed_saves();
bool snapshot_last_bgsave_ok();

}  // namespace tomo
