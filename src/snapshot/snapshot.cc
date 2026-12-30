#include "../persist/routing_compat.h"
#include "../core/cfgfix.h"
#include "snapshot.h"
#include "../persist/syncer.h"
#include "../persist/boot_recovery.h"

#include <string_view>
#include <charconv>
#include <sys/file.h>
#include <dirent.h>
#include <csignal>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>

#include "../core/server.h"
#include "../core/hw_facts.h"
#include "../core/thread.h"
#include "../net/uring.h"
#include "../persist/aof.h"
#include "../store/flatstore.h"
#include "../cmd/scripting.h"
#include "../cmd/command.h"
#include "../net/resp.h"

// The server provides one boot snapshot common to all four engines.
// Standalone core units link without main and use sysconf directly.
namespace tomokv_hw {
const Facts& facts() __attribute__((weak));
}

namespace tomo {
namespace {

constexpr uint8_t kFileMagic[8] = {'T', 'O', 'M', 'O', 'S', 'N', 'P', '\0'};
constexpr uint32_t kFileHeaderBytes = 80;
static_assert(DatabaseMap::kPayloadBytes == 256,
              "snapshot version 1 stores mapping bytes only, excluding Map::epoch");
constexpr uint32_t kFrameHeaderBytes = 32;
constexpr uint32_t kFooterBytes = 32;
constexpr uint32_t kFrameTag = 0x4d415246;   // "FRAM"
constexpr uint32_t kFooterTag = 0x454e4f44;  // "DONE"
constexpr uint32_t kRecordTag = 0x44434552;  // "RECD"
constexpr uint32_t kRecordHeaderBytes = 32;

enum SnapshotIoRole : uint8_t {
    SnapshotIoHeader = 1,
    SnapshotIoFrame = 2,
    SnapshotIoFooter = 3,
    SnapshotIoFileSync = 4,
    SnapshotIoDirectorySync = 5,
};

struct SnapshotIoRequest {
    SnapshotIoRole role = SnapshotIoFrame;
    uint64_t epoch = 0;
    int fd = -1;
    uint64_t offset = 0;
    size_t remaining = 0;
    std::array<uint8_t, kFileHeaderBytes + DatabaseMap::kPayloadBytes> header{};
    struct Frame {
        std::unique_ptr<SnapshotChunk> chunk;
        std::array<uint8_t, kFrameHeaderBytes> header{};
    };
    std::vector<Frame> frames;
    std::vector<iovec> batch;
    storage::Ticket ticket;
    iovec vectors[2]{};
    uint32_t vector_count = 0, first = 0;
    iovec* data() { return batch.empty() ? vectors : batch.data(); }

