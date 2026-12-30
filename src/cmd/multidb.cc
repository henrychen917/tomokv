#include "multidb.h"
#include "scripting.h"
#include <climits>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include "cmdmeta.h"
#include "command.h"
#include "../core/server.h"
#include "../core/shard.h"
#include "../exec/op.h"
#include "../net/resp.h"
#include "../base/numeric.h"
#include "blocking.h"
#include "t_hash_ttl.h"

namespace tomo {
namespace {
bool parse_i64_canonical(Slice arg, int64_t& value) {
    if (!arg.n || arg.p[0] == '+' || (arg.n > 1 && arg.p[0] == '0') ||
        (arg.n > 1 && arg.p[0] == '-' && arg.p[1] == '0'))
        return false;
    auto result = std::from_chars(arg.p, arg.p + arg.n, value);
    return result.ec == std::errc{} && result.ptr == arg.p + arg.n;
}
}

// Acknowledgements are cold and cache-line separated just like client_work_.
// No epoch array is allocated per publication: one monotonic grace ticket covers
// all older versions. The vector and all commit storage are writer-owned.
struct DatabaseMap::State {
    struct alignas(64) Participant {
        std::atomic<uint64_t> acknowledged{0};
        std::atomic<bool> exited{false};
        std::atomic<int> native_tid{0};
        int fd = -1;
        ~Participant() {
            if (fd >= 0) ::close(fd);
        }
    };
    struct Retired {
        std::unique_ptr<Map> map;
        uint64_t request, since_ms;
    };
    std::unique_ptr<Map> live;
    std::vector<Retired> retired;
    std::unique_ptr<Participant[]> participants;
    uint32_t count = 0;  // immutable after bind_workers, before thread creation
    std::atomic<uint64_t> requested{0};
    Server* server = nullptr;  // immutable, null for deterministic/offline domains
    std::atomic<bool> stopping{false};
    std::atomic<uint64_t> boundary_since_ms{0};
    std::atomic<uint64_t> oldest_since_ms{0};
    std::atomic<uint32_t> exited{0};
    // One wait as the monitor sees it (main thread only). `since` names the wait: a new value is
    // progress and starts another one.
    struct Watch {
        uint64_t since = 0, seen_ms = 0;
        bool reported = false;
    };
    Watch release_watch, drain_watch;
    std::mutex wait_mutex;
    std::condition_variable changed;
};

// How long a wait may last before anyone is told, and how long a stop waits for idle workers. The
// one bound the server already documents for work that has to finish at shutdown.
static constexpr uint64_t kDatabaseLateMs = Server::kShutdownSaveWaitNs / 1000000;

DatabaseMap::DatabaseMap() noexcept {
    // DB0 has no namespace grace. Its State holds only the worker exit count that
    // join_workers waits for (count stays 0: no participant, no eventfd).
    if constexpr (kSingleDatabase) {
        state_.reset(new (std::nothrow) State);
        if (!state_) {
            std::fprintf(stderr, "fatal: could not allocate the database worker exit count\n");
            std::abort();
        }
    }
}
// Caller has stopped/joined all readers, including cold readers. No early free
// is attempted for participants that stopped without acknowledging the last swap.
DatabaseMap::~DatabaseMap() = default;

#ifdef TOMO_MDBQSBR_TEST
size_t DatabaseMapTest::backlog(const DatabaseMap& map) {
    return map.state_ ? map.state_->retired.size() : 0;
}
uint64_t DatabaseMapTest::acknowledged(const DatabaseMap& map, uint32_t tid) {
    return map.state_->participants[tid].acknowledged.load(std::memory_order_acquire);
}
void DatabaseMapTest::expire_deadline(DatabaseMap& map) {
    map.state_->release_watch = {map.state_->oldest_since_ms.load(),
                                 now_ns() / 1000000 - kDatabaseLateMs, false};
}
#endif

DatabaseMap::State& DatabaseMap::state() {
    if (!state_) state_ = std::make_unique<State>();
    return *state_;
}

bool DatabaseMap::bind_workers(uint32_t count, Server* server) {
    if constexpr (kSingleDatabase) return true;
    std::lock_guard lock(writer_);
    try {
        auto& s = state();
        if (!count || s.count) std::abort();
        auto participants = std::make_unique<State::Participant[]>(count);
        if (server) {
            for (uint32_t tid = 0; tid < count; ++tid) {
                participants[tid].fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
                if (participants[tid].fd < 0) {
                    std::fprintf(stderr, "fatal: database eventfd t%u: %s\n", tid,
                                 std::strerror(errno));
                    return false;
                }
            }
        }
        s.participants = std::move(participants);
        s.count = count;
        s.server = server;
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

int DatabaseMap::wake_fd(uint32_t tid) const {
    if constexpr (kSingleDatabase) return -1;
    return state_ && tid < state_->count ? state_->participants[tid].fd : -1;
}

bool DatabaseMap::watch_wake(uint32_t tid, Ring& ring) {
    const int fd = wake_fd(tid);
    if (fd < 0 || ring.wake_fd() >= 0) return true;
    auto* sqe = ring.sqe();
    if (!sqe) return false;
    io_uring_prep_poll_add(sqe, fd, POLLIN);
    sqe->user_data = ur_tag(UrKind::DatabaseWake, nullptr);
    // A transient enter leaves this exact poll queued on its issuer. Both
    // worker roles recheck sq_ready() before sleeping. A permanent enter
    // failure stops the issuer in submit(), before any tag can be reused.
    ring.submit();
    return true;
}

void DatabaseMap::consume_wake(uint32_t tid, Ring& ring) {
    const int fd = wake_fd(tid);
    if (fd < 0) return;
    uint64_t value;
    const ssize_t rc = ::read(fd, &value, sizeof(value));
    if ((rc < 0 && errno != EAGAIN) || !watch_wake(tid, ring)) {
        std::fprintf(stderr, "fatal: database wake rearm t%u: %s\n", tid, std::strerror(errno));
        std::abort();
    }
}

void DatabaseMap::wake_workers() {
    if constexpr (kSingleDatabase) return;
    if (!state_ || !state_->server || state_->stopping.load(std::memory_order_acquire)) return;
#ifdef TOMO_MDBQSBR_NO_WAKE
    return;  // throwaway live negative: no namespace/grace eventfd writes
#endif
#ifdef TOMO_MDBQSBR_TEST
    if (DatabaseMapTestHooks::fault == DatabaseMapTestHooks::NoWake) return;
#endif
    const uint64_t one = 1;
    for (uint32_t tid = 0; tid < state_->count; ++tid) {
        const int fd = state_->participants[tid].fd;
        const ssize_t rc = ::write(fd, &one, sizeof(one));
        // A saturated eventfd is already readable. Every other failure is fatal.
        if (rc != sizeof(one) && !(rc < 0 && errno == EAGAIN)) {
            std::fprintf(stderr, "fatal: database wake t%u fd=%d: %s\n", tid, fd,
                         std::strerror(errno));
            std::abort();
        }
    }
}

void DatabaseMap::boundary_started() {
    if constexpr (!kSingleDatabase)
        if (state_ && state_->server) {
            state_->boundary_since_ms.store(now_ns() / 1000000, std::memory_order_release);
            state_->changed.notify_one();
        }
}

void DatabaseMap::boundary_finished() {
    if constexpr (!kSingleDatabase)
        if (state_) state_->boundary_since_ms.store(0, std::memory_order_release);
}

bool DatabaseMap::stopping(Server& server) {
#ifdef TOMO_MDBQSBR_TEST
    if (DatabaseMapTestHooks::fault == DatabaseMapTestHooks::IgnoreStop) return false;
#endif
    auto& s = *state_;
    bool stop = s.stopping.load(std::memory_order_acquire) ||
                server.shutting_down().load(std::memory_order_relaxed);
    for (uint32_t tid = 0; !stop && tid < server.nthreads(); ++tid)
        stop = server.thread(tid).stop_flag().load(std::memory_order_relaxed);
    if (stop) {
        s.stopping.store(true, std::memory_order_release);
        // Never turn stop into an acknowledgement or free a possibly live map.
        // This deliberately leaves every retired object for post-join destruction.
#ifndef TOMO_MDBQSBR_PAD
        grace_work_.store(0, std::memory_order_relaxed);
#endif
    }
    return stop;
}

void DatabaseMap::describe(Server& server, const char* what, uint64_t elapsed_ms) {
    auto& s = *state_;
    std::fprintf(stderr, "%s elapsed_ms=%llu stage=%u request=%llu\n", what,
                 (unsigned long long)elapsed_ms, unsigned(server.boundary_stage()),
                 (unsigned long long)s.requested.load(std::memory_order_acquire));
    for (uint32_t tid = 0; tid < s.count; ++tid) {
        const auto& p = s.participants[tid];
        std::fprintf(stderr, "  participant=t%u os_tid=%d ack=%llu exited=%u", tid,
                     p.native_tid.load(std::memory_order_relaxed),
                     (unsigned long long)p.acknowledged.load(std::memory_order_acquire),
                     unsigned(p.exited.load(std::memory_order_acquire)));
        if (tid < server.nthreads()) {
            auto& worker = server.thread(tid);
            std::fprintf(stderr, " role=%u parked=%u stop=%u client_epoch=%llu stage_ack=%u",
                         unsigned(worker.role()), unsigned(worker.parked()),
                         unsigned(worker.stop_flag().load(std::memory_order_relaxed)),
                         (unsigned long long)server.client_work_epoch(tid),
                         unsigned(server.boundary_acked(tid, server.boundary_stage())));
        }
        std::fputc('\n', stderr);
    }
    std::fflush(stderr);
}

// A worker can be late for good reasons: one long command, a SAVE, or no CPU. Lateness is never
// taken for quiescence and never for a failure. An old map stays until every worker has acknowledged
// it or has exited, and a swap waits for every worker, so late workers hold at most the maps of the
// swaps that already completed. The log says once which worker a wait is for.
void DatabaseMap::monitor(Server& server) {
    if constexpr (kSingleDatabase) return;
    if (!state_ || stopping(server)) return;
    reclaim(server);
    const uint64_t now = now_ns() / 1000000;
    const auto observe = [&](State::Watch& watch, uint64_t since, const char* what) {
        if (watch.since != since) watch = {since, now, false};
        if (!since || watch.reported || now - watch.seen_ms < kDatabaseLateMs) return;
        watch.reported = true;
        describe(server, what, now - watch.seen_ms);
    };
    observe(state_->release_watch, state_->oldest_since_ms.load(std::memory_order_acquire),
            "database map release waits for a worker");
    observe(state_->drain_watch, state_->boundary_since_ms.load(std::memory_order_acquire),
            "database swap waits for a worker");
}

bool DatabaseMap::monitored() const {
    if constexpr (kSingleDatabase) return false;
    return state_ && (state_->oldest_since_ms.load(std::memory_order_acquire) ||
                      state_->boundary_since_ms.load(std::memory_order_acquire));
}

void DatabaseMap::worker_entered(uint32_t tid) {
    script_bind_worker(tid);
    if constexpr (kSingleDatabase) return;
    if (!state_) return;
    state_->participants[tid].native_tid.store(::gettid(), std::memory_order_relaxed);
#ifdef TOMO_MDBQSBR_LIVE_PARK
    std::fprintf(stderr, "mdbqsbr worker=t%u os_tid=%d tick_ms=%u\n", tid, ::gettid(),
                 1000 / (state_->server ? state_->server->configured_hz() : ClientHz::kDefault));
#endif
}

void DatabaseMap::worker_exited(uint32_t tid) {
    script_bind_worker(128);
    if constexpr (kSingleDatabase) {
        if (!state_) return;
        auto& s = *state_;
        {
            std::lock_guard lock(s.wait_mutex);
            s.exited.fetch_add(1, std::memory_order_release);
        }
        s.changed.notify_all();
        return;
    }
    if (!state_) return;
    auto& s = *state_;
    // The lifetime guard surrounds the WHOLE worker lambda, including boot,
    // role gaps and teardown. This is never run for an ordinary role change.
    s.stopping.store(true, std::memory_order_release);
    s.participants[tid].exited.store(true, std::memory_order_release);
    s.exited.fetch_add(1, std::memory_order_release);
    s.changed.notify_one();
}

void DatabaseMap::join_workers(Server& server, std::vector<std::thread>& workers) {
    if constexpr (kSingleDatabase) {
        // Join none before every worker has passed its exit mark, as the multi-database image
        // below does. A worker's thread_local storage lies in its stack mapping, which join hands
        // to glibc's stack cache (unmapped beyond 40 MiB), and workers hold each other's TLS
        // addresses: the retry lane signal (multi_bind_retry_lane) is stored through by any
        // worker that completes a unit of that IO's connection. One still running a long
        // command at stop does so after the others have exited. Unbounded, like join itself, except
        // that the log and a capture get the same supervision as in the other image.
        if (state_) {
            auto& s = *state_;
            StopSupervisor persistence(server);
            std::unique_lock lock(s.wait_mutex);
            while (!s.changed.wait_for(lock, std::chrono::milliseconds(Ring::kWaitTimeoutMs), [&] {
                return s.exited.load(std::memory_order_acquire) >= workers.size();
            })) {
                lock.unlock();  // a report must not hold up an exiting worker
                if (stopping(server)) (void)persistence.waiting(now_ns());
                lock.lock();
            }
        }
    } else {
        if (state_) {
            auto& s = *state_;
            uint64_t stop_since = 0;
            StopSupervisor persistence(server);
            // Last epoch seen per worker. An odd epoch is one pass in progress; the same odd
            // value on a later tick is one pass (one long command, as on Redis) still running.
            std::array<uint64_t, kMaxThreads> seen{};
            while (s.exited.load(std::memory_order_acquire) < workers.size()) {
                monitor(server);  // also supervises a stalled physical t0
                const uint64_t now = now_ns() / 1000000;
                if (stopping(server)) {
                    if (!stop_since) stop_since = now;
                    // A command in flight delays shutdown and never aborts it. Only workers
                    // idle at a boundary, or cycling passes without exiting, consume the bound.
                    bool in_command = false;
                    for (uint32_t tid = 0; tid < s.count && tid < server.nthreads(); ++tid) {
                        if (s.participants[tid].exited.load(std::memory_order_acquire)) continue;
                        const uint64_t epoch = server.client_work_epoch(tid);
                        in_command |= (epoch & 1) && epoch == seen[tid];
                        seen[tid] = epoch;
                    }
                    if (in_command) stop_since = now;
                    // The last drain ends at its device's pace, with a report and the operator's
                    // deadline of its own.
                    if (persistence.waiting(now * 1000000)) stop_since = now;
                    // The one wait that has to end: a stop must finish even if a worker cannot. This
                    // one has neither a device nor a command to wait for.
                    if (now - stop_since >= Server::kShutdownSaveWaitNs / 1000000) {
                        describe(server, "fatal: database worker shutdown timeout",
                                 now - stop_since);
                        std::abort();
                    }
                }
                std::unique_lock lock(s.wait_mutex);
                s.changed.wait_for(lock, std::chrono::milliseconds(1000 / server.configured_hz()));
            }
            (void)stopping(server);
        }
    }
    for (auto& worker : workers)
        if (worker.joinable()) worker.join();
}

void DatabaseMap::publish(std::unique_ptr<Map> next) noexcept {
    auto& s = *state_;
    const bool retiring = bool(s.live);
    const uint64_t request = s.requested.load(std::memory_order_relaxed) + 1;
    if (!request || (retiring && s.retired.size() == s.retired.capacity())) std::abort();
#ifdef TOMO_MDBQSBR_TEST
    if (DatabaseMapTestHooks::fault == DatabaseMapTestHooks::SampledEven) {
        DatabaseMapTestHooks::sampled_even = 0;
        for (uint32_t tid = 0; tid < s.count; ++tid)
            if (!(DatabaseMapTestHooks::server->client_work_epoch(tid) & 1))
                DatabaseMapTestHooks::sampled_even |= uint64_t{1} << tid;
    }
    if (DatabaseMapTestHooks::before_publish) DatabaseMapTestHooks::before_publish();
#endif
        // Initialization -> release pointer -> release request. Every old reader,
        // including this stack and sampled-even/parked workers, owes an acquire of
        // this request at a subsequent true safe point. Do NOT exempt the publisher.
#ifdef TOMO_MDBQSBR_PAD
    // Measurement-only type A: the real PRE shared counter, at its original
    // offset/line, and writer-observed-global-zero reclamation. Never a knob.
    current_.store(next.get(), std::memory_order_seq_cst);
#else
    current_.store(next.get(), std::memory_order_release);
#endif
    if (retiring) {
        const uint64_t now = now_ns() / 1000000;
        if (s.retired.empty()) s.oldest_since_ms.store(now, std::memory_order_release);
        s.retired.push_back({std::move(s.live), request, now});
    }
    s.live = std::move(next);
#ifdef TOMO_MDBQSBR_PAD
    if (grace_work_.load(std::memory_order_seq_cst) == 0) s.retired.clear();
#else
    if (retiring && !s.stopping.load(std::memory_order_acquire)) {
        s.requested.store(request, std::memory_order_release);
        grace_work_.store(1, std::memory_order_release);
        wake_workers();
        s.changed.notify_one();
    }
#endif
}

void DatabaseMap::quiescent(Server& server, uint32_t tid) {
    if constexpr (kSingleDatabase) return;
    // Gate before dereferencing cold state, reading epochs, or taking the mutex.
    if (!reclamation_pending()) return;
    auto& s = *state_;
    if (!s.count) return;  // explicit unbound/cold lifetime: retain until destruction
    if (tid >= s.count) std::abort();
    // Same-thread nesting check, never an inference from a remote even snapshot.
    if (server.client_work_epoch(tid) & 1) {
#ifdef TOMO_MDBQSBR_TEST
        if (DatabaseMapTestHooks::fault != DatabaseMapTestHooks::NestedAck) return;
#else
        return;
#endif
    }
    const uint64_t request = s.requested.load(std::memory_order_acquire);
    auto& ack = s.participants[tid].acknowledged;
    if (ack.load(std::memory_order_relaxed) != request)
        ack.store(request, std::memory_order_release);
    // One fixed physical participant owns maintenance regardless of IO/EX role.
    // It polls only with actual retirement work. No per-idle-map thread scan.
    if (tid == 0) reclaim(server);
}

void DatabaseMap::reclaim([[maybe_unused]] Server& server) {
    if (!reclamation_pending()) return;
    std::unique_lock lock(writer_, std::try_to_lock);
    if (!lock.owns_lock()) return;  // a reader's coarse pass never waits for a writer
    auto& s = *state_;
    if (s.retired.empty() || !s.count || stopping(server)) return;
#ifdef TOMO_MDBQSBR_TEST
    ++DatabaseMapTestHooks::scans;
    if (DatabaseMapTestHooks::fault == DatabaseMapTestHooks::NoReclaim) return;
    if (DatabaseMapTestHooks::fault == DatabaseMapTestHooks::GlobalIdle)
        for (uint32_t tid = 0; tid < s.count; ++tid)
            if (server.client_work_epoch(tid) & 1) return;
#endif
    uint64_t through = s.requested.load(std::memory_order_relaxed);
    for (uint32_t tid = 0; tid < s.count; ++tid) {
#ifdef TOMO_MDBQSBR_TEST
        if (DatabaseMapTestHooks::fault == DatabaseMapTestHooks::ImmediateFree ||
            (DatabaseMapTestHooks::fault == DatabaseMapTestHooks::SampledEven &&
             (DatabaseMapTestHooks::sampled_even & (uint64_t{1} << tid))))
            continue;
#endif
        through =
            std::min(through, s.participants[tid].acknowledged.load(std::memory_order_acquire));
    }
    // A newer odd scope is fine: its preceding request acquisition makes the
    // publication happen-before every map load in that scope. Conversely even,
    // parked, or a changed client epoch alone is NEVER sufficient evidence.
    auto end = s.retired.begin();
    while (end != s.retired.end() && end->request <= through) ++end;
    s.retired.erase(s.retired.begin(), end);
    s.oldest_since_ms.store(s.retired.empty() ? 0 : s.retired.front().since_ms,
                            std::memory_order_release);
    if (s.retired.empty()) grace_work_.store(0, std::memory_order_relaxed);
}

bool DatabaseMap::swap(uint8_t first, uint8_t second, AofProducer* journal, uint64_t client_id) {
    if constexpr (kSingleDatabase) return first == 0 && second == 0;
    if (first == second) return true;
    std::lock_guard lock(writer_);
    try {
        auto& s = state();
        auto next = std::make_unique<Map>();
        if (s.live) *next = *s.live;
        std::swap((*next)[first], (*next)[second]);
        ++next->epoch;
        if (s.live) s.retired.reserve(s.retired.size() + 1);
#ifdef TOMO_MDBQSBR_TEST
        if (journal && DatabaseMapTestHooks::fault == DatabaseMapTestHooks::JournalOrder) {
            const auto bytes = *next;
            publish(std::move(next));
            return journal->record_database_map(bytes.data(), client_id);
        }
#endif
        if (journal && !journal->record_database_map(next->data(), client_id)) return false;
        publish(std::move(next));
        if (s.server) s.server->invalidate_dispatch();
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

DatabaseMap::Map DatabaseMap::capture() const {
    Read read(*this);
    Map map;
    for (unsigned i = 0; i < map.size(); ++i) {
        map[i] = read[i];
    }
    map.epoch = read.epoch();
    return map;
}

bool DatabaseMap::prepare_publish(const Map& map, std::unique_ptr<Map>& prepared) {
    if constexpr (kSingleDatabase) return false;  // no publication/state in DB0
    std::lock_guard lock(writer_);
    prepared.reset();
    try {
        auto& s = state();
        auto next = std::make_unique<Map>(map);
        s.retired.reserve(s.retired.size() + 1);
        prepared = std::move(next);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

void DatabaseMap::publish_prepared(std::unique_ptr<Map> prepared) {
    if constexpr (kSingleDatabase) std::abort();
    // Only the globally fenced transaction can publish between prepare and here.
    // Record, map, participant array and queue capacity already exist. No scan,
    // allocation, or free is necessary in this non-failing commit arm.
    std::lock_guard lock(writer_);
    if (!prepared || !state_) std::abort();
#ifdef TOMO_MDBQSBR_TEST
    if (DatabaseMapTestHooks::fault == DatabaseMapTestHooks::CommitAllocation) {
        void* allocation = ::operator new(1);
        ::operator delete(allocation);
    }
#endif
    publish(std::move(prepared));
}

bool DatabaseMap::restore(const uint8_t* bytes) {
    std::lock_guard lock(writer_);
    bool identity = true;
    for (unsigned i = 0; i < 256; ++i) identity &= bytes[i] == i;
    if constexpr (kSingleDatabase) return identity;
    if (identity && (!state_ || !state_->live)) return true;
    try {
        auto& s = state();
        auto next = std::make_unique<Map>();
        next->epoch = s.live ? s.live->epoch + 1 : 1;
        bool seen[256]{};
        for (unsigned i = 0; i < next->size(); ++i) {
            if (seen[bytes[i]]) return false;
            seen[bytes[i]] = true;
            (*next)[i] = bytes[i];
        }
        if (s.live) s.retired.reserve(s.retired.size() + 1);
        publish(std::move(next));
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

bool DatabaseMap::loadable(const uint8_t* bytes) {
    bool seen[kPayloadBytes]{};
    for (unsigned i = 0; i < kPayloadBytes; ++i) {
        if (seen[bytes[i]] || (kSingleDatabase && bytes[i] != i)) return false;
        seen[bytes[i]] = true;
    }
    return true;
}

uint8_t DatabaseMap::logical(uint8_t physical) const {
    Read map(*this);
    for (unsigned i = 0; i < 256; ++i)
        if (map[i] == physical) return i;
    std::abort();
}

bool multidb_parse_index(Slice arg, uint32_t count, uint8_t& db) {
    int64_t value;
    if (!parse_i64_canonical(arg, value) || value < 0 || uint64_t(value) >= count) return false;
    db = static_cast<uint8_t>(value);
    return true;
}

static bool stamp_regular_range(Op& op) {
    const CommandSpec* spec = op.spec;
    if (!spec) return false;
    // These rows describe a routing hint, not an exact key range. In particular,
    // scripts include ARGV, streams include IDs, and containers have keyless arms.
    constexpr uint32_t dynamic =
        CmdFlags::ScriptRoute | CmdFlags::StreamRoute | CmdFlags::Blocking | CmdFlags::SubcmdRoute;
    if (spec->flags & dynamic) return false;
    // Admit only the audited whole-tail scatter families: DEL/UNLINK/EXISTS/TOUCH,
    // MGET/MSET/MSETNX, PFCOUNT/PFMERGE, and S{DIFF,INTER,UNION}[STORE]. Their
    // minimum arity is <= 3; the superficially identical Z*STORE and GEORADIUS
    // ranges need >= 4 and contain counts/options. Other scatter rows stay cold
    // (notably COPY/MOVE endpoints and SORT's optional destination).
    if ((spec->flags & CmdFlags::MultiShard) &&
        !(spec->first_key == 1 && spec->last_key == -1 && spec->min_arity <= 3))
        return false;
    if (spec->first_key > 0 && spec->key_step > 0) {
        const int64_t argc = op.argc();
        const int64_t last = spec->last_key < 0 ? argc + spec->last_key : spec->last_key;
        for (int64_t key = spec->first_key; key <= last && key < argc; key += spec->key_step)
            op.set_arg_namespace(static_cast<uint32_t>(key), op.physical_db);
    }
    return true;
}

template <typename Map>
static void stamp(Server& server, Op& op, uint8_t logical, const Map& map) {
    op.db = logical;
    op.physical_db = map[logical];
    op.target_db = logical;
    op.secondary_db = op.physical_db;
    if (stamp_regular_range(op)) return;
    if (op.cmd_name().eq_icase("move") && op.argc() == 3)
        multidb_parse_index(op.arg(2), server.cfg().databases, op.target_db);
    if (op.cmd_name().eq_icase("copy"))
        for (uint32_t i = 3; i + 1 < op.argc(); ++i)
            if (op.arg(i).eq_icase("db"))
                multidb_parse_index(op.arg(++i), server.cfg().databases, op.target_db);
    op.secondary_db = map[op.target_db];
#ifdef TOMO_MDBQSBR_TEST
    if constexpr (std::is_same_v<Map, DatabaseMap::Read>) {
        if (DatabaseMapTestHooks::fault == DatabaseMapTestHooks::SecondLoad) {
            DatabaseMap::Read second(server.databases());
            op.secondary_db = second[op.target_db];
        }
    }
#endif
    std::vector<CommandKeyMetadata> keys;
    if (const auto* metadata = command_metadata_resolve(op, 0)) {
        command_metadata_collect_keys(op, 0, *metadata, keys);
        for (const auto& key : keys) op.set_arg_namespace(key.argument, op.physical_db);
    }
    if (op.cmd_name().eq_icase("copy") && op.argc() >= 3) op.set_arg_namespace(2, op.secondary_db);
}

void multidb_stamp(Server& server, Op& op, uint8_t logical) {
    if constexpr (kSingleDatabase) return;
    const DatabaseMap::Read map(server.databases());
    stamp(server, op, logical, map);
}

void multidb_stamp(Server& server, Op& op, uint8_t logical, const DatabaseMap::Map& map) {
    if constexpr (kSingleDatabase) return;
    stamp(server, op, logical, map);
}

// Run one command alone: SWAPDB, or a DEBUG loader replacing the whole image. False leaves its
// frame unread, to be offered again until every IO and owner has drained.
bool Server::database_boundary_begin(Client& client, uint32_t owner, uint64_t op_id) {
    std::lock_guard lock(shape_transition_mu_);
    if (database_boundary_active())
        return boundary_stage() == BoundaryStage::DatabaseRun &&
               databases_.boundary_client.load() == &client &&
               databases_.boundary_op.load() == op_id;
    // CONFIG reserves the transition under this lock, then enables AOF with the workers
    // parked. Exclude both the reservation and its resulting reply hold. Otherwise a write
    // can wait for the initial rewrite while the rewrite waits for this drain.
    // A shard on its way that nobody has claimed yet gives way to the boundary.
    (void)handoff_withdraw();
    if (boundary_stage() != BoundaryStage::Idle || lb_stage() != LbStage::Idle ||
        snapshot_.in_progress() || loading() || cfgfix_control_busy(*this) ||
        aof_.holding_replies())
        return false;
    // Reuse the Client's existing cold lifetime reference while its initiating
    // frame is still unconsumed (including disconnect during either drain).
    client.watch_ref();
    databases_.boundary_client.store(&client);
    databases_.boundary_op.store(op_id);
    databases_.boundary_owner.store(owner);
    for (uint32_t tid = 0; tid < nthreads(); ++tid) boundary_ack_[tid].store(0);
    boundary_epoch_.fetch_add(1, std::memory_order_acq_rel);
    databases_.boundary_started();
    boundary_stage_.store(BoundaryStage::DatabaseIoDrain, std::memory_order_release);
    databases_.wake_workers();
    // DB0 workers watch no namespace eventfd: ring the parked ones from this IO. Once a worker has
    // seen a stage it keeps passing until the boundary ends.
    if constexpr (kSingleDatabase) wake_peers_from(owner, true);
    return false;
}

void Server::database_boundary_end(Client& client, uint64_t op_id) {
    std::lock_guard lock(shape_transition_mu_);
    if (!database_boundary_active() || databases_.boundary_client.load() != &client ||
        databases_.boundary_op.load() != op_id)
        return;
    databases_.boundary_client.store(nullptr);
    client.watch_unref();
    boundary_stage_.store(BoundaryStage::Idle, std::memory_order_release);
    databases_.boundary_finished();
    // An owner takes a shard's dirty edge but serves no parked waiter while a boundary is open.
    // Give the edge back, or a push that finished just before the drain leaves its waiter asleep.
    if (blocking_waiters()) {
        for (const auto& shard : shards_)
            if (shard->has_blocking_waiters()) shard->set_blocking_dirty();
        if constexpr (kSingleDatabase) wake_peers_from(databases_.boundary_owner.load(), true);
    }
    databases_.wake_workers();
}

bool multidb_dispatch_allowed(Server& server, const Client& client) {
    return server.boundary_stage() == BoundaryStage::DatabaseRun &&
           server.databases().boundary_client.load() == &client &&
           server.databases().boundary_op.load() == client.rob().dispatch_id();
}

bool multidb_client_drained(const Client& client) {
    const auto& rob = client.rob();
    for (uint64_t id = rob.flush_id(); id != rob.dispatch_id(); ++id) {
        const Op& op = rob.at(id);
        if (op.state.load(std::memory_order_acquire) == OpState::Done) continue;
        if (op.has_blocking_state() && blocking_namespace_quiesced(op)) continue;
        // A parked WAIT or WAITAOF waits for time or for the log and touches no database. It is
        // the last command before its own barrier; the writes before it still hold the swap.
        if (id + 1 == rob.dispatch_id() && client.barrier_held_by(BarrierOwner::Wait) &&
            client.blocked() && op.spec && (op.spec->flags & CmdFlags::DeferredLocal))
            continue;
        return false;
    }
    return true;
}

bool multidb_io_drained(ThreadCtx& thread) {
    for (const Client* client : thread.clients())
        if (!multidb_client_drained(*client)) return false;
    return true;
}

void multidb_select(Server* server, Client* client, Op& op) {
    int64_t parsed = 0;
    if (!parse_i64_canonical(op.arg(1), parsed)) {
        reply_err(op.sink(), "ERR value is not an integer or out of range");
        return;
    }
    if (parsed < INT_MIN || parsed > INT_MAX) {
        reply_err(op.sink(),
                  "ERR value is out of range, value must between -2147483648 and 2147483647");
        return;
    }
    if (parsed < 0 || uint64_t(parsed) >= (server ? server->cfg().databases : 1)) {
        reply_err(op.sink(), "ERR DB index is out of range");
        return;
    }
    if (client) {
        client->session().db_index = parsed;
    }
    reply_ok(op.sink());
}

uint64_t /* TOMO_TOOL_BIND multidb_size */ multidb_size(Shard& shard, uint8_t physical,
                                                        uint64_t cut) {
    // STRICT11INFO: the walk's count is the database's physical key count on this owner
    // (owner_database_keys), minus each record-named key's physical object, plus its visible
    // version (atomic_census_records), with no table walk. O(records) instead of O(keys); a linked
    // FLUSH range record keeps the walk.
    {
        uint64_t dropped = 0, kept = 0;
        if (shard.store().atomic_census_records(
                cut, [&](KvObj* object) { dropped += object->key_namespace() == physical; },
                [&](KvObj* object) { kept += object->key_namespace() == physical; }))
            return shard.store().owner_database_keys(physical) - dropped + kept;
    }
    uint64_t size = 0;
    // Counts are physical: neither DBSIZE nor INFO may reap elapsed records. Both walks are one
    // step of the owner and count each key exactly once, also during a rehash.
    const auto count = [&](KvObj* object) {
        const Slice key = object->key();
        if (key.ns == physical &&
            shard.store().atomic_physical_key_visible(FlatStore::hash_key(key), key, cut))
            ++size;
    };
    if constexpr (kSingleDatabase) {
        shard.store().for_each(count);
    } else {
        uint64_t cursor = 0;
        do cursor = shard.store().scan_database(physical, cursor, UINT32_MAX, count, false);
        while (cursor);
    }
    shard.store().atomic_for_each_side_key(cut, [&](Slice key) {
        if (key.ns == physical) ++size;
    });
    return size;
}

void multidb_flush(Shard& shard, uint8_t physical) {
    // Synchronous replay and direct handlers have no scatter continuation.
    if constexpr (kSingleDatabase) {
        if (!physical) shard.store().clear();
    } else {
        shard.store().erase_database(physical);
    }
    shard.publish_size();
}

uint64_t multidb_random(uint64_t bound) {
    thread_local uint64_t state = 0xa0761d6478bd642fULL;
    if (bound <= 1) return 0;
    // The nonzero xorshift orbit need not be divisible by the population.
    const uint64_t remainder = UINT64_MAX % bound;
    do {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
    } while (state <= remainder);
    return state % bound;
}

bool multidb_prepare_move(Server& server, Op& op) {
    // Lowered MOVE retains argc=3; the destination aliases the source bytes with a new identity.
    if (op.arg(1).p == op.arg(2).p && op.arg(1).ns != op.arg(2).ns) return true;
    int64_t db;
    if (!parse_i64_canonical(op.arg(2), db)) {
        reply_err(op.sink(), "ERR value is not an integer or out of range");
        return false;
    }
    if (db < INT32_MIN || db > INT32_MAX) {
        reply_err(op.sink(),
                  "ERR value is out of range, value must between "
                  "-2147483648 and 2147483647");
        return false;
    }
    if (db < 0 || uint64_t(db) >= server.cfg().databases) {
        reply_err(op.sink(), "ERR DB index is out of range");
        return false;
    }
    if (db == op.db) {
        reply_err(op.sink(), "ERR source and destination objects are the same");
        return false;
    }
    Slice destination = op.arg(1);
    destination.set_namespace(op.secondary_db);
    // MOVE has three arguments, leaving an unused inline slot for its original DB text.
    // Observability must print the original request after the transfer lowering.
    op.replace_arg(3, op.arg(2));
    op.replace_arg(2, destination);
    return true;
}

Slice multidb_display_argument(const Op& op, uint32_t argument) {
    if (argument == 2 && op.argc() == 3 && op.cmd_name().eq_icase("move") &&
        op.arg(1).p == op.arg(2).p && op.arg(1).ns != op.arg(2).ns)
        return op.arg(3);
    return op.arg(argument);
}

bool multidb_validate_swap(Server& server, Op& op) {
    int64_t indexes[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        if (!parse_i64_canonical(op.arg(i + 1), indexes[i]) || indexes[i] < INT32_MIN ||
            indexes[i] > INT32_MAX) {
            reply_err(op.sink(),
                      i == 0 ? "ERR invalid first DB index" : "ERR invalid second DB index");
            return false;
        }
    }
    for (const auto index : indexes) {
        if (index < 0 || uint64_t(index) >= server.cfg().databases) {
            reply_err(op.sink(), "ERR DB index is out of range");
            return false;
        }
    }
    return true;
}

bool multidb_commit_swap(Server& server, Shard& shard, Op& op, uint64_t client_id) {
    uint8_t first = 0, second = 0;
    if (!multidb_parse_index(op.arg(1), server.cfg().databases, first) ||
        !multidb_parse_index(op.arg(2), server.cfg().databases, second))
        std::abort();
    return server.databases().swap(first, second, &shard.store().aof(), client_id);
}

void /* TOMO_TOOL_BIND multidb_stats */ multidb_stats(Shard& shard, DatabaseStatsTable& stats) {
    shard.store().for_each([&](KvObj* object) {
        auto& row = stats[object->key_namespace()];
        ++row.keys;
        if (object->is_type(Type::Hash)) {
            const auto* slot = hash_ttl_slot(object);
            row.subexpiry += slot && *slot && !(*slot)->empty();
        }
        const int64_t deadline = object->expire_at_ms();
        if (deadline >= 0) {
            ++row.expires;
            row.ttl += static_cast<__int128>(deadline) - shard.now_ms();
        }
    });
}
}  // namespace tomo