    void assemble() {
        batch.reserve(frames.size() * storage::vectors_per_frame);
        for (auto& f : frames) {
            batch.push_back({f.header.data(), f.header.size()});
            batch.push_back({f.chunk->bytes.data(), f.chunk->bytes.size()});
            remaining += f.header.size() + f.chunk->bytes.size();
        }
        vector_count = batch.size();
    }
};

thread_local SnapshotIoContext tls_io_context;

bool write_all(int fd, const uint8_t* p, size_t n) {
    while (n) {
        const ssize_t written = ::write(fd, p, n);
        if (written < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (written == 0) return false;
        p += written;
        n -= static_cast<size_t>(written);
    }
    return true;
}

// The whole batch, at the end of the file. The bytes written, or -errno.
int write_snapshot_batch(void* opaque) {
    auto& batch = *static_cast<SnapshotIoRequest*>(opaque);
    int written = 0;
    while (batch.vector_count) {
        const auto n = ::writev(batch.fd, batch.data() + batch.first, batch.vector_count);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? -errno : -EIO;
        storage::consume(batch.data(), batch.first, batch.vector_count, n);
        written += static_cast<int>(n);
    }
    return written;
}

bool queue_snapshot_write(Ring& ring, SnapshotIoRequest& request) {
    io_uring_sqe* sqe = ring.sqe();
    if (!sqe || request.vector_count == 0) return false;
    io_uring_prep_writev(sqe, request.fd, request.data() + request.first,
                         static_cast<unsigned>(request.vector_count), request.offset);
    sqe->user_data = ur_tag(UrKind::SnapshotIo, &request);
    ring.note_owned_completion();
    return true;
}

const char* hook_error(SnapshotHookStatus status) {
    switch (status) {
        case SnapshotHookStatus::Unsupported:
            return "snapshot contains an unsupported value type";
        case SnapshotHookStatus::Corrupt:
            return "corrupt snapshot type payload";
        case SnapshotHookStatus::Oom:
            return "out of memory loading snapshot";
        case SnapshotHookStatus::Ok:
            break;
    }
    return "snapshot type hook failed";
}

}  // namespace

namespace {
// The value of the line that starts with `name` in a kernel table of "name value" lines
// (/proc/meminfo, a group's memory.stat). False: no such file or line.
bool kernel_value(const char* path, std::string_view name, uint64_t& value) {
    FILE* file = std::fopen(path, "re");
    if (!file) return false;
    char* text = nullptr;
    size_t room = 0;
    bool found = false;
    for (ssize_t n; !found && (n = ::getline(&text, &room, file)) > 0;) {
        std::string_view line(text, static_cast<size_t>(n));
        if (!line.starts_with(name)) continue;
        line.remove_prefix(name.size());
        line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
        const size_t digits = std::min(line.find_first_not_of("0123456789"), line.size());
        found = tomokv_hw::number(line.substr(0, digits), value);
        break;
    }
    std::free(text);
    std::fclose(file);
    return found;
}

// Memory this process could still take without pushing anything out but file cache: the kernel's
// own estimate. MemFree alone is close to nothing on a host that has run for a day, because the
// page cache (this server's own log and dumps first of all) fills what nobody asks for.
uint64_t available_memory(uint64_t page) {
    uint64_t kilobytes;
    if (kernel_value("/proc/meminfo", "MemAvailable:", kilobytes))
        return rounds::multiply<uint64_t>(kilobytes, 1024);
    const long pages = ::sysconf(_SC_AVPHYS_PAGES);
    return pages > 0 ? rounds::multiply<uint64_t>(pages, page) : 0;
}

// What a group still lets the process take. UINT64_MAX: it sets no limit. The limit is read here too
// and not kept from the boot, since it can be changed while the server runs. The usage counts the file
// cache that the group would give back before it refuses an allocation, so the inactive part of that
// cache is added back.
uint64_t group_room(const tomokv_hw::Group& group) {
    uint64_t limit, used, cache = 0;
    if (!tomokv_hw::number(tomokv_hw::line(group.path + "/memory.max"), limit) &&
        !tomokv_hw::number(tomokv_hw::line(group.path + "/memory.limit_in_bytes"), limit))
        return UINT64_MAX;
    if (!tomokv_hw::number(tomokv_hw::line(group.path + "/memory.current"), used) &&
        !tomokv_hw::number(tomokv_hw::line(group.path + "/memory.usage_in_bytes"), used))
        return 0;
    const std::string stat = group.path + "/memory.stat";
    if (!kernel_value(stat.c_str(), "inactive_file ", cache))
        (void)kernel_value(stat.c_str(), "total_inactive_file ", cache);
    used -= std::min(used, cache);
    return used < limit ? limit - used : 0;
}
}  // namespace

// Read at every call: when a stream starts, and while the log runs each time its producers find
// the staging budget used up (AofManager::staging_full). The boot facts object is server-only, so
// the serverless writer and the live enable use the same readers without it.
static uint64_t pretended_room = 0;
void storage::pretend_room(uint64_t bytes) { pretended_room = bytes; }

storage::Capacity storage::capacity(uint64_t staged) {
    const auto* facts = tomokv_hw::facts ? &tomokv_hw::facts() : nullptr;
    const auto page = facts ? facts->page_bytes : uint64_t(::sysconf(_SC_PAGESIZE));
    const auto vectors = facts ? long(facts->iov_max) : ::sysconf(_SC_IOV_MAX);
    uint64_t room = available_memory(page);
    if (facts)
        for (const auto& group : facts->groups) room = std::min(room, group_room(group));
    room = pretended_room ? pretended_room : rounds::add(room, staged);
    const auto max_rw = facts                       ? facts->max_rw_bytes
                        : std::has_single_bit(page) ? INT_MAX & ~(page - 1)
                                                    : 0;
    return Capacity{room,
                    uint32_t(vectors > 0 ? std::min<long>(vectors, INT_MAX) : vectors_per_frame),
                    uint32_t(max_rw)};
}

// Both issuers can be the same fused worker. Split its measured ordinary
// quantum. The first indivisible frame always runs, even at zero slack.
uint64_t storage::deadline(Server* server, uint32_t tid) {
    if (!server || tid >= server->placement().total_threads()) return UINT64_MAX;
    const auto& cost = server->fused_drain_budget(tid).sweep->cost;
    return rounds::add(now_ns(), cost.threshold() / streams);
}

// The word of a producer has been claimed: it sleeps, or is about to look. The writer's own thread
// comes to its owner pass before it can sleep, since taking frames was work.
void storage::wake_producer(Server* server, uint32_t producer, uint32_t writer, Ring& ring) {
    if (server && producer < server->nthreads())
        server->thread(producer).knock(server->thread(writer), ring);
}

namespace {
// A save that begins, SAVE and a shutdown wait inside a command, and so keep a worker from its passes. What they
// wait for can need this worker: the parts of commands in its shards, the read points of its connections, the
// rest of a FLUSH that it admitted, the message of a save, the records of the log. So whoever waits here takes
// part in all of that, whatever he waits for. The read points are found by a look at every connection. That can
// be many, so the looks get a sixteenth of the time, and the data gets the rest. The clock is the thread's own:
// a look that the kernel interrupted for 3 ms has not cost 3 ms, and the next one is not 45 ms away.
void take_part(Server& server, ThreadCtx& writer, Ring* ring) {
    static thread_local uint64_t next_look = 0;
    if (const uint64_t began = thread_cpu_ns(); began >= next_look) {
        xshard_flush_snapshot_progress(server, writer);
        const uint64_t ended = thread_cpu_ns();
        next_look = ended + 15 * (ended - began);
    }
    writer.progress_fused_executor();
    if (ring) server.aof().drain_for_producer(writer.id(), *ring);
}

// The save goes by phases, and every owner takes its part of one in a pass of its own.
void tell_owners(Server& server, ThreadCtx& writer, Ring& ring) {
    for (uint32_t tid : server.placement().ex_threads()) server.thread(tid).knock(writer, ring);
    ring.submit_and_reap();
}
}  // namespace

const SnapshotTypeHooks& snapshot_type_hooks(Type type) {
    static const SnapshotTypeHooks hooks[] = {
        string_snapshot_hooks(), hash_snapshot_hooks(), list_snapshot_hooks(),
        set_snapshot_hooks(),    zset_snapshot_hooks(), stream_snapshot_hooks(),
    };
    const uint32_t index = static_cast<uint32_t>(type);
    return hooks[index < 6 ? index : 0];
}

void snapshot_bind_io(ThreadCtx* thread, Ring* ring) { tls_io_context = {thread, ring}; }
SnapshotIoContext snapshot_io_context() { return tls_io_context; }

// The snapshot coordinator is process-wide. Keep its cold telemetry out of Server's
// constructor and layouts so adding INFO fields cannot perturb ordinary execution.
static std::atomic<uint64_t> completed_saves{0};
static std::atomic<bool> last_bgsave_ok{true};
[[gnu::noinline, gnu::cold]] static void record_bgsave_failure(AofManager* rewrite) {
    if (!rewrite) last_bgsave_ok.store(false, std::memory_order_relaxed);
}
bool snapshot_last_bgsave_ok() { return last_bgsave_ok.load(std::memory_order_relaxed); }
uint64_t snapshot_completed_saves() { return completed_saves.load(std::memory_order_relaxed); }

SnapshotManager::~SnapshotManager() {
    // Server (the only owner) is mid-destruction here: members declared after snapshot_ -- the
    // atomic snapshot barrier among them -- are already gone, so the barrier reset abort_file()
    // performs for a live server must not run (a store into an ended lifetime). abort_file()
    // tolerates a null server.
    server_ = nullptr;
    abort_file();
    if (writer_) {
        for (uint32_t p = 0; p < nthreads_; p++) {
            SnapshotChunk* chunk = nullptr;
            while (writer_->channels[p].recv(chunk)) {
                delete chunk;
                writer_->channels[p].retire();
            }
        }
    }
}

void SnapshotManager::worker_shutdown(ThreadCtx& writer) {
    if (!writer_is(writer.id())) return;
    fail(epoch(), "snapshot cancelled by shutdown");
    // SINGLE_ISSUER/DEFER_TASKRUN require the physical writer to reap its
    // submitted IO. Main cannot finish these requests on a joined worker's ring.
    Ring* ring = writer_ring_.load(std::memory_order_acquire);
    while (io_inflight_) {
        if (!ring) std::abort();
        ring->submit_and_reap();
        pump_io_completions(writer, *ring);
        std::this_thread::yield();
    }
    // The base has its name, and the manifest that names it is on its way. Neither may go now.
    while (publishing()) {
        if (!complete_file_success()) finalization_failed();
        if (publishing()) std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    // Peers can still be leaving their final owner pass. Keep their stores and
    // channel chunks alive until cancel_after_join has the global join edge.
}

void SnapshotManager::cancel_after_join(Server& server) {
    // A no-save stop can leave captures pinned while atomic entries still name
    // IO-owned arenas. Collapse must not run until those captures are gone.
    // With workers joined, main owns both the manager and every shard here.
    if (in_progress()) {
        fail(epoch(), "snapshot cancelled by shutdown");
        // The writer's physical lifetime guard already reaped every request.
        if (io_inflight_) std::abort();
        discard_chunks();
        // Also ends an AOF rewrite through rewrite_abort, after the ordinary
        // AOF worker/writer shutdown rendezvous has drained acknowledged writes.
        abort_file();
        phase_.store(Phase::Idle, std::memory_order_release);
    }
    for (uint32_t sid = 0; sid < server.nshards(); ++sid)
        server.shard(static_cast<int32_t>(sid)).store().snapshot_cancel();
    server.set_snapshot_atomic_barrier(false);
    server.set_shutdown_snapshot_active(false);
}

namespace {
// A wait for the owners without an operator deadline. Ten seconds without progress end it when
// nothing is at the device. An owner is not answering then, and a script that has written and never
// ends must not hold SHUTDOWN and its lock forever. With work at the device it is a
// storage pause, which is reported once and waited for.
struct ShutdownStall {
    uint64_t mark = 0, since = 0;
    bool armed = false, reported = false;
    bool stuck(uint64_t progress, uint64_t now) {
        if (!armed || progress != mark) {
            mark = progress;
            since = now;
            armed = true;
            reported = false;
            return false;
        }
        return now - since >= Server::kShutdownSaveWaitNs;
    }
    template <class Progress>
    bool expired(const Progress& progress, uint64_t now, const SnapshotManager& capture) {
        if (!stuck(progress(), now)) return false;
        // The device can have answered just now. That is progress, and it is counted before it is said here.
        if (!capture.device_pending()) return progress() == mark;
        if (!reported) {
            reported = true;
            std::fprintf(stderr,
                         "snapshot: no progress for %llu ms, still waiting for the device: "
                         "phase=%u requests=%llu\n",
                         (unsigned long long)((now - since) / 1000000), unsigned(capture.phase()),
                         (unsigned long long)capture.requests_pending());
        }
        return false;
    }
};
}  // namespace

uint64_t SnapshotManager::shutdown_progress(const Server& server) const {
    if (!writer_) return 0;
    // The issuer publishes positive byte counts even for short writes and a
    // distinct receipt for every CQE, including retirement after cancellation.
    return static_cast<uint64_t>(phase()) * 0x9e3779b97f4a7c15ull +
           ready_owners_.load(std::memory_order_acquire) +
           settled_owners_.load(std::memory_order_acquire) +
           frozen_owners_.load(std::memory_order_acquire) +
           marked_owners_.load(std::memory_order_acquire) +
           cancelled_owners_.load(std::memory_order_acquire) +
           finished_owners_.load(std::memory_order_acquire) +
           writer_->completed_bytes.load(std::memory_order_acquire) +
           writer_->completed_frames.load(std::memory_order_acquire) +
           writer_->completions.load(std::memory_order_acquire) +
           (uint64_t{server.shutdown_snapshot_holds()} << 48) +
           (server.atomic_apply_inflight() << 32);
}

uint64_t SnapshotManager::ShutdownBudget::deadline(const Server& server) {
    return current_ == UINT64_MAX ? server.shutdown_save_deadline(now_ns()) : current_;
}

bool StopSupervisor::waiting(uint64_t now) {
    const SnapshotManager& capture = server_.snapshot();
    const AofManager& log = server_.aof();
    // The log stays open for a worker that may still run a command. Later only its device is left.
    const int worker = log.recording() ? capture.running_worker() : -1;
    const bool device = capture.device_pending() || (log.recording() && worker < 0);
    const std::array<uint64_t, 6> mark{capture.shutdown_progress(server_),
                                       log.records_written(),
                                       log.fsyncs(),
                                       log.posted_sequence(),
                                       log.pending_chunks(),
                                       static_cast<uint64_t>(worker)};
    const bool moved = !started_ || mark != mark_;
    if (moved) {
        if (!started_) deadline_ = server_.stop_deadline();
        started_ = true;
        reported_ = false;
        mark_ = mark;
        since_ = now;
    }
    if ((!device && worker < 0 && !capture.in_progress()) ||
        now - since_ < Server::kShutdownSaveWaitNs)
        return moved || device;
    if (!reported_) {
        reported_ = true;
        std::fprintf(stderr,
                     "shutdown: no progress for %llu ms, still waiting for %s: snapshot phase=%u "
                     "writer=t%d requests=%llu, log open=%d queued=%llu running=t%d\n",
                     (unsigned long long)((now - since_) / 1000000),
                     device        ? "the device"
                     : worker >= 0 ? "a worker"
                                   : "the capture",
                     unsigned(capture.phase()), capture.writer_tid(),
                     (unsigned long long)capture.requests_pending(), int(log.recording()),
                     (unsigned long long)log.pending_chunks(), worker);
    }
    // A drain that still moves outlives the operator's deadline. A silent device does not.
    if (device && deadline_ && now >= deadline_) {
        std::fprintf(stderr,
                     "shutdown: shutdown-timeout has passed with the device silent; "
                     "exiting with unfinished persistence\n");
        std::fflush(stderr);
        ::_exit(EXIT_FAILURE);
    }
    return device;
}

SnapshotManager::StartResult SnapshotManager::cancel_for_shutdown(Server& server, ThreadCtx& writer,
                                                                  Ring& ring, std::string& error) {
    if (!in_progress()) return StartResult::Started;
    // Without a running IO owner there is nobody who can retire this capture.
    if (!writer.ring()) {
        error = "snapshot IO owner is unavailable";
        return StartResult::Busy;
    }
    uint64_t cancelling;
    {
        std::lock_guard lock(error_mu_);
        if (!in_progress()) return StartResult::Started;
        cancelling = epoch();
    }
    fail(cancelling, "snapshot cancelled for final shutdown save");
    const uint64_t deadline = ShutdownBudget::deadline(server);
    ShutdownStall stall;
    while ((in_progress() && epoch() == cancelling) || server.shutdown_snapshot_holds()) {
        if (deadline && now_ns() >= deadline) {
            error = "snapshot cancellation timed out";
            return StartResult::Failed;
        }
        if (!deadline &&
            stall.expired([&] { return shutdown_progress(server); }, now_ns(), *this)) {
            error = "snapshot cancellation made no progress for 10 s";
            return StartResult::Failed;
        }
        take_part(server, writer, &ring);
        if (writer_is(writer.id())) {
            writer_pass(writer, ring, true);
            pump_io_completions(writer, ring);
        }
        ring.submit_and_reap();
        std::this_thread::yield();
    }
    return StartResult::Started;
}

// What a save may stage and submit, from the memory the machine has at this moment.
static storage::Limits image_limits(uint32_t workers, uint32_t shards, uint64_t staged) {
    return storage::Limits::derive(
        storage::capacity(staged), workers, shards, kSnapshotChunkBytes + sizeof(SnapshotChunk),
        sizeof(SnapshotIoRequest), sizeof(SnapshotIoRequest::Frame) + 2 * sizeof(iovec));
}

void SnapshotManager::init(uint32_t nthreads, uint32_t nshards, uint32_t executor_count,
                           const char* dir, const char* dbfilename, PersistIoEngine engine) {
    // Redis defines LASTSAVE before the first successful save as the server start time.
    last_save_time_.store(now_realtime_ms() / 1000, std::memory_order_relaxed);
    completed_saves.store(0, std::memory_order_relaxed);
    last_bgsave_ok.store(true, std::memory_order_relaxed);
    nthreads_ = nthreads;
    nshards_ = nshards;
    executor_count_ = executor_count;
    dir_ = (dir && *dir) ? dir : ".";
    dbfilename_ = (dbfilename && *dbfilename) ? dbfilename : "dump.tomo";
    engine_ = engine;
    final_path_ = dir_ + "/" + dbfilename_;
    writer_ = std::make_unique<WriterState>(nthreads_);
    writer_->limits = image_limits(nthreads_, nshards_, 0);
    if (!image_account)
        image_account = std::make_shared<storage::Account>(writer_->limits.payload_limit);
    next_sequence_.assign(nshards_, 0);
    saw_begin_.assign(nshards_, 0);
    saw_end_.assign(nshards_, 0);
}

void SnapshotManager::set_error(const char* text) {
    std::lock_guard<std::mutex> lock(error_mu_);
    error_ = text ? text : "snapshot failed";
}

void SnapshotManager::report_failure(const char* fallback) {
    if (!writer_->scheduled) return;
    writer_->scheduled = false;
    // Redis 7.4.10 server.h CONFIG_BGSAVE_RETRY_DELAY. Use a monotonic clock
    // for retries so wall-clock changes cannot turn a failed cron into a loop.
    constexpr auto delay = std::chrono::seconds(5);
    const auto now = now_ns();
    const uint64_t floor = std::chrono::duration_cast<std::chrono::nanoseconds>(delay).count();
    writer_->retry_ns.store(now + std::max(floor, now - save_started_ns_),
                            std::memory_order_release);
    std::lock_guard lock(error_mu_);
    const Phase where = writer_->failed_phase == Phase::Idle ? phase() : writer_->failed_phase;
    std::fprintf(stderr, "Background save failed epoch=%llu phase=%u path=%s error=%s\n",
                 (unsigned long long)epoch(), unsigned(where), final_path_.c_str(),
                 error_.empty() ? fallback : error_.c_str());
}

SnapshotManager::StartResult SnapshotManager::start(Server& server, ThreadCtx& writer,
                                                    Ring& writer_ring, bool is_blocking,
                                                    std::string& error, AofManager* rewrite,
                                                    const char* target_dir,
                                                    const char* target_filename, bool shutdown) {
    // An owner may still be sealing a record into its bounded AOF channel.
    // Every wait below must service that channel before asking it to acknowledge
    // the snapshot. Reuse the writer-only drain; it cannot start another rewrite.
    // SAVE can run while Redis's AOF child is active. The native format shares
    // one snapshot coordinator, so finish that capture before taking SAVE's cut.
    // The caller may own its IO ring or a fused shard and must advance both.
    const bool finish_rewrite =
        is_blocking && !shutdown && !rewrite && server.aof().rewrite_in_progress();
    while (finish_rewrite && (server.aof().rewrite_in_progress() || in_progress())) {
        take_part(server, writer, &writer_ring);
        if (writer_is(writer.id())) {
            writer_pass(writer, writer_ring, true);
            pump_io_completions(writer, writer_ring);
        }
        writer_ring.submit_and_reap();
        if (server.shutting_down()) {
            error = "save cancelled by shutdown";
            return StartResult::Failed;
        }
        std::this_thread::yield();
    }
    // Connection-local BGSAVE has the issuing client installed around its
    // handler in both engines. Scheduled saves have no client. Never delay
    // an explicit command, a shutdown cut or an AOF generation.
    const bool scheduled =
        !is_blocking && !rewrite && !command_local_client() && server.save_cron_writer(writer.id());
    if (scheduled && now_ns() < writer_->retry_ns.load(std::memory_order_acquire)) {
        error = "background save retry pending";
        return StartResult::Busy;
    }
    // A blocking start still owns its return value after the last writer pass
    // publishes Idle. No subsequent attempt can reset its failure or error text.
    if (writer_->starting.test_and_set(std::memory_order_acquire)) {
        error = "Background save already in progress";
        return StartResult::Busy;
    }
    struct ReleaseStart {
        std::atomic_flag& flag;
        ~ReleaseStart() { flag.clear(std::memory_order_release); }
    } release_start{writer_->starting};
    uint64_t next_epoch;
    {
        // Pair this admission edge with Server's LB publication. Without the short mutex,
        // two IO owners could both observe the other's atomic state as idle and publish Preparing
        // and Planning concurrently.
        std::unique_lock<std::mutex> transition_lock(server.shape_transition_mutex(),
                                                     std::defer_lock);
        if (shutdown) {
            if (!transition_lock.try_lock()) {
                error = "placement transition admission is busy";
                return StartResult::Busy;
            }
        } else
            transition_lock.lock();
        server.lb_withdraw_for_capture();
        if ((server.placement_transition_active() && !server.reload_boundary(writer.id())) ||
            cfgfix_control_busy(server)) {
            error = "placement transition is in progress";
            return StartResult::Busy;
        }
        // fail() validates the epoch under the same lock. No old cancellation
        // can cross Idle and cancel a replacement in the same phase.
        std::lock_guard epoch_lock(error_mu_);
        Phase expected = Phase::Idle;
        if (!phase_.compare_exchange_strong(expected, Phase::Preparing,
                                            std::memory_order_acq_rel)) {
            error = "Background save already in progress";
            return StartResult::Busy;
        }
        // Check AFTER acquiring Idle: otherwise a concurrent epoch can add a held owner and
        // fail between an earlier counter load and this CAS. All old capture acknowledgements
        // precede Idle, so acquiring it makes every outstanding shutdown hold visible here.
        if (server.shutdown_snapshot_holds()) {
            error = "previous shutdown snapshot is still draining";
            phase_.store(Phase::Idle, std::memory_order_release);
            return StartResult::Busy;
        }
        // Every save asks the machine again: the answer of boot, or of the last save, is about
        // another hour. Nobody else reads the limits now, the phase was Idle.
        writer_->limits = image_limits(nthreads_, nshards_, image_account->used.load());
        image_account->limit.store(writer_->limits.payload_limit, std::memory_order_relaxed);
        error_.clear();
        writer_->scheduled = scheduled;
        writer_->failed_phase = Phase::Idle;
        writer_failed_.store(false, std::memory_order_relaxed);
        next_epoch = epoch_.fetch_add(1, std::memory_order_release) + 1;
        server.set_shutdown_snapshot_active(shutdown);
#if !TOMO_SINGLE_DATABASE
        database_map_ = server.databases().capture();
        database_map_extended_ = false;
        for (unsigned i = 0; i < database_map_.size(); ++i)
            database_map_extended_ |= database_map_[i] != i;
#endif
    }
    // Count the actual owner set before broadcasting the barrier.
    executor_count_ = static_cast<uint32_t>(server.placement().ex_threads().size());
    save_started_ns_ = now_ns();
    const uint64_t shutdown_deadline = shutdown ? ShutdownBudget::deadline(server) : 0;
    if (shutdown && !shutdown_deadline)
        server.shutdown_unlimited_saves.fetch_add(1, std::memory_order_relaxed);
    ShutdownStall stall;
    auto shutdown_expired = [&] {
        // NOSAVE (including a signal with save disabled) stops the producers.
        // Waiting for their ready/frozen/finished acknowledgements after that
        // stop deadlocks SAVE and, with AOF enabled, every worker's teardown.
        // Mark the epoch failed before returning; no later completion may rename
        // a partial file. Retain chunks/owner state until post-join destruction.
        if (server.shutting_down().load(std::memory_order_relaxed)) {
            error = "snapshot cancelled by shutdown";
            fail(next_epoch, error.c_str());
            // Own requests may still name file/chunk buffers. Reap them without
            // waiting for stopped producers; Failed completions never resubmit.
            while (io_inflight_) {
                writer_ring.submit_and_reap();
                pump_io_completions(writer, writer_ring);
                server.aof().drain_for_producer(writer.id(), writer_ring);
                std::this_thread::yield();
            }
            abort_file();
            return true;
        }
        if (shutdown_deadline) {
            if (now_ns() < shutdown_deadline) return false;
            error = "shutdown snapshot coordination timed out; server remains running";
        } else {
            if (!shutdown ||
                !stall.expired([&] { return shutdown_progress(server); }, now_ns(), *this))
                return false;
            error = "shutdown snapshot made no progress for 10 s; server remains running";
        }
        fail(next_epoch, error.c_str());
        // Do not wait for cancellation on the saving IO owner's stack. Returning lets its
        // normal loop advance the very CQEs/atomic continuations that may be blocking us.
        // writer_pass retains the epoch/barrier until every owner has acknowledged cancellation.
        return true;
    };
    ready_owners_.store(0, std::memory_order_relaxed);
    groups_drained_.store(false, std::memory_order_relaxed);
    settled_owners_.store(0, std::memory_order_relaxed);
    frozen_owners_.store(0, std::memory_order_relaxed);
    marked_owners_.store(0, std::memory_order_relaxed);
    cancelled_owners_.store(0, std::memory_order_relaxed);
    finished_owners_.store(0, std::memory_order_relaxed);
    blocking_.store(is_blocking, std::memory_order_relaxed);
    save_current_shard_.store(0, std::memory_order_relaxed);
    writer_tid_.store(writer.id(), std::memory_order_relaxed);
    // Every entry (SAVE/BGSAVE, cron, rewrite, shutdown) binds the actual IO writer here.
    // SnapshotStart CQEs go to executors and cannot be the writer's only arming mechanism.
    // Keep the latch through failure/cancellation until the writer observes Idle.
    writer.set_snapshot_writer_bound(true);
    writer_ring_.store(&writer_ring, std::memory_order_release);
    server_ = &server;
    rewrite_ = rewrite;
    save_change_cut_ = rewrite ? 0 : server.save_change_total();
    writer_->window.restart();
    writer_->deferred = false;
    writer_->cursor = 0;
    frame_count_ = 0;
    ended_shards_ = 0;
    file_offset_ = 0;
    io_inflight_ = 0;
    header_complete_ = false;
    footer_submitted_ = false;
    directory_fd_ = -1;
    std::fill(next_sequence_.begin(), next_sequence_.end(), 0);
    std::fill(saw_begin_.begin(), saw_begin_.end(), 0);
    std::fill(saw_end_.begin(), saw_end_.end(), 0);

    active_dir_ = target_dir && *target_dir ? target_dir : dir_;
    const char* active_name =
        target_filename && *target_filename ? target_filename : dbfilename_.c_str();
    final_path_ = active_dir_ + "/" + active_name;
    char suffix[96];
    std::snprintf(suffix, sizeof(suffix), ".tmp.%ld.%llu", static_cast<long>(::getpid()),
                  static_cast<unsigned long long>(next_epoch));
    temp_path_ = final_path_ + suffix;
    // A busy disk can take half a second to create a file. Another thread waits for it, and this worker
    // goes on for those who ask its shards.
    struct Create {
        const char* const path;
        int fd = -1, cause = 0;
        std::atomic<bool> done{false};
        static int run(void* own) {
            auto& job = *static_cast<Create*>(own);
            job.fd = ::open(job.path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
            if (job.fd < 0)
                job.cause = errno;
            else
                lock_unfinished_file(job.fd);
            job.done.store(true, std::memory_order_release);
            return 0;
        }
    } create{temp_path_.c_str()};
    if (!storage::Syncer::call(storage::Syncer::Lane::Create, &Create::run, &create))
        Create::run(&create);
    while (!create.done.load(std::memory_order_acquire)) {
        take_part(server, writer, &writer_ring);
        std::this_thread::yield();
    }
    fd_ = create.fd;
    if (fd_ < 0) {
        const int cause = create.cause;
        record_bgsave_failure(rewrite_);
        error = "could not create snapshot temporary file";
        report_failure(std::strerror(cause));
        writer_tid_.store(UINT32_MAX, std::memory_order_relaxed);
        writer_ring_.store(nullptr, std::memory_order_release);
        server_ = nullptr;
        rewrite_ = nullptr;
        phase_.store(Phase::Idle, std::memory_order_release);
        return StartResult::Failed;
    }

    // Not before the file exists: a busy disk can take a while for that, and from here on every write over
    // several keys waits, on all workers.
    // EVERY snapshot path arms the barrier, not just the AOF-rewrite one. The cut is taken per
    // owner between Freeze and Mark; a cross-shard atomic group whose records are installed on some
    // owners and still queued on others straddles it and lands in the file half applied. Arming
    // stops new groups from being admitted, and the drain below waits out the ones already
    // dispatched. Measured on the unfixed tree: 36-51 of 100 generation-tagged cross-shard MSET
    // groups torn per SAVE at --atomic 1, and 8-11 per SAVE for MULTI/EXEC at
    // --atomic 0 (then the default), while a live MGET reader on the same server never saw a single torn group.
    server.set_snapshot_atomic_barrier(true);

    // The target CQE is the epoch broadcast.  Every executor observes it between operation batches.
    uint32_t broadcast_owners = 0;
    for (uint32_t tid : server.placement().ex_threads()) {
        if (server.thread_mode() == ThreadMode::Fused && tid == writer.id()) {
            writer.begin_fused_snapshot(this);
            ++broadcast_owners;
            continue;
        }
        Ring* target = server.thread(tid).ring();
        while (!target && !server.shutting_down().load(std::memory_order_relaxed)) {
            if (shutdown_expired()) break;
            server.aof().drain_for_producer(writer.id(), writer_ring);
            std::this_thread::yield();
            target = server.thread(tid).ring();
        }
        if (!target || !writer_ring.msg_to(*target, ur_tag(UrKind::SnapshotStart, this))) {
            fail(next_epoch, "could not broadcast snapshot epoch");
            // Epoll enqueues the message BEFORE ringing its eventfd, so even a failed wake
            // still owes an owner acknowledgement. A missing ring or failed SQE never posted.
            const uint32_t mailed = target && target->wake_fd() >= 0 ? 1 : 0;
            cancelled_owners_.fetch_add(executor_count_ - broadcast_owners - mailed,
                                        std::memory_order_relaxed);
            break;
        }
        ++broadcast_owners;
    }
    writer_ring.submit_and_reap();

    while (phase() == Phase::Preparing &&
           ready_owners_.load(std::memory_order_acquire) != executor_count_) {
        if (shutdown_expired()) return StartResult::Failed;
        take_part(server, writer, &writer_ring);
        std::this_thread::yield();
    }
    if (phase() == Phase::Preparing) {
        if (!drain_atomic_groups(server, writer, shutdown_deadline)) {
            if (shutdown_expired()) return StartResult::Failed;
            // The cut cannot be taken. An admitted cross-shard group made no progress
            // for a whole window, and every atomic
            // admission on every IO, plus every client of this IO, waits behind this cut. Fail the
            // epoch instead of wedging; the command answers with an error, as a failed fork does.
            const unsigned long long open = server.atomic_apply_inflight();
            const unsigned long long window = Server::kShutdownSaveWaitNs / 1000000000ull;
            char text[160];
            std::snprintf(text, sizeof(text),
                          "snapshot cut could not drain %llu in-flight atomic group(s): no "
                          "progress for %llu s",
                          open, window);
            error = text;
            fail(next_epoch, text);
            // A shutdown save keeps its contract: writer_pass retires the epoch on the IO loop.
            if (shutdown) return StartResult::Failed;
            // Any other save retires it below, as every failure before Capture does: the owners
            // cancel their prepared stores, then the barrier opens and credit waiters are woken.
            tell_owners(server, writer, writer_ring);
        } else {
            if (shutdown_expired()) return StartResult::Failed;
            // The capture copies the tables. Every group is decided or refused now, but what a
            // refused one installed can still lie in a table, and so can a version that was decided
            // before an older one below it. Cleanup puts that right once the read points that were
            // in use before it have ended. Those reads need the owners, so this wait comes before
            // the first owner stops. No new group comes in, so a settled table stays settled.
            // Read before the owners are told: whatever moves after an owner's look differs from this.
            uint64_t floor = server.atomic_read_floor(), watermark = server.atomic_snapshot();
            groups_drained_.store(true, std::memory_order_seq_cst);
            tell_owners(server, writer, writer_ring);
            ShutdownStall settling;
            while (phase() == Phase::Preparing &&
                   settled_owners_.load(std::memory_order_acquire) != executor_count_) {
                if (shutdown_expired()) return StartResult::Failed;
                // Bounded like the drain above: a read point that stays for a whole window costs
                // this save, not the clients of this IO.
                if (!shutdown && settling.expired(
                                     [&] {
                                         return floor +
                                                settled_owners_.load(std::memory_order_acquire);
                                     },
                                     now_ns(), *this)) {
                    error = "snapshot cut could not settle the tables: a read has not ended";
                    fail(next_epoch, error.c_str());
                    break;
                }
                // Nothing else can settle a table, so an owner may sleep until one of them moves.
                if (floor != server.atomic_read_floor() || watermark != server.atomic_snapshot()) {
                    floor = server.atomic_read_floor();
                    watermark = server.atomic_snapshot();
                    for (uint32_t tid : server.placement().ex_threads())
                        (void)server.thread(tid).raise<Door::Owner>(writer);
                    writer_ring.submit_and_reap();
                }
                take_part(server, writer, &writer_ring);
                std::this_thread::yield();
            }
            advance(Phase::Preparing, Phase::Freeze);
            tell_owners(server, writer, writer_ring);
        }
    }
    while (phase() == Phase::Freeze &&
           frozen_owners_.load(std::memory_order_acquire) != executor_count_) {
        if (shutdown_expired()) return StartResult::Failed;
        take_part(server, writer, &writer_ring);
        std::this_thread::yield();
    }
    if (phase() == Phase::Freeze) {
        // All owners are frozen and the atomic-group drain is complete, so this is the stable
        // commit watermark that defines the snapshot cut.  Keep it latched after the save ends so
        // INFO can report this exact cut rather than a live watermark that continues to advance.
        cut_ticket_.store(server.atomic_snapshot(), std::memory_order_relaxed);
        cut_ms_.store(CommandClock::now(), std::memory_order_release);
        advance(Phase::Freeze, Phase::Mark);
        tell_owners(server, writer, writer_ring);
    }
    while (phase() == Phase::Mark &&
           marked_owners_.load(std::memory_order_acquire) != executor_count_) {
        if (shutdown_expired()) return StartResult::Failed;
        take_part(server, writer, &writer_ring);
        std::this_thread::yield();
    }

    if (phase() == Phase::Mark && rewrite_) {
        const DeviceCall call(*this);
        if (!rewrite_->rewrite_mark(writer, writer_ring, next_epoch, cut_ms(), error))
            fail(next_epoch,
                 error.empty() ? "could not rotate AOF at snapshot mark" : error.c_str());
    }

    if (phase() == Phase::Mark) {
        // Rotate the AOF increment BEFORE copying the process-wide libraries.
        // FUNCTION is IO-local: freezing shard owners does not stop it. A change
        // after the copy must land in the retained new increment, never in the
        // old increment that rewrite_complete removes. Earlier changes may be
        // in both the base and the new increment; full registry postimages replay
        // in order and are idempotent. Shards remain frozen throughout this cut.
        function_metadata_.clear();
        std::vector<uint8_t> functions;
        // A final shutdown save holds later registry mutations from this copy on, as frozen
        // owners hold post-cut key writes; the cut precedes the copy, so nothing falls between.
        if (shutdown) function_final_cut(next_epoch);
        if (!function_snapshot_save(functions, error)) {
            fail(next_epoch, error.c_str());
        } else if (!functions.empty()) {
            try {
                if (functions.size() > UINT32_MAX - kFileHeaderBytes - DatabaseMap::kPayloadBytes)
                    throw std::bad_alloc();
                function_metadata_.assign(database_map_.begin(), database_map_.end());
                function_metadata_.insert(function_metadata_.end(), functions.begin(),
                                          functions.end());
            } catch (const std::bad_alloc&) {
                fail(next_epoch, "out of memory saving functions");
            }
        }
    }

    if (!rewrite_ && phase() == Phase::Mark) {
        // The group drain includes FLUSHALL publication. A save admitted before
        // that drain can own a newer cut than the FLUSHALL it waited for.
        std::lock_guard lock(writer_->publication);
        writer_->image_epoch =
            std::max(next_epoch, std::max(writer_->image_epoch, writer_->empty_epoch) + 1);
    }
    if (!advance(Phase::Mark, Phase::Capture)) {
        while (cancelled_owners_.load(std::memory_order_acquire) +
                   finished_owners_.load(std::memory_order_acquire) !=
               executor_count_) {
            if (shutdown_expired()) return StartResult::Failed;
            take_part(server, writer, &writer_ring);
            std::this_thread::yield();
        }
        abort_file();
        server.set_snapshot_atomic_barrier(false);
        server.atomic_ring_credit_waiters(writer.id(), &writer_ring);
        phase_.store(Phase::Idle, std::memory_order_release);
        std::lock_guard<std::mutex> lock(error_mu_);
        error = error_.empty() ? "snapshot start failed" : error_;
        return StartResult::Failed;
    }

    // Release the epoch barrier before touching the file.  Executors may fill their bounded
    // channels, but this command's IO thread is still the sole writer and writes the header before
    // its loop can drain a frame.
    server.set_snapshot_atomic_barrier(false);
    // Every IO parked behind the barrier can admit again; nothing else wakes it.
    server.atomic_ring_credit_waiters(writer.id(), &writer_ring);
    tell_owners(server, writer, writer_ring);
    const bool header_started = engine_ == PersistIoEngine::Normal
                                    ? write_header_normal()
                                    : submit_header_uring(writer_ring);
    if (!header_started) {
        fail(next_epoch, "could not write snapshot header");
        while (phase() == Phase::Failed) {
            if (shutdown_expired()) return StartResult::Failed;
            take_part(server, writer, &writer_ring);
            writer_pass(writer, writer_ring, true);
            std::this_thread::yield();
        }
        server.set_snapshot_atomic_barrier(false);
        server.atomic_ring_credit_waiters(writer.id(), &writer_ring);
        std::lock_guard<std::mutex> lock(error_mu_);
        error = error_.empty() ? "snapshot start failed" : error_;
        return StartResult::Failed;
    }
    if (engine_ == PersistIoEngine::Uring) writer_ring.submit_and_reap();
    if (!is_blocking) return StartResult::Started;

    while (phase() == Phase::Capture || phase() == Phase::Finalizing) {
        if (shutdown_expired()) return StartResult::Failed;
        take_part(server, writer, &writer_ring);
        writer_pass(writer, writer_ring, true);
        writer_ring.submit_and_reap();
        pump_io_completions(writer, writer_ring);
        std::this_thread::yield();
    }
    if (phase() == Phase::Failed) {
        while (phase() == Phase::Failed) {
            if (shutdown_expired()) return StartResult::Failed;
            take_part(server, writer, &writer_ring);
            writer_pass(writer, writer_ring, true);
            writer_ring.submit_and_reap();
            pump_io_completions(writer, writer_ring);
            std::this_thread::yield();
        }
        std::lock_guard<std::mutex> lock(error_mu_);
        error = error_.empty() ? "snapshot failed" : error_;
        return StartResult::Failed;
    }
    std::lock_guard<std::mutex> lock(error_mu_);
    if (writer_failed_.load(std::memory_order_relaxed)) {
        error = error_.empty() ? "snapshot finalization failed" : error_;
        return StartResult::Failed;
    }
    return StartResult::Started;
}

// Waits out every cross-shard atomic group whose records are only partly installed, so the cut that
// follows cannot land inside one. The barrier is already armed, so the count is monotonically
// non-increasing here; it reaches zero unless an admitted group can never close (see below).
//
// It waits on atomic_apply_inflight(), NOT on atomic_inflight(). The latter also counts groups
// whose records are all installed but whose reply has not yet retired, and that retirement runs on
// the admitting IO thread -- the thread a blocking SAVE is sitting inside. Waiting on it deadlocks:
// probed on this tree, a SAVE under a 24-connection MSET storm hung with rdb_bgsave_in_progress:1
// and atomic_inflight:13 forever. Owner-side completion has no such dependency.
//
// cuts_waited_ is the non-vacuous part: a drain that never blocks is indistinguishable from a
// missing one, so the battery asserts this counter advanced.
//
// It is bounded for every save, not only at shutdown . It runs on the IO thread that
// took the command (or the save cron) with the barrier armed, so a group that never closes would
// wedge that IO's clients and every new atomic admission on every IO. A configured
// shutdown deadline keeps its total cap. Every other save gives up once the open-group count, or a
// final save's progress, has not changed for Server::kShutdownSaveWaitNs with nothing at the device,
// and start() fails that epoch.
bool SnapshotManager::drain_atomic_groups(Server& server, ThreadCtx& writer, uint64_t deadline_ns) {
    cuts_armed_.fetch_add(1, std::memory_order_relaxed);
    const uint64_t queued = server.atomic_apply_inflight();
    if (!queued) return true;
    cuts_waited_.fetch_add(1, std::memory_order_relaxed);
    drained_groups_.fetch_add(queued, std::memory_order_relaxed);
    ShutdownStall stall;
    const bool final_save = server.shutdown_snapshot_active();
    while (server.atomic_apply_inflight() != 0 &&
           !server.shutting_down().load(std::memory_order_relaxed)) {
        if (deadline_ns && now_ns() >= deadline_ns) return false;
        if (phase() == Phase::Failed) return false;
        if (!deadline_ns && stall.expired(
                                [&] {
                                    return final_save ? shutdown_progress(server)
                                                      : server.atomic_apply_inflight();
                                },
                                now_ns(), *this))
            return false;
        take_part(server, writer, writer_ring_.load(std::memory_order_acquire));
        std::this_thread::yield();
    }
    return true;
}

void SnapshotManager::owner_ready(uint64_t value) {
    if (value == epoch()) ready_owners_.fetch_add(1, std::memory_order_acq_rel);
}
void SnapshotManager::owner_settled(uint64_t value) {
    if (value == epoch()) settled_owners_.fetch_add(1, std::memory_order_acq_rel);
}
void SnapshotManager::owner_frozen(uint64_t value) {
    if (value == epoch()) frozen_owners_.fetch_add(1, std::memory_order_acq_rel);
}
void SnapshotManager::owner_marked(uint64_t value) {
    if (value == epoch()) marked_owners_.fetch_add(1, std::memory_order_acq_rel);
}
void SnapshotManager::owner_cancelled(uint64_t value, ThreadCtx& owner) {
    owner_left(cancelled_owners_, value, owner);
}
void SnapshotManager::owner_finished(uint64_t value, ThreadCtx& owner) {
    owner_left(finished_owners_, value, owner);
}

// Everything else that an owner has for the writer is a frame, and a frame rings. This is not: an owner first works off
// what had to wait for its capture, and says so in a later pass. By then the writer can have taken the last frame, have
// missed this owner in its count, and sleep, with only the footer to write. A swap of databases that waited for that save
// waited for the next beat of the cron. So the writer looks at the count before it sleeps (writer_runnable), and the last
// owner rings. The look at both counts comes behind the own step: of two that leave at once, one sees the other.
void SnapshotManager::owner_left(std::atomic<uint32_t>& count, uint64_t value, ThreadCtx& owner) {
    if (value != epoch()) return;
    // Read before the step: behind the last one the save can end, and the next one begin, at any moment.
    Server* const server = server_;
    const uint32_t writer = writer_tid_.load(std::memory_order_relaxed), all = executor_count_;
    count.fetch_add(1, std::memory_order_seq_cst);
    if (cancelled_owners_.load(std::memory_order_seq_cst) +
                finished_owners_.load(std::memory_order_seq_cst) ==
            all &&
        server && writer < server->nthreads())
        (void)server->thread(writer).raise<Door::Owner>(owner);
}
// For the writer.
bool SnapshotManager::all_owners_left() const {
    return cancelled_owners_.load(std::memory_order_acquire) +
               finished_owners_.load(std::memory_order_acquire) ==
           executor_count_;
}
// Whatever the file still needs is the writer's own work.
bool SnapshotManager::footer_due() const {
    return ended_shards_ == nshards_ && !(rewrite_ && rewrite_->turning()) &&
           finished_owners_.load(std::memory_order_acquire) == executor_count_ &&
           io_inflight_ == 0 && !footer_submitted_;
}
bool SnapshotManager::advance(Phase from, Phase to) {
    return phase_.compare_exchange_strong(from, to, std::memory_order_acq_rel);
}

void SnapshotManager::fail(uint64_t value, const char* reason) {
    std::lock_guard lock(error_mu_);
    if (value != epoch()) return;
    Phase current = phase();
    // Only the issuer can finish or fail an already claimed rename. The
    // directory sync still owns the generation until its terminal receipt.
    while (current != Phase::Idle && current != Phase::Failed && current != Phase::Finalizing) {
        if (phase_.compare_exchange_weak(current, Phase::Failed, std::memory_order_acq_rel)) {
            writer_->failed_phase = current;
            error_ = reason ? reason : "snapshot failed";
            writer_failed_.store(true, std::memory_order_relaxed);
            return;
        }
    }
}

// FlatStore charges one per visited slot plus each emitted byte. A partial
// scan resumes at its own cursor. Only the encoder decides where to seal.
// Probe adjacent powers of two. For a cost F + n*C, the small and large
// samples cost S = F + n*C and L = F + 2*n*C. Below break-even, F >= n*C,
// equivalently 3*S >= 2*L. Grow there even when the fixed cost alone exceeds
// slack. Keep probing at the chunk limit so a change of type can shrink again.
void SnapshotPace::observe(uint32_t done, uint64_t ns, uint64_t slack_ns) {
    // A frame tail, slot limit or blocked channel didn't consume this grant.
    if (done < work || !ns || !slack_ns) return;
    bool overhead = false;
    if (previous == 2 * work || work == 2 * previous) {
        const auto small = previous < work ? elapsed : ns;
        const auto large = previous < work ? ns : elapsed;
        overhead = small >= large - large / 3;
    }
    previous = work;
    elapsed = ns;
    if ((work == 1 || overhead || ns <= slack_ns / 2) && work < kSnapshotChunkBytes)
        work *= 2;
    else if (ns > slack_ns && work > 1)
        work /= 2;
}

uint32_t SnapshotManager::produce(uint32_t producer, FlatStore& store, uint64_t slack_ns) {
    auto& pace = writer_->channels[producer].pace;
    const auto slots = std::min<uint32_t>(pace.work, rounds::width * writer_->window.credit());
    const auto start = now_ns();
    const auto done = store.snapshot_progress(pace.work, slots);
    pace.observe(done, now_ns() - start, slack_ns);
    return done;
}

bool SnapshotManager::post_chunk(uint32_t producer, std::unique_ptr<SnapshotChunk>& chunk,
                                 Ring& producer_ring, LoopSignals& signals) {
    if (!chunk || producer >= nthreads_) return false;
    SnapshotChunk* raw = chunk.get();
    // Refused: the owner has left its word, and the writer wakes it (writer_pass).
    if (!writer_->channels[producer].offer(raw, signals, writer_->window.depth,
                                           [&] { chunk.release(); }))
        return false;
    // A stale bit could hide the epoch's last chunk from a busy writer.
    if (chunk_notify_.publish(producer) && !blocking()) {
        Ring* target = writer_ring_.load(std::memory_order_acquire);
        writer_->channels[producer].wake_edge(producer_ring, signals, target);
    }
    return true;
}

// For an owner whose frames have stayed behind: storage_io.h, rules 2 and 3.
storage::Room SnapshotManager::room_wait(uint32_t producer) {
    storage::Room room;
    room.owed = writer_->channels[producer].waiting();
    room.hold = room.owed && image_account->full([&](uint64_t staged) {
        return image_limits(nthreads_, nshards_, staged).payload_limit;
    });
    return room;
}

namespace {
// The three writers (normal, ring, empty cut) share the same native wire format.
// A function extension already includes the map, even when it is identity.
uint32_t encode_header(uint8_t* h, uint32_t shards, uint64_t generation, int64_t cut,
                       const DatabaseMap::Map& map, bool extended,
                       const std::vector<uint8_t>& metadata) {
    const uint32_t bytes =
        kFileHeaderBytes +
        (metadata.empty() ? (extended ? DatabaseMap::kPayloadBytes : 0) : metadata.size());
    std::memcpy(h, kFileMagic, sizeof(kFileMagic));
    snapshot_put_u32(h + 8, persistence_routing_version(shards));
    snapshot_put_u32(h + 12, bytes);
    snapshot_put_u32(h + 16, shards);
    snapshot_put_u32(h + 20, static_cast<uint32_t>(g_hash_kind));
    snapshot_put_u64(h + 24, generation);
    snapshot_put_u64(h + 32, static_cast<uint64_t>(cut));
    snapshot_put_u64(h + 40, g_hash_seed);
    snapshot_put_u64(h + 48, g_sip_k0);
    snapshot_put_u64(h + 56, g_sip_k1);
    snapshot_put_u64(h + 64, snapshot_checksum(h, 64));
    if (!metadata.empty()) {
        snapshot_put_u64(h + 72, snapshot_checksum(metadata.data(), metadata.size()));
    } else if (extended) {
        std::memcpy(h + kFileHeaderBytes, map.data(), DatabaseMap::kPayloadBytes);
        snapshot_put_u64(h + 72, snapshot_checksum(map.data(), DatabaseMap::kPayloadBytes));
    }
    return bytes;
}

bool write_header(int fd, uint32_t shards, uint64_t generation, int64_t cut,
                  const DatabaseMap::Map& map, bool extended, const std::vector<uint8_t>& metadata,
                  uint32_t& bytes) {
    uint8_t h[kFileHeaderBytes + DatabaseMap::kPayloadBytes] = {};
    bytes = encode_header(h, shards, generation, cut, map, extended, metadata);
    return write_all(fd, h, metadata.empty() ? bytes : kFileHeaderBytes) &&
           write_all(fd, metadata.data(), metadata.size());
}

void encode_frame(uint8_t* h, const SnapshotChunk& chunk) {
    snapshot_put_u32(h + 0, kFrameTag);
    snapshot_put_u32(h + 4, chunk.sid);
    snapshot_put_u32(h + 8, chunk.sequence);
    snapshot_put_u32(h + 12, chunk.flags);
    snapshot_put_u32(h + 16, static_cast<uint32_t>(chunk.bytes.size()));
    snapshot_put_u64(h + 20, snapshot_checksum(chunk.bytes.data(), chunk.bytes.size()));
}

void encode_footer(uint8_t* footer, uint32_t shards, uint64_t generation, uint64_t frames) {
    snapshot_put_u32(footer + 0, kFooterTag);
    snapshot_put_u32(footer + 4, shards);
    snapshot_put_u64(footer + 8, generation);
    snapshot_put_u64(footer + 16, frames);
    snapshot_put_u64(footer + 24, snapshot_checksum(footer, 24));
}
}  // namespace

bool SnapshotManager::publish_empty(Server& server) {
    // FLUSH can run on the very issuer whose pending frames it supersedes.
    // Never wait for that capture, close its fd, or advance its request epoch.
    // Serialize only cold file publication and the generation assignment at Mark.
    std::lock_guard lock(writer_->publication);
    const DeviceCall call(*this);
    try {
        const auto map = server.databases().capture();
        const int64_t cut = now_realtime_ms();
        const uint64_t generation =
            std::max({epoch(), writer_->image_epoch, writer_->empty_epoch}) + 1;
        std::vector<uint8_t> metadata;
        std::string error;
        if (!function_snapshot_save(metadata, error) ||
            metadata.size() > UINT32_MAX - kFileHeaderBytes - DatabaseMap::kPayloadBytes)
            return false;
        if (!metadata.empty()) metadata.insert(metadata.begin(), map.begin(), map.end());
        const std::string path = dir_ + "/" + dbfilename_;
        std::string temp = path + ".flush.XXXXXX";
        const int dfd = ::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd < 0) return false;
        const int fd = ::mkostemp(temp.data(), O_CLOEXEC);
        if (fd < 0) {
            ::close(dfd);
            return false;
        }
        uint32_t bytes;
        bool ok = write_header(fd, nshards_, generation, cut, map, map != DatabaseMap::Map{},
                               metadata, bytes);
        SnapshotChunk section;
        section.flags = SnapshotFrameBegin | SnapshotFrameEnd;
        for (uint32_t sid = 0; ok && sid < nshards_; ++sid) {
            section.sid = sid;
            uint8_t h[kFrameHeaderBytes] = {};
            encode_frame(h, section);
            ok = write_all(fd, h, sizeof(h));
        }
        uint8_t footer[kFooterBytes] = {};
        encode_footer(footer, nshards_, generation, nshards_);
        ok = ok && write_all(fd, footer, sizeof(footer)) && ::fdatasync(fd) == 0;
        if (::close(fd) != 0) ok = false;
        if (!ok || ::rename(temp.c_str(), path.c_str()) != 0) {
            ::unlink(temp.c_str());
            ::close(dfd);
            return false;
        }
        // Even if directory sync fails, the old writer must never roll back
        // a rename that is already visible. Report failure to the caller.
        writer_->empty_epoch = generation;
        ok = ::fsync(dfd) == 0;
        if (::close(dfd) != 0 || !ok) return false;
        // A post-decision write may already have incremented its shard's dirty
        // count. Leave the baseline conservative until the next full capture.
        last_save_time_.store(cut / 1000, std::memory_order_relaxed);
        completed_saves.fetch_add(1, std::memory_order_relaxed);
        writer_->retry_ns.store(0, std::memory_order_release);
        last_bgsave_ok.store(true, std::memory_order_relaxed);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

bool SnapshotManager::write_header_normal() {
    const DeviceCall call(*this);
    uint32_t header_bytes;
    if (!write_header(fd_, nshards_, file_epoch(), cut_ms(), database_map_, database_map_extended_,
                      function_metadata_, header_bytes))
        return false;
    file_offset_ = header_bytes;
    writer_->completed_bytes.fetch_add(header_bytes, std::memory_order_release);
    header_complete_ = true;
    return true;
}

bool SnapshotManager::validate_frame(const SnapshotChunk& chunk, uint8_t* h) {
    if (chunk.sid < 0 || static_cast<uint32_t>(chunk.sid) >= nshards_) return false;
    const uint32_t sid = static_cast<uint32_t>(chunk.sid);
    if (chunk.sequence != next_sequence_[sid]++ || saw_end_[sid]) return false;
    if (chunk.flags & SnapshotFrameBegin) {
        if (saw_begin_[sid]) return false;
        saw_begin_[sid] = 1;
    } else if (!saw_begin_[sid]) {
        return false;
    }
    encode_frame(h, chunk);
    frame_count_++;
    if (chunk.flags & SnapshotFrameEnd) {
        saw_end_[sid] = 1;
        ended_shards_++;
        if (blocking()) {
            const uint32_t next = sid + 1;
            save_current_shard_.store(next, std::memory_order_release);
            if (server_ && next < nshards_) {
                ThreadCtx& owner =
                    server_->thread(server_->worker_of_shard(static_cast<int32_t>(next)));
                if (Ring* source = writer_ring_.load(std::memory_order_acquire))
                    owner.knock(server_->thread(writer_tid_.load(std::memory_order_relaxed)),
                                *source);
            }
        }
    }
    return true;
}

bool SnapshotManager::submit_header_uring(Ring& ring) {
    auto* request = new (std::nothrow) SnapshotIoRequest();
    if (!request) return false;
    const uint32_t header_bytes =
        encode_header(request->header.data(), nshards_, file_epoch(), cut_ms(), database_map_,
                      database_map_extended_, function_metadata_);
    request->role = SnapshotIoHeader;
    request->epoch = epoch();
    request->fd = fd_;
    request->offset = 0;
    request->remaining = header_bytes;
    request->vectors[0] = {request->header.data(), header_bytes};
    request->vector_count = 1;
    if (!function_metadata_.empty()) {
        request->vectors[0].iov_len = kFileHeaderBytes;
        request->vectors[1] = {function_metadata_.data(), function_metadata_.size()};
        request->vector_count = 2;
    }
    if (!queue_snapshot_write(ring, *request)) {
        delete request;
        return false;
    }
    file_offset_ = header_bytes;
    note_submission();
    return true;
}

bool SnapshotManager::submit_footer_uring(Ring& ring) {
    auto* request = new (std::nothrow) SnapshotIoRequest();
    if (!request) return false;
    request->role = SnapshotIoFooter;
    request->epoch = epoch();
    request->fd = fd_;
    encode_footer(request->header.data(), nshards_, file_epoch(), frame_count_);
    request->offset = file_offset_;
    request->remaining = kFooterBytes;
    request->vectors[0] = {request->header.data(), kFooterBytes};
    request->vector_count = 1;
    if (!queue_snapshot_write(ring, *request)) {
        delete request;
        return false;
    }
    file_offset_ += kFooterBytes;
    footer_submitted_ = true;
    note_submission();
    return true;
}

bool SnapshotManager::submit_sync(Ring& ring, int fd, uint8_t role) {
    auto* request = new (std::nothrow) SnapshotIoRequest();
    if (!request) return false;
    request->role = static_cast<SnapshotIoRole>(role);
    request->epoch = epoch();
    request->fd = fd;
    if (engine_ == PersistIoEngine::Normal) {
        if (!storage::Syncer::submit(storage::Syncer::Lane::Save, ring,
                                     ur_tag(UrKind::SnapshotIo, request), fd,
                                     role != SnapshotIoDirectorySync)) {
            delete request;
            return false;
        }
        note_submission();
        return true;
    }
    io_uring_sqe* sqe = ring.sqe();
    if (!sqe) {
        delete request;
        return false;
    }
    io_uring_prep_fsync(sqe, fd, role == SnapshotIoDirectorySync ? 0 : IORING_FSYNC_DATASYNC);
    sqe->user_data = ur_tag(UrKind::SnapshotIo, request);
    ring.note_owned_completion();
    note_submission();
    return true;
}

bool SnapshotManager::finish_file_normal(Ring& ring) {
    const DeviceCall call(*this);  // through the rename and the directory sync
    uint8_t footer[kFooterBytes] = {};
    encode_footer(footer, nshards_, file_epoch(), frame_count_);
    if (!write_all(fd_, footer, sizeof(footer))) return false;
    file_offset_ += sizeof(footer);
    writer_->completed_bytes.fetch_add(sizeof(footer), std::memory_order_release);
    // The sync of a whole dump: its end comes back as from a ring (on_io_complete).
    if (submit_sync(ring, fd_, SnapshotIoFileSync)) {
        footer_submitted_ = true;
        return true;
    }
    return ::fdatasync(fd_) == 0 && finish_file_metadata(nullptr);
}

bool SnapshotManager::finish_file_metadata(Ring* ring) {
    if (::close(fd_) != 0) {
        fd_ = -1;
        return false;
    }
    fd_ = -1;
    if (!advance(Phase::Capture, Phase::Finalizing)) return false;
    {
        std::unique_lock lock(writer_->publication, std::defer_lock);
        if (!rewrite_) lock.lock();
        if (!rewrite_ && writer_->image_epoch < writer_->empty_epoch) {
            if (::unlink(temp_path_.c_str()) != 0) return false;
        } else if (::rename(temp_path_.c_str(), final_path_.c_str()) != 0) {
            return false;
        }
    }
    const int dfd = ::open(active_dir_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return false;
    if (ring) {
        directory_fd_ = dfd;
        if (!submit_sync(*ring, directory_fd_, SnapshotIoDirectorySync)) {
            ::close(directory_fd_);
            directory_fd_ = -1;
            return false;
        }
        return true;
    }
    const bool dir_synced = ::fsync(dfd) == 0;
    const bool dir_closed = ::close(dfd) == 0;
    if (!dir_synced || !dir_closed) return false;
    return complete_file_success();
}

bool SnapshotManager::complete_file_success() {
    if (rewrite_) {
        const auto end = rewrite_->rewrite_complete(final_path_, epoch());
        writer_->publishing = end == AofManager::RewriteEnd::Waiting;
        if (writer_->publishing) return true;  // writer_pass asks again
        if (end == AofManager::RewriteEnd::Failed) return false;
    }
    if (!rewrite_) {
        std::lock_guard lock(writer_->publication);
        writer_->scheduled = false;
        // The directory CQE can arrive after an intervening empty cut. It
        // certifies no new generation, and cannot move the dirty baseline.
        if (writer_->image_epoch > writer_->empty_epoch) {
            last_bgsave_duration_sec.store((now_ns() - save_started_ns_) / 1000000000ull,
                                           std::memory_order_relaxed);
            writer_->retry_ns.store(0, std::memory_order_release);
            completed_saves.fetch_add(1, std::memory_order_relaxed);
            last_bgsave_ok.store(true, std::memory_order_relaxed);
            last_save_time_.store(now_realtime_ms() / 1000, std::memory_order_relaxed);
            if (server_) server_->snapshot_save_succeeded(save_change_cut_);
        }
    }
    if (server_ && server_->shutdown_snapshot_active()) server_->finish_shutdown();
    writer_tid_.store(UINT32_MAX, std::memory_order_relaxed);
    writer_ring_.store(nullptr, std::memory_order_release);
    server_ = nullptr;
    rewrite_ = nullptr;
    phase_.store(Phase::Idle, std::memory_order_release);
    return true;
}

void SnapshotManager::finalization_failed() {
    set_error("could not finalize snapshot file");
    writer_failed_.store(true, std::memory_order_relaxed);
    abort_file();
    phase_.store(Phase::Idle, std::memory_order_release);
}

void SnapshotManager::on_io_complete(ThreadCtx&, Ring& ring, void* opaque, int result) {
    std::unique_ptr<SnapshotIoRequest> request(static_cast<SnapshotIoRequest*>(opaque));
    if (!request) return;
    writer_->completions.fetch_add(1, std::memory_order_release);
    if (request->epoch != epoch()) return;
    // A shutdown deadline can return to the IO loop with writes still in flight. Reap them,
    // but do not resubmit partial writes or advance a cancelled footer to rename/finalization.
    if (phase() == Phase::Failed) {
        writer_->window.complete(request->ticket, now_ns(), false);
        if (io_inflight_) io_inflight_--;
        return;
    }

    if (request->role == SnapshotIoHeader || request->role == SnapshotIoFrame ||
        request->role == SnapshotIoFooter) {
        if (result <= 0 || static_cast<size_t>(result) > request->remaining) {
            writer_->window.complete(request->ticket, now_ns(), false);
            if (io_inflight_) io_inflight_--;
            if (request->role == SnapshotIoHeader)
                fail(request->epoch, "could not write snapshot header");
            else if (request->role == SnapshotIoFrame)
                fail(request->epoch, "snapshot file write failed");
            else
                finalization_failed();
            return;
        }
        writer_->completed_bytes.fetch_add(result, std::memory_order_release);
        request->remaining -= static_cast<size_t>(result);
        request->offset += static_cast<uint64_t>(result);
        storage::consume(request->data(), request->first, request->vector_count, result);
        if (request->remaining) {
            SnapshotIoRequest* retry = request.release();
            if (!queue_snapshot_write(ring, *retry)) {
                request.reset(retry);
                writer_->window.complete(retry->ticket, now_ns(), false);
                if (io_inflight_) io_inflight_--;
                if (retry->role == SnapshotIoFrame)
                    fail(retry->epoch, "snapshot file write failed");
                else if (retry->role == SnapshotIoHeader)
                    fail(retry->epoch, "could not write snapshot header");
                else
                    finalization_failed();
            } else
                writer_->submissions.fetch_add(1, std::memory_order_release);
            return;
        }

        const SnapshotIoRole role = request->role;
        if (io_inflight_) io_inflight_--;
        if (role == SnapshotIoFrame) {
            writer_->completed_frames.fetch_add(request->frames.size(), std::memory_order_release);
            writer_->window.complete(request->ticket, now_ns(), true);
        }
        if (role == SnapshotIoHeader) {
            header_complete_ = true;
        } else if (role == SnapshotIoFooter && !submit_sync(ring, fd_, SnapshotIoFileSync)) {
            finalization_failed();
        }
        return;
    }

    if (io_inflight_) io_inflight_--;
    if (result < 0) {
        finalization_failed();
        return;
    }
    if (request->role == SnapshotIoFileSync) {
        if (!finish_file_metadata(&ring)) finalization_failed();
        return;
    }
    if (request->role == SnapshotIoDirectorySync) {
        const bool closed = directory_fd_ >= 0 && ::close(directory_fd_) == 0;
        directory_fd_ = -1;
        if (!closed || !complete_file_success()) finalization_failed();
    }
}

uint32_t SnapshotManager::pump_io_completions(ThreadCtx& writer, Ring& ring) {
    return ring.for_each_cqe_filtered([&](io_uring_cqe* cqe) {
        if (ur_kind(cqe->user_data) != UrKind::SnapshotIo) return false;
        on_io_complete(writer, ring, ur_ptr<void>(cqe->user_data), cqe->res);
        return true;
    });
}

void SnapshotManager::abort_file() {
    // Only an admitted RDB save owns this status. AOF rewrites and teardown do not.
    if (server_ && !rewrite_) {
        last_bgsave_ok.store(false, std::memory_order_relaxed);
        report_failure("snapshot cancelled");
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    if (directory_fd_ >= 0) {
        ::close(directory_fd_);
        directory_fd_ = -1;
    }
    if (!temp_path_.empty()) (void)::unlink(temp_path_.c_str());
    if (server_) server_->set_snapshot_atomic_barrier(false);
    writer_tid_.store(UINT32_MAX, std::memory_order_relaxed);
    writer_ring_.store(nullptr, std::memory_order_release);
    if (rewrite_) rewrite_->rewrite_abort();
    rewrite_ = nullptr;
    server_ = nullptr;
}

void SnapshotManager::discard_chunks() {
    for (uint32_t word = 0; word < NotifyMask::kWords; word++) (void)chunk_notify_.take(word);
    for (uint32_t producer = 0; producer < nthreads_; producer++) {
        SnapshotChunk* chunk = nullptr;
        writer_->channels[producer].backpressured.store(false, std::memory_order_relaxed);
        (void)writer_->channels[producer].claim_waiter();
        while (writer_->channels[producer].recv(chunk)) {
            delete chunk;
            writer_->channels[producer].retire();
        }
    }
}

bool SnapshotManager::writer_runnable(uint32_t tid) const {
    if (!writer_is(tid)) return false;
    if (phase() == Phase::Failed) return !io_inflight_ && all_owners_left();
    return phase() == Phase::Capture && header_complete_ &&
           ((!writer_->window.full() && chunk_notify_.any()) || footer_due());
}

uint32_t SnapshotManager::writer_pass(ThreadCtx& writer, Ring& ring, bool drain_all) {
    if (writer.id() != writer_tid_.load(std::memory_order_relaxed)) return 0;
    if (phase() == Phase::Failed) {
        // After all acknowledgements no owner can refill a channel. A live
        // writer still owes the other stream a turn during cancellation.
        if (!writer_runnable(writer.id())) return 0;
        const uint64_t end = storage::deadline(server_, writer.id());
        uint32_t retired = 0;
        ++writer_->window.turns;
        for (uint32_t left = nthreads_; left; --left) {
            auto& channel = writer_->channels[writer_->cursor];
            if (++writer_->cursor == nthreads_) writer_->cursor = 0;
            ++writer_->window.visits;
            SnapshotChunk* chunk;
            while (channel.recv(chunk)) {
                delete chunk;
                channel.retire();
                if (++retired == writer_->limits.frames || now_ns() >= end) return retired;
            }
        }
        discard_chunks();  // now empty, clear the masks and room subscriptions
        abort_file();
        phase_.store(Phase::Idle, std::memory_order_release);
        return retired;
    }
    if (publishing()) {
        if (!complete_file_success()) finalization_failed();
        return !publishing();
    }
    if (phase() != Phase::Capture) return 0;
    if (!header_complete_) return 0;
    auto& window = writer_->window;
    storage::tell_credit(window, writer_->channels, nthreads_, [&](uint32_t producer) {
        storage::wake_producer(server_, producer, writer.id(), ring);
    });
    if (window.full()) {
        window.pressured |= chunk_notify_.any();
        return 0;
    }
    const bool async = engine_ == PersistIoEngine::Uring;
    const auto space = storage::RingSpace::measure(ring);
    if (async &&
        (!space.ready(ring, 1) || (space.data < storage::streams + 1 && server_ &&
                                   server_->aof().shares_device_turn(writer.id(), ring)))) {
        writer_->deferred = chunk_notify_.any();
        return 0;
    }
    writer_->deferred = false;
    const auto& limits = writer_->limits;
    const uint32_t ceiling = async ? std::min(limits.depth, space.chains()) : limits.depth;
    uint32_t budget = limits.frames, consumed = 0;
    std::unique_ptr<SnapshotIoRequest> batch;
    if (chunk_notify_.any() || drain_all) {
        storage::Ready ready(chunk_notify_, writer_->cursor, nthreads_, drain_all);
        const uint64_t end = storage::deadline(server_, writer.id());
        ++window.turns;
        uint32_t producer;
        try {
            while (budget && ready.next(producer)) {
                auto& channel = writer_->channels[producer];
                ++window.visits;
                auto quota = std::min(budget, channel.depth());
                if (!quota) continue;
                if (!batch) {
                    batch = std::make_unique<SnapshotIoRequest>();
                    batch->epoch = epoch();
                    batch->fd = fd_;
                    batch->offset = file_offset_;
                }
                SnapshotChunk* chunk;
                while (quota-- && channel.recv(chunk)) {
                    std::unique_ptr<SnapshotChunk> owned(chunk);
                    channel.retire();
                    window.observe(channel.last_post, kFrameHeaderBytes + chunk->bytes.size(),
                                   channel.backpressured.exchange(false));
                    auto& frame = batch->frames.emplace_back();
                    frame.chunk = std::move(owned);
                    ++consumed;
                    if (!validate_frame(*chunk, frame.header.data())) {
                        fail(epoch(), "invalid snapshot frame");
                        return consumed;
                    }
                    if (!--budget || now_ns() >= end) {
                        if (channel.depth()) chunk_notify_.set(producer);
                        budget = 0;
                        break;
                    }
                }
                if (channel.claim_waiter())
                    storage::wake_producer(server_, producer, writer.id(), ring);
            }
            if (batch) batch->assemble();
        } catch (const std::bad_alloc&) {
            fail(epoch(), "out of memory assembling snapshot frames");
            return consumed;
        }
    }
    if (batch) {
        window.pressured |= chunk_notify_.any();
        batch->ticket = window.issue(batch->remaining, now_ns(), ceiling);
        if (async) {
            if (!queue_snapshot_write(ring, *batch)) {
                window.complete(batch->ticket, now_ns(), false);
                fail(epoch(), "snapshot file write failed");
                return consumed;
            }
            file_offset_ += batch->remaining;
            note_submission();
            batch.release();
        } else if ((window.slow() || io_inflight_) &&
                   storage::Syncer::submit(storage::Syncer::Lane::Save, ring,
                                           ur_tag(UrKind::SnapshotIo, batch.get()),
                                           &write_snapshot_batch, batch.get())) {
            // As with a ring from here on. The lane keeps the order.
            file_offset_ += batch->remaining;
            note_submission();
            batch.release();
        } else if (
            io_inflight_) {  // it cannot pass what the lane has, and there is no memory to ask it
            window.complete(batch->ticket, now_ns(), false);
            fail(epoch(), "snapshot file write failed");
            return consumed;
        } else {
            writer_->submissions.fetch_add(1, std::memory_order_release);
            const int written = write_snapshot_batch(batch.get());
            writer_->completions.fetch_add(1, std::memory_order_release);
            window.complete(batch->ticket, now_ns(), written >= 0);
            if (written < 0) {
                fail(epoch(), "snapshot file write failed");
                return consumed;
            }
            file_offset_ += written;
            writer_->completed_bytes.fetch_add(written, std::memory_order_release);
            writer_->completed_frames.fetch_add(consumed, std::memory_order_release);
        }
    }
    if (phase() == Phase::Capture && footer_due()) {
        const bool finishing = engine_ == PersistIoEngine::Normal ? finish_file_normal(ring)
                                                                  : submit_footer_uring(ring);
        if (!finishing) finalization_failed();
    }
    return consumed;
}

void lock_unfinished_file(int fd) { (void)::flock(fd, LOCK_EX | LOCK_NB); }

void remove_unfinished_files(const std::string& directory, const std::string& name, bool parts) {
    DIR* const dir = ::opendir(directory.c_str());
    if (!dir) return;
    constexpr std::string_view kMark = ".tmp.";
    uint64_t files = 0, bytes = 0;
    while (const dirent* entry = ::readdir(dir)) {
        const std::string_view file(entry->d_name);
        const size_t mark = file.rfind(kMark);
        if (mark == file.npos || !file.starts_with(name) ||
            (mark != name.size() && (!parts || file[name.size()] != '.')))
            continue;
        // <pid>.<n>, and nothing behind it.
        const char *at = file.data() + mark + kMark.size(), *const end = file.data() + file.size();
        long pid = 0;
        uint64_t count = 0;
        auto parsed = std::from_chars(at, end, pid);
        if (parsed.ec != std::errc{} || pid <= 0 || parsed.ptr == end || *parsed.ptr != '.')
            continue;
        parsed = std::from_chars(parsed.ptr + 1, end, count);
        if (parsed.ec != std::errc{} || parsed.ptr != end) continue;
        // Files of an older version have no lock: ask for the process as well. This one has begun no
        // file yet, so that one with its own number is from an earlier process of that number.
        if (pid != ::getpid() && (::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM))
            continue;
        const int fd =
            ::openat(::dirfd(dir), entry->d_name, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) continue;
        struct stat st {};
        if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && ::flock(fd, LOCK_EX | LOCK_NB) == 0 &&
            ::unlinkat(::dirfd(dir), entry->d_name, 0) == 0) {
            ++files;
            bytes += static_cast<uint64_t>(st.st_size);
        }
        ::close(fd);
    }
    (void)::closedir(dir);
    if (files)
        std::fprintf(
            stderr,
            "removed %llu unfinished file(s) of %s, %llu bytes: a killed process left them\n",
            static_cast<unsigned long long>(files), (directory + "/" + name).c_str(),
            static_cast<unsigned long long>(bytes));
}

std::unique_ptr<SnapshotLoadPlan> snapshot_read_plan(const char* path, uint32_t expected_shards,
                                                     std::string& error, BootRecovery* boot) try {
    const auto refuse = [&](const char* why) {
        if (error.empty()) error = why;
        return nullptr;
    };
    error.clear();
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return refuse("could not open snapshot");
    auto plan = std::make_unique<SnapshotLoadPlan>();
    plan->file = std::make_shared<const RecoveryFile>(fd);
    struct stat st {};
    if (boot && !boot->pin(path, fd, error)) return nullptr;
    if (::fstat(fd, &st) != 0 || st.st_size < 0) return refuse("could not stat snapshot");
    const uint64_t size = static_cast<uint64_t>(st.st_size);
    RecoveryWindow file(*plan->file, size);
    constexpr const char* kUnread = "could not read snapshot";
    if (size < kFileHeaderBytes + kFooterBytes) return refuse("invalid snapshot header");
    const uint8_t* header = file.view(0, kFileHeaderBytes);
    if (!header) return refuse(kUnread);
    const uint32_t header_bytes = snapshot_get_u32(header + 12);
    if (std::memcmp(header, kFileMagic, sizeof(kFileMagic)) != 0 ||
        (snapshot_get_u32(header + 8) != 1 && snapshot_get_u32(header + 8) != 2) ||
        (header_bytes != kFileHeaderBytes &&
         header_bytes < kFileHeaderBytes + DatabaseMap::kPayloadBytes) ||
        snapshot_get_u64(header + 64) != snapshot_checksum(header, 64))
        return refuse("invalid snapshot header");
    plan->routing_version = snapshot_get_u32(header + 8);
    plan->shard_count = snapshot_get_u32(header + 16);
    if (!plan->shard_count || plan->shard_count > kMaxShards)
        return refuse("snapshot shard count outside supported range");
    if (expected_shards != Config::kShardsAuto && plan->shard_count != expected_shards)
        return refuse("snapshot shard count does not match --shards");
    plan->hash_kind = snapshot_get_u32(header + 20);
    if (plan->hash_kind > static_cast<uint32_t>(HashKind::SipHash12))
        return refuse("snapshot uses an unknown hash kind");
    plan->epoch = snapshot_get_u64(header + 24);
    plan->cut_ms = static_cast<int64_t>(snapshot_get_u64(header + 32));
    plan->hash_seed = snapshot_get_u64(header + 40);
    plan->sip_k0 = snapshot_get_u64(header + 48);
    plan->sip_k1 = snapshot_get_u64(header + 56);
    const uint64_t map_checksum = snapshot_get_u64(header + 72);
    plan->frames.resize(plan->shard_count);
    std::vector<uint32_t> sequence(plan->shard_count, 0);
    std::vector<uint8_t> began(plan->shard_count, 0), ended(plan->shard_count, 0);

    if (header_bytes > size - kFooterBytes) return refuse("truncated database mapping");
    if (header_bytes != kFileHeaderBytes) {
        const uint32_t extension = header_bytes - kFileHeaderBytes;
        const uint8_t* map = file.view(kFileHeaderBytes, extension);
        if (!map) return refuse(kUnread);
        if (map_checksum != snapshot_checksum(map, extension))
            return refuse("invalid database mapping checksum");
        if (boot && !boot->valid_map(map))
            return refuse("snapshot database mapping incompatible with --databases");
        bool seen[DatabaseMap::kPayloadBytes]{};
        for (unsigned i = 0; i < DatabaseMap::kPayloadBytes; ++i) {
            if (seen[map[i]]) return refuse("invalid database mapping");
            seen[map[i]] = true;
            plan->database_map[i] = map[i];
        }
        plan->functions.assign(map + DatabaseMap::kPayloadBytes, map + extension);
    }
    uint64_t pos = header_bytes, frames = 0;
    while (pos + kFooterBytes <= size) {
        const uint8_t* h = file.view(pos, std::min<uint64_t>(size - pos, kFrameHeaderBytes));
        if (!h) return refuse(kUnread);
        if (snapshot_get_u32(h) != kFrameTag) break;
        if (pos + kFrameHeaderBytes > size) return refuse("truncated snapshot frame");
        const uint32_t sid = snapshot_get_u32(h + 4);
        const uint32_t seq = snapshot_get_u32(h + 8);
        const uint32_t flags = snapshot_get_u32(h + 12);
        const uint32_t len = snapshot_get_u32(h + 16);
        const uint64_t checksum = snapshot_get_u64(h + 20);
        pos += kFrameHeaderBytes;
        if (sid >= plan->shard_count || seq != sequence[sid]++ || ended[sid] || len > size - pos)
            return refuse("invalid snapshot frame");
        const uint8_t* bytes = file.view(pos, len);
        if (!bytes) return refuse(kUnread);
        if (checksum != snapshot_checksum(bytes, len)) return refuse("invalid snapshot frame");
        if (flags & SnapshotFrameBegin) {
            if (began[sid]) return refuse("duplicate shard section");
            began[sid] = 1;
        } else if (!began[sid]) {
            return refuse("shard section has no begin frame");
        }
        plan->frames[sid].add(pos, len);
        pos += len;
        if (flags & SnapshotFrameEnd) ended[sid] = 1;
        frames++;
        if (boot) boot->base_read = pos;
    }
    const uint8_t* footer = pos + kFooterBytes == size ? file.view(pos, kFooterBytes) : nullptr;
    if (!footer || snapshot_get_u32(footer) != kFooterTag ||
        snapshot_get_u32(footer + 4) != plan->shard_count ||
        snapshot_get_u64(footer + 8) != plan->epoch || snapshot_get_u64(footer + 16) != frames ||
        snapshot_get_u64(footer + 24) != snapshot_checksum(footer, 24))
        return refuse("snapshot has no valid completion footer");
    for (uint32_t sid = 0; sid < plan->shard_count; sid++)
        if (!began[sid] || !ended[sid]) return refuse("incomplete shard section");
    return plan;
} catch (const std::bad_alloc&) {
    error = "out of memory reading snapshot";
    return nullptr;
}

namespace {

// The records of a dump: 32 bytes of header, a key, a payload.
bool image_record_length(const uint8_t* h, uint64_t& total, std::string& error) {
    if (snapshot_get_u32(h) != kRecordTag) {
        error = "invalid record tag";
        return false;
    }
    const uint64_t payload_len = snapshot_get_u64(h + 16);
    if (h[4] > static_cast<uint8_t>(Type::Stream) || payload_len > UINT32_MAX) {
        error = "invalid record lengths";
        return false;
    }
    total = kRecordHeaderBytes + uint64_t{snapshot_get_u32(h + 8)} + payload_len;
    return true;
}

// One stream of a dump, for one shard. With an owner, `shard` is its unpublished private store: decode
// everything, publish nothing.
template <bool Merge>
class ImageLoad {
public:
    ImageLoad(const SnapshotLoadPlan& plan, Server& server, Shard& shard, uint32_t source,
              Shard* owner, int64_t now, std::string& error)
        : plan_(plan),
          server_(server),
          shard_(shard),
          owner_(owner),
          error_(error),
          now_(now),
          source_(source),
          sid_(static_cast<uint32_t>(shard.id())),
          legacy_(legacy_routing(plan.routing_version, plan.shard_count)) {}

    bool feed(const uint8_t* bytes, uint64_t length) {
        return assembler_.feed(bytes, length, *this);
    }
    bool ended() const {
        if (assembler_.whole()) return true;
        error_ = assembler_.in_header() ? "truncated record" : "invalid record lengths";
        return false;
    }
    bool length(const uint8_t* h, uint64_t& total, uint64_t& wanted) {
        if (!image_record_length(h, total, error_)) return false;
        wanted = total;
        return true;
    }
    bool record(const uint8_t* h, uint64_t) {
        const uint8_t type_raw = h[4], encoding = h[5];
        const uint32_t key_len = snapshot_get_u32(h + 8);
        const int64_t expire = static_cast<int64_t>(snapshot_get_u64(h + 24));
        const char* data = reinterpret_cast<const char*>(h + kRecordHeaderBytes);
        const Slice key(data, key_len, h[6]);
        if (h[6] >= server_.cfg().databases) return refuse("snapshot database is out of range");
        const Slice payload(data + key_len, static_cast<uint32_t>(snapshot_get_u64(h + 16)));
        if (expire >= 0 && expire < now_) return true;  // Redis rdbLoad: expiretime < now
        const uint64_t hash = FlatStore::hash_key(key);
        const uint32_t destination = server_.router().shard_of(hash);
        if ((legacy_ ? legacy_shard(hash, plan_.shard_count) : destination) != source_)
            return refuse("snapshot key is in the wrong shard section");
        if (destination != sid_) return true;
        if constexpr (!Merge) {
            // NOFLUSH alone may not replace a live key either.
            if (shard_.store().find(hash, key) ||
                (owner_ && !plan_.flush && owner_->store().find_no_touch(hash, key)))
                return refuse("duplicate snapshot key");
        }
        KvObj* object = nullptr;
        SnapshotHookStatus status;
        if (shard_.store().can_load_fit_string(static_cast<Type>(type_raw), encoding)) {
            object = shard_.store().make_set_string(key, payload, expire);
            status = object ? SnapshotHookStatus::Ok : SnapshotHookStatus::Oom;
        } else {
            status = snapshot_type_hooks(static_cast<Type>(type_raw))
                         .load(key, encoding, expire, payload, shard_.type_limits(), 0, object);
        }
        if (status != SnapshotHookStatus::Ok || !object) return refuse(hook_error(status));
        // A loader does not ask for room. Per record: the streams of one shard take turns.
        const MemoryLimitLift saved_data(shard_.store());
        if (shard_.store().insert(hash, object) != FlatStore::InsertResult::Inserted) {
            kvobj_free(object);
            return refuse("could not insert loaded key");
        }
        shard_.store().note_loaded_object(hash, object);
        if (!owner_) cfgfix_delay_loaded_key();
        return true;
    }

private:
    bool refuse(const char* why) {
        error_ = why;
        return false;
    }
    const SnapshotLoadPlan& plan_;
    Server& server_;
    Shard& shard_;
    Shard* const owner_;
    std::string& error_;
    RecordAssembler<kRecordHeaderBytes> assembler_;
    const int64_t now_;
    const uint32_t source_, sid_;
    const bool legacy_;
};

template <bool Merge>
bool load_streams(const SnapshotLoadPlan& plan, Server& server, const std::vector<Shard*>& shards,
                  std::string& error, Shard* owner = nullptr) try {
    const int64_t now = now_realtime_ms();
    std::deque<ImageLoad<Merge>> loads;
    std::vector<uint32_t> sources;
    for (Shard* shard : shards) {
        if (shard->id() == 0 && !plan.metadata_loaded) {
            if (!server.databases().restore(plan.database_map.data())) {
                error = "could not restore snapshot database mapping";
                return false;
            }
            if (!function_snapshot_load(Slice(reinterpret_cast<const char*>(plan.functions.data()),
                                              plan.functions.size()),
                                        plan.flush, plan.merge, error))
                return false;
        }
        shard->set_cached_now_ms(now);
        // A private store spans all buckets. Only borrow the immutable
        // boot geometry of its real destination for legacy section selection.
        const RecoverySections range(plan.routing_version, plan.shard_count,
                                     owner ? *owner : *shard);
        for (uint32_t source = range.first; source < range.end; ++source) {
            loads.emplace_back(plan, server, *shard, source, owner, now, error);
            sources.push_back(source);
        }
    }
    if (!plan.feed(
            sources,
            [&](size_t i, const uint8_t* bytes, uint64_t length) {
                return loads[i].feed(bytes, length);
            },
            error))
        return false;
    for (const auto& load : loads)
        if (!load.ended()) return false;
    if (!owner)
        for (Shard* shard : shards) shard->publish_size();
    return true;
} catch (const std::bad_alloc&) {
    error = "out of memory loading the snapshot";
    return false;
}

}  // namespace

bool snapshot_load_shard(const SnapshotLoadPlan& plan, Server& server, Shard& shard,
                         std::string& error) {
    // MERGE is an explicit DEBUG option. Preserve the ordinary loader's inline
    // budget without expanding every store helper into both recovery loops.
    if (plan.merge) [[unlikely]]
        return load_streams<true>(plan, server, {&shard}, error);
    return load_streams<false>(plan, server, {&shard}, error);
}

// NOFLUSH retains live objects in their physical namespaces. Rebase only the
// incoming image when SWAPDB has changed the logical-to-physical map since SAVE;
// publishing the saved map would otherwise relocate those retained live keys.
// This administrative preparation never runs in the ordinary save/load loops.
[[gnu::cold, gnu::noinline]]
static bool remap_reload_namespaces(SnapshotLoadPlan& plan, Server& server, std::string& error) {
    if constexpr (kSingleDatabase) return true;
    const DatabaseMap::Map current = server.databases().capture();
    if (plan.database_map == static_cast<const DatabaseMap::Payload&>(current)) return true;
    std::array<uint8_t, 256> logical{};
    for (unsigned i = 0; i < logical.size(); ++i) logical[plan.database_map[i]] = i;
    struct Remap {
        const SnapshotLoadPlan& plan;
        Server& server;
        const DatabaseMap::Map& current;
        const std::array<uint8_t, 256>& logical;
        std::vector<std::vector<uint8_t>>& sections;
        std::string& error;
        const bool legacy = legacy_routing(plan.routing_version, plan.shard_count);
        uint32_t source = 0;
        RecordAssembler<kRecordHeaderBytes> assembler{};

        bool length(const uint8_t* h, uint64_t& total, uint64_t& wanted) {
            if (!image_record_length(h, total, error)) return false;
            wanted = total;
            return true;
        }
        bool record(const uint8_t* h, uint64_t total) {
            if (h[6] >= server.cfg().databases || logical[h[6]] >= server.cfg().databases) {
                error = "invalid record namespace";
                return false;
            }
            const char* bytes = reinterpret_cast<const char*>(h + kRecordHeaderBytes);
            const uint32_t key_len = snapshot_get_u32(h + 8);
            const uint64_t old_hash = FlatStore::hash_key(Slice(bytes, key_len, h[6]));
            if ((legacy ? legacy_shard(old_hash, plan.shard_count)
                        : server.router().shard_of(old_hash)) != source) {
                error = "snapshot key is in the wrong shard section";
                return false;
            }
            const uint8_t physical = current[logical[h[6]]];
            const uint64_t hash = FlatStore::hash_key(Slice(bytes, key_len, physical));
            auto& destination = sections[server.router().shard_of(hash)];
            const size_t offset = destination.size();
            destination.insert(destination.end(), h, h + total);
            destination[offset + 6] = physical;
            return true;
        }
    };
    try {
        std::vector<std::vector<uint8_t>> sections(plan.shard_count);
        for (uint32_t source = 0; source < plan.shard_count; ++source) {
            Remap remap{plan, server, current, logical, sections, error};
            remap.source = source;
            if (!plan.feed(
                    {source},
                    [&](size_t, const uint8_t* bytes, uint64_t length) {
                        return remap.assembler.feed(bytes, length, remap);
                    },
                    error))
                return false;
            if (!remap.assembler.whole()) {
                error = "truncated record";
                return false;
            }
        }
        plan.file.reset();
        plan.frames.clear();
        plan.sections = std::move(sections);
        plan.database_map = current;
        plan.routing_version = persistence_routing_version(plan.shard_count);
        return true;
    } catch (const std::bad_alloc&) {
        error = "out of memory remapping snapshot namespaces";
        return false;
    }
}

// Framing checks cannot detect a malformed typed payload with a valid checksum. The actual loader
// decodes each section before any owner erases its live store. The private shard has no AOF, WATCH,
// notification registration or shared reader state, and detects duplicates inside the image.
[[gnu::cold, gnu::noinline]]
bool snapshot_decode_shard(const SnapshotLoadPlan& plan, Server& server, Shard& owner,
                           Shard& scratch, std::string& error) {
    return plan.merge ? load_streams<true>(plan, server, {&scratch}, error, &owner)
                      : load_streams<false>(plan, server, {&scratch}, error, &owner);
}

bool debug_reload_options(Op& op, ReloadOptions& options) {
    for (uint32_t i = 2; i < op.argc(); ++i) {
        if (op.arg(i).eq_icase("nosave"))
            options.save = false;
        else if (op.arg(i).eq_icase("noflush"))
            options.flush = false;
        else if (op.arg(i).eq_icase("merge"))
            options.merge = true;
        else {
            reply_err(op.sink(),
                      "ERR DEBUG RELOAD only supports the MERGE, NOFLUSH and NOSAVE options.");
            return false;
        }
    }
    return true;
}

// Runs on the dispatching IO at the loader's database boundary. The owners decode the sections and
// replace the image (reload_shard); nothing live has changed when this returns.
bool prepare_debug_reload(Server& server, Op& op, uint32_t owner_io,
                          std::unique_ptr<SnapshotLoadPlan>& plan) {
    ReloadOptions options;
    if (!debug_reload_options(op, options)) return false;
    ThreadCtx& writer = server.thread(owner_io);
    Ring* ring = writer.ring();
    if (!ring) {
        reply_err(op.sink(), "ERR snapshot command has no IO owner");
        return false;
    }
    std::string error;
    while (options.save) {
        const auto saved = server.snapshot().start(server, writer, *ring, true, error);
        if (saved == SnapshotManager::StartResult::Started) break;
        // Nothing else can capture inside the boundary. A cron save or a queued log rewrite can
        // still hold the start flag while it is being refused, so only that is retried.
        if (saved == SnapshotManager::StartResult::Busy && server.reload_boundary(owner_io) &&
            !server.shutting_down().load(std::memory_order_relaxed))
            continue;
        reply_err(op.sink(), saved == SnapshotManager::StartResult::Busy
                                 ? "ERR Background save already in progress"
                                 : "ERR snapshot failed");
        return false;
    }
    const std::string path = server.snapshot().dir() + "/" + server.snapshot().dbfilename();
    try {
        plan = snapshot_read_plan(path.c_str(), server.nshards(), error);
        if (plan && (options.flush || remap_reload_namespaces(*plan, server, error))) {
            plan->flush = options.flush;
            plan->merge = options.merge;
            plan->metadata_loaded = true;
            return true;
        }
    } catch (const std::bad_alloc&) {
        error = "out of memory reading snapshot";
    }
    std::fprintf(stderr, "DEBUG RELOAD refused: %s\n", error.c_str());
    reply_err(op.sink(), "ERR Error trying to load the RDB dump, check server logs.");
    return false;
}

bool snapshot_load_owned(const SnapshotLoadPlan& plan, Server& server, ThreadCtx& owner,
                         std::string& error) {
    // All of its shards at once, so that it goes through the file once.
    return load_streams<false>(plan, server, {owner.shards().begin(), owner.shards().end()}, error);
}

}  // namespace tomo
