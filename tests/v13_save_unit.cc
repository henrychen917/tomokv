#include "v13_save_fixture.h"
#include <sys/mman.h>
#include <sys/wait.h>
#include <algorithm>
#include <utility>

using namespace tomo;
using Fixture = CoreConcurrencyTest;
using Result = Fixture::Result;
using Phase = Fixture::Phase;
static constexpr uint64_t second = 1000000000;
static std::atomic<uint64_t> clock_ns{100 * second};
static std::function<void()> clock_hook, before_lock, after_unlock;
static pthread_mutex_t* watched;
static bool write_error, sync_error;
static std::atomic<bool>* held_sync;  // fdatasync returns once this is set
static std::atomic<bool> sync_held;
static std::atomic<uint64_t> readings;
static thread_local bool reads_count = true;

extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* out) {
    if (id != CLOCK_MONOTONIC) return __real_clock_gettime(id, out);
    if (reads_count) ++readings;
    if (::gettid() == ::getpid() && clock_hook) clock_hook();  // main's readings only
    out->tv_sec = clock_ns / second;
    out->tv_nsec = clock_ns % second;
    return 0;
}
extern "C" int __real_pthread_mutex_trylock(pthread_mutex_t*);
extern "C" int __wrap_pthread_mutex_trylock(pthread_mutex_t* mu) {
    if (mu == watched && before_lock) std::exchange(before_lock, {})();
    return __real_pthread_mutex_trylock(mu);
}
extern "C" int __real_pthread_mutex_unlock(pthread_mutex_t*);
extern "C" int __wrap_pthread_mutex_unlock(pthread_mutex_t* mu) {
    int rc = __real_pthread_mutex_unlock(mu);
    if (mu == watched && after_unlock) std::exchange(after_unlock, {})();
    return rc;
}
extern "C" int __real_fdatasync(int);
extern "C" int __wrap_fdatasync(int fd) {
    while (held_sync && !held_sync->load()) {
        sync_held = true;
        std::this_thread::yield();
    }
    if (!std::exchange(sync_error, false)) return __real_fdatasync(fd);
    errno = EIO;
    return -1;
}
extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int fd, const void* data, size_t length) {
    if (!write_error || length < 8 || memcmp(data, "TOMOSNP", 7))
        return __real_write(fd, data, length);
    write_error = false;
    errno = ENOSPC;
    return -1;
}

// Pause at the admission lock and at its release. ABORT then re-arm with a different
// deadline and FORCE policy. A stale pass must neither apply FORCE nor retire the new request.
static bool signals(Fixture& f, bool after) {
    auto& s = f.server;
    s.set_shutdown_policy(false, ShutdownSaveFlag | (after ? 0 : ShutdownForceFlag));
    s.set_shutdown_timeout(1);
    check_save(s.request_signal_shutdown(), "initial SIGTERM");
    watched = f.stop_mutex();
    bool fired = false;
    std::filesystem::remove(f.directory);
    (after ? after_unlock : before_lock) = [&] {
        bool aborted = s.abort_signal_shutdown();
        check_save(aborted || (after && !s.signal_shutdown_pending()), "retire old request");
        s.set_shutdown_policy(true, ShutdownSaveFlag);
        clock_ns += second;
        s.set_shutdown_timeout(3);
        check_save(s.request_signal_shutdown(true), "replacement SIGINT");
        fired = true;
    };
    s.shutdown_from_cron(f.writer(), f.ring);
    watched = nullptr;
    check_save(fired, "replacement interleaving");
    std::printf(" stop=%d pending=%d deadline=%llu", int(s.shutting_down().load()),
                s.signal_shutdown_pending(), (unsigned long long)f.deadline());
    return !s.shutting_down() && s.signal_shutdown_pending() &&
           f.deadline() == s.shutdown_save_deadline(clock_ns) && s.abort_signal_shutdown();
}

static bool phase_race(Fixture& f) {
    std::atomic<bool> open{false};
    auto& s = f.server;
    auto& m = s.snapshot();
    s.atomic_apply_open(f.writer().id(), open);
    bool fired = false, lost = false;
    f.before_pass = [&] {
        if (!fired && m.cuts_waited()) {
            m.fail(m.epoch(), "owner failed during drain");
            s.atomic_apply_close(f.writer().id(), open);
            fired = true;
        } else if (fired && m.phase() != Phase::Failed) {
            lost = true;
            m.fail(m.epoch(), "control cleanup");
        }
    };
    auto result = f.start();
    check_save(fired && !open, "owner failure inside group drain");
    std::printf(" failed-overwritten=%d", lost);
    return !lost && result == Result::Failed && !m.in_progress() && !f.reloadable();
}

// The held kernel completion is delivered on the issuer. The other IO cancels with an
// unlimited deadline. A writer's *unpublished* staging cursor must never affect its sample.
bool Fixture::late_completion() {
    auto& m = server.snapshot();
    check_save(start(false) == Result::Started && m.io_inflight_, "real submission");
    void* held = nullptr;
    int result = 0;
    for (int i = 0; !held && i < 100000; ++i) {
        ring.submit_and_reap();
        ring.for_each_cqe_filtered([&](io_uring_cqe* cqe) {
            if (ur_kind(cqe->user_data) != UrKind::SnapshotIo) return false;
            held = ur_ptr<void>(cqe->user_data);
            result = cqe->res;
            return true;
        });
    }
    check_save(held && result > 0 && server.nthreads() > 1, "held header CQE");
    auto& foreign = server.thread(server.placement().ifid_threads().back());
    check_save(&foreign != &writer(), "distinct IO");
    std::atomic<bool> sampled{false}, staged{false}, release{false};
    bool private_visible = false;
    Result cancelled{};
    // A worker that waits sends what lies in its ring, and only the thread that made a ring may enter it. So
    // the observer is this worker with a ring of its own until it has ended.
    Ring cancelling_ring;
    Ring* const driven = foreign.ring();
    std::thread observer([&] {
        check_save(cancelling_ring.init(64), "foreign issuer");
        foreign.set_ring(&cancelling_ring);
        const auto mark = progress_mark();
        sampled.store(true);
        while (!staged.load()) std::this_thread::yield();
        private_visible = progress_mark() != mark;
        release.store(true);
        std::string error;
        cancelled = m.cancel_for_shutdown(server, foreign, cancelling_ring, error);
    });
    while (!sampled.load()) std::this_thread::yield();
    auto offset = m.file_offset_;
    m.file_offset_ += result;
    staged.store(true);
    while (!release.load()) std::this_thread::yield();
    m.file_offset_ = offset;
    while (m.phase() != Phase::Failed) std::this_thread::yield();
    m.on_io_complete(writer(), ring, held, result);
    check_save(!m.io_inflight_ && !m.header_complete_, "late CQE retires only");
    finish();
    observer.join();
    foreign.set_ring(driven);
    std::printf(" private-cursor-visible=%d", private_visible);
    return cancelled == Result::Started && start(true, true) == Result::Started &&
           reloadable() && !private_visible;
}

// An atomic group stays open for `duration` with nothing at the device, as behind a busy owner. The
// final save gives up after ten seconds, or at the operator's limit. The server lives on and the
// shutdown lock is free again, so SHUTDOWN NOSAVE still works (stall11 S2).
static bool pause_cut(Fixture& f, uint64_t duration, bool limited, bool fails) {
    std::atomic<bool> open{false};
    auto& s = f.server;
    s.atomic_apply_open(f.writer().id(), open);
    unsigned calls = 0;
    f.before_pass = [&] {
        if (s.snapshot().cuts_waited() && open) {
            if (calls++ == 0) clock_ns += duration;
            else s.atomic_apply_close(f.writer().id(), open);
        }
    };
    if (limited) s.set_shutdown_timeout(10);
    const auto r = f.start(true, true);
    check_save(calls, "delay inside drain");
    if (open) s.atomic_apply_close(f.writer().id(), open);
    f.finish();
    std::printf(" delay=%llu result=%u", (unsigned long long)duration, unsigned(r));
    if (!fails) return r == Result::Started && s.shutting_down() && f.reloadable();
    if (r != Result::Failed || s.shutting_down()) return false;
    std::string error;
    return s.shutdown(Server::ShutdownSave::NoSave, &f.writer(), &f.ring, error) ==
               Result::Started && s.shutting_down();
}

// The lines `body` writes to stderr that hold every word.
static std::vector<std::string> logged(const std::function<void()>& body,
                                       std::initializer_list<const char*> words) {
    FILE* log = tmpfile();
    const int old = dup(STDERR_FILENO);
    check_save(log && old >= 0 && dup2(fileno(log), STDERR_FILENO) >= 0, "log capture");
    body();
    fflush(stderr);
    dup2(old, STDERR_FILENO);
    close(old);
    rewind(log);
    char line[1024];
    std::vector<std::string> lines;
    while (fgets(line, sizeof(line), log))
        if (std::ranges::all_of(words, [&](const char* word) { return strstr(line, word); }))
            lines.push_back(line);
    fclose(log);
    return lines;
}

// The last fdatasync of a BGSAVE does not return for `duration`. Another IO meanwhile cancels that
// capture for the final save. A slow device is no reason to refuse the stop, only to report it.
static bool storage_pause(Fixture& f, uint64_t duration) {
    auto& s = f.server;
    std::atomic<bool> go{false}, answered{false};
    held_sync = &go;
    check_save(f.start(false) == Result::Started, "BGSAVE");
    // The sync is held on the thread for syncs, and the saving worker goes on (syncer.h). Its looks at
    // the clock are not those that this test waits for.
    std::thread saving([&] {
        reads_count = false;
        f.finish();
    });
    while (!sync_held) std::this_thread::yield();
    auto& foreign = s.thread(s.placement().ifid_threads().back());
    check_save(&foreign != &f.writer(), "distinct IO");
    Result cancelled{};
    std::string error;
    const auto reports = logged([&] {
        std::thread stop([&] {
            Ring ring;
            check_save(ring.init(64), "foreign issuer");
            cancelled = s.snapshot().cancel_for_shutdown(s, foreign, ring, error);
            answered = true;
        });
        auto sampled = [&] {
            const uint64_t from = readings;
            while (readings < from + 4 && !answered) std::this_thread::yield();
        };
        sampled();
        clock_ns += duration;
        sampled();
        go = true;
        stop.join();
    }, {"still waiting for the device"});
    saving.join();
    held_sync = nullptr;
    std::printf(" delay=%llu result=%u reports=%zu %s", (unsigned long long)duration,
                unsigned(cancelled), reports.size(), error.c_str());
    return cancelled == Result::Started && reports.size() == 1 &&
           f.start(true, true) == Result::Started && s.shutting_down() && f.reloadable();
}

static bool cron(Fixture& f, std::string_view fault) {
    auto& s = f.server;
    auto& m = s.snapshot();
    s.set_save_schedule({{1, 1}});
    s.shard(0).note_save_change();
    f.expire_save();
    if (fault == "open") std::filesystem::remove(f.directory);
    if (fault == "write") write_error = true;
    if (fault == "sync") sync_error = true;
    bool injected = false;
    f.before_pass = [&] {
        if (fault == "owner" && !injected) {
            m.fail(m.epoch(), "owner refused prepare");
            injected = true;
        }
    };
    auto pass = [&] { s.save_cron_pass(f.writer(), f.ring); f.finish(); };
    uint64_t attempts = 0;
    const size_t logs = logged([&] {
        pass();
        check_save(!snapshot_last_bgsave_ok() && m.epoch() == 1 && !sync_error && !write_error &&
                   (fault != "owner" || injected), "injected save failure");
        if (fault == "open") std::filesystem::create_directory(f.directory);
        clock_ns += second;
        pass();
        attempts = m.epoch();
        clock_ns += 60 * second;
        pass();
    }, {f.directory, "phase", "error"}).size();
    std::printf(" attempts-at-1s=%llu diagnostics=%zu", (unsigned long long)attempts, logs);
    return logs == 1 && attempts == 1 && m.epoch() == 2 && snapshot_last_bgsave_ok() &&
           f.reloadable();
}

namespace tomo {
struct PersistFixTest {
    // What a pass of the log's writer does about rewrites, and the capture it may start.
    static void pass(CoreConcurrencyTest& f) {
        auto& a = f.server.aof();
        a.maybe_schedule_auto_rewrite();
        // The next increment goes to the device first, on a thread of its own. The request stands meanwhile.
        for (;;) {
            a.maybe_start_rewrite(f.writer(), f.ring);
            if (!a.rewrite_scheduled() || !a.next_) break;
            std::this_thread::yield();
        }
        f.finish();
    }

    // A client move past withdrawal keeps the request and charges nothing. Every earlier balancer
    // stage gives way at once.
    static bool rewrite(CoreConcurrencyTest& f) {
        auto& a = f.server.aof();
        a.set_auto_rewrite_config(0, 0);
        check_save(a.request_rewrite(), "queued rewrite");
        f.stage(LbStage::ClientMoving);
        for (int i = 0; i < 5; ++i) pass(f);
        const bool retained = a.rewrite_scheduled() && !a.rewrite_in_progress() &&
                              !a.rewrite_failures() && !a.rewrite_completions();
        f.stage(LbStage::Idle);
        pass(f);
        unsigned done = a.base_size() && !a.rewrite_scheduled() && !a.rewrite_in_progress();
        for (auto stage : {LbStage::PlanReady, LbStage::IoDrain, LbStage::ExDrain,
                           LbStage::ClientDrain}) {
            check_save(a.request_rewrite(), "next rewrite");
            f.stage(stage);
            pass(f);
            done += !a.rewrite_scheduled() && !a.rewrite_in_progress() && a.last_rewrite_ok() &&
                    f.server.lb_stage() == LbStage::Idle;
            f.stage(LbStage::Idle);
        }
        std::printf(" retained=%d rewrites=%u started=%llu failures=%llu", retained, done,
                    (unsigned long long)a.rewrite_completions(),
                    (unsigned long long)a.rewrite_failures());
        return retained && done == 5 && a.rewrite_completions() == 5 && !a.rewrite_failures();
    }

    // Automatic rewrites. Only real failures arm Redis 7.4's delay (aofRewriteLimited): one minute
    // after the third, then doubling. A success ends it, and an explicit request ignores it.
    static bool backoff(CoreConcurrencyTest& f) {
        auto& a = f.server.aof();
        a.set_auto_rewrite_config(100, 1);
        const std::string directory = std::string(f.directory) + "/appendonlydir";
        auto starts = [&](uint64_t seconds) {
            clock_ns += seconds * second;
            a.rewrite_base_size_.store(1000);
            a.current_size_.store(1 << 20);
            const auto before = a.rewrite_completions();
            pass(f);
            return a.rewrite_completions() - before;
        };
        f.stage(LbStage::ClientMoving);
        for (int i = 0; i < 5; ++i) starts(1);
        f.stage(LbStage::Idle);
        const bool prompt = starts(1) == 1 && a.last_rewrite_ok() && !a.rewrite_failures();
        std::filesystem::rename(directory, directory + ".away");
        bool limited = starts(1) == 1 && starts(1) == 1 && starts(1) == 1 && !a.last_rewrite_ok();
        limited = limited && starts(59) == 0 && starts(1) == 1;
        limited = limited && starts(119) == 0 && starts(1) == 1;
        limited = limited && a.request_rewrite() && starts(0) == 1;
        std::filesystem::rename(directory + ".away", directory);
        const auto failures = a.rewrite_failures();
        const bool recovered = starts(8 * 60 - 1) == 0 && starts(1) == 1 && a.last_rewrite_ok() &&
                               !a.consecutive_rewrite_failures() && starts(1) == 1;
        std::printf(" prompt=%d limited=%d failures=%llu recovered=%d", prompt, limited,
                    (unsigned long long)failures, recovered);
        return prompt && limited && failures == 6 && recovered && a.rewrite_failures() == 6;
    }
};
}  // namespace tomo

// IO 0 reaches a boundary between CONFIG admission and the enable on the last IO. It
// must leave the frame unread both here and after the rendezvous, even if shard zero
// has not applied the scalar settings yet. No timed race or client traffic is needed.
bool Fixture::enable_boundary(bool combined) {
    auto& s = server;
    auto& a = s.aof();
    const auto tid = writer().id();
    check_save(!writer().shards().empty(), "CONFIG writer owns a shard");
    const auto sid = writer().shards().back()->id();
    check_save(tid && sid && !a.configured(), "separate boundary and CONFIG owners");
    if (!combined) a.set_fsync_policy(AppendFsyncPolicy::Always);
    Client barrier(-1), config(-1), writing(-1);
    barrier.set_ifid_thread(0);
    config.set_ifid_thread(tid);
    writing.set_ifid_thread(tid);
    // The other order already has a drain. CONFIG must refuse before parking anyone.
    s.database_boundary_begin(barrier, 0, 0);
    check_save(s.boundary_stage() == BoundaryStage::DatabaseIoDrain, "boundary first");
    check_save(!cfgfix_control_begin(s), "CONFIG excluded by drain");
    s.database_boundary_end(barrier, 0);

    std::vector<std::unique_ptr<IoLoop>> ios;
    for (uint32_t i = 0; i < s.nthreads(); ++i) {
        auto& io = ios.emplace_back(std::make_unique<IoLoop>());
        io->srv_ = &s;
        io->self_ = &s.thread(i);
        io->epoll_ = true;
        io->bind_fused_executor(owners[i].get());
    }
    check_save(ios[tid]->ring_.init(64), "CONFIG writer ring");
    writer().bind_io_context(ios[tid].get());
    std::vector<std::unique_ptr<Server::DebugSleepWorker>> members;
    auto& rendezvous = s.debug_sleep_coordinator();
    for (uint32_t i = 0; i < s.nthreads(); ++i)
        members.emplace_back(std::make_unique<Server::DebugSleepWorker>(rendezvous, i));

    Op op;
    op.reset();
    for (auto arg : {"CONFIG", "SET", "appendonly", "yes", "appendfsync", "always"}) {
        if (!combined && op.argc() == 4) break;
        check_save(op.push_arg(Slice(arg, std::strlen(arg))), "CONFIG arguments");
    }
    op.spec = command_lookup(op.arg(0));
    ScatterArenaPool pool;
    ScatterDispatch dispatch;
    check_save(op.spec && xshard_prepare(s, op, pool, tid, config.id(), dispatch) ==
                  ScatterPrepare::Ready && dispatch.nshards == s.nshards(), "all-shard CONFIG");
    op.attach_scatter_state(dispatch.state);

    std::vector<std::thread> peers;
    std::atomic<bool> done{false};
    bool armed = false;
    for (uint32_t i = 0; i < s.nthreads(); ++i) {
        if (i == tid) continue;
        peers.emplace_back([&, i] {
            while (!rendezvous.pending() && !done.load()) std::this_thread::yield();
            if (!rendezvous.pending()) return;
            if (i == 0) {
                armed = cfgfix_control_busy(s) && !a.configured();
                s.database_boundary_begin(barrier, 0, 0);
            }
            s.debug_sleep_poll(i);
        });
    }
    // As in Kind::AllShards, invoke the handler on the shared public Op.
    op.spec->handler(s.shard(sid), op);
    done.store(true);
    for (auto& peer : peers) peer.join();
    check_save(armed && a.initial_rewrite_pending() && a.rewrite_scheduled() &&
                   !cfgfix_control_busy(s), "enable crossed the boundary offer");
    s.database_boundary_begin(barrier, 0, 0);
    const bool held_before_zero = a.holding_replies();
    for (uint32_t i = 0; i < s.nshards(); ++i)
        if (int32_t(i) != sid) op.spec->handler(s.shard(i), op);
    check_save(!command_config_apply_reply(op), "CONFIG succeeded");
    op.detach_scatter_state();
    xshard_abandon_unpublished(dispatch.state, pool, tid);

    writer().add_client(&writing);
    Op* write = writing.rob().acquire<false>();
    check_save(write && write->push_arg(Slice("SET")), "write slot");
    write->spec = command_lookup(write->arg(0));
    writing.rob().publish();
    check_save(write->spec && a.defer_completion(tid, *write, &writing), "deferred write");
    unsigned notices = 0;
    auto finish_reply = [&] {
        a.finish_completions(tid, true, &notices,
            [](void* p, Client*) { ++*static_cast<unsigned*>(p); });
    };
    finish_reply();
    check_save(!notices && !multidb_io_drained(writer()) && a.completions_pending(tid) &&
                   !owners[tid]->owner_quiesced(), "write holds both drains until the manifest");
    const bool excluded = !s.database_boundary_active();
    PersistFixTest::pass(*this);
    finish_reply();
    const bool released = a.last_rewrite_ok() && !a.initial_rewrite_pending() &&
                          notices == 1 && multidb_io_drained(writer()) && !a.completions_pending(tid);
    s.database_boundary_begin(barrier, 0, 0);
    // Two passes per worker, with the coordinator last. No synthetic acknowledgements.
    for (auto stage : {BoundaryStage::DatabaseIoDrain, BoundaryStage::DatabaseExDrain}) {
        if (s.boundary_stage() != stage) break;
        for (auto it = ios.rbegin(); it != ios.rend(); ++it) {
            (*it)->boundary_pass_begin();
            (*it)->database_control_pass();
        }
    }
    const bool retried = s.database_boundary_begin(barrier, 0, 0);
    s.database_boundary_end(barrier, 0);
    writer().remove_client(&writing);
    writer().bind_io_context(nullptr);
    std::printf(" held-before-shard0=%d excluded=%d released=%d retried=%d",
                held_before_zero, excluded, released, retried);
    return held_before_zero && excluded && released && retried;
}

// Each command reaches the real dispatcher while a client move is past withdrawal.
static bool handoff() {
    struct Case {
        std::vector<std::string> command;
        bool waits, stops, saves;
        const char* reply;
    };
    bool all = true;
    for (const Case& c : {Case{{"SAVE"}, true, false, true, "+OK\r\n"},
                          Case{{"SHUTDOWN", "SAVE"}, true, true, true, ""},
                          Case{{"SHUTDOWN"}, true, true, true, ""},
                          Case{{"SHUTDOWN", "NOSAVE"}, false, true, false, ""},
                          Case{{"BGSAVE"}, false, false, true,
                               "+Background saving scheduled\r\n"}}) {
        auto fixture = std::make_unique<Fixture>();
        auto& f = *fixture;
        f.stage(LbStage::ClientMoving);
        bool unread = false;
        const auto reply = f.offer(c.command, unread, [&] { f.stage(LbStage::Idle); });
        f.stage(LbStage::Idle);
        if (!f.server.shutting_down()) {
            f.server.save_cron_pass(f.writer(), f.ring);
            f.finish();
        }
        const bool stopped = f.server.shutting_down(), saved = f.reloadable();
        const bool ok = unread == c.waits && stopped == c.stops && saved == c.saves &&
                        reply == c.reply;
        std::printf("\n  %s %s: %s waited=%d stopped=%d saved=%d reply=%s", c.command[0].c_str(),
                    c.command.size() > 1 ? c.command[1].c_str() : "", ok ? "ok" : "WRONG", unread,
                    stopped, saved, reply.substr(0, reply.find('\r')).c_str());
        all &= ok;
    }
    // Nobody holds these two back. A signal has no client, and a move claimed after the parser
    // looked is first seen by the command itself. The cron keeps the request until the move ends.
    for (bool signal : {true, false}) {
        auto fixture = std::make_unique<Fixture>();
        auto& f = *fixture;
        Op op;
        f.server.set_shutdown_policy(true, ShutdownSaveFlag);
        f.stage(LbStage::ClientMoving);
        if (signal) {
            check_save(f.server.request_signal_shutdown(true), "SIGINT");
        } else {
            check_save(op.push_arg(Slice("SHUTDOWN", 8)), "argument");
            op.spec = command_lookup(op.cmd_name());
            op.spec->handler(f.server.shard(0), op);
            op_materialise_code(op);
        }
        f.server.shutdown_from_cron(f.writer(), f.ring);
        const bool kept = f.server.signal_shutdown_pending() && !f.server.shutting_down() &&
                          !op.direct_len && !op.reply.size();
        f.stage(LbStage::Idle);
        f.server.shutdown_from_cron(f.writer(), f.ring);
        const bool stopped = f.server.shutting_down(), saved = f.reloadable();
        std::printf("\n  %s: kept=%d stopped=%d saved=%d", signal ? "signal" : "late claim", kept,
                    stopped, saved);
        all &= kept && stopped && saved;
    }
    return all;
}

static bool placement(Fixture& f) {
    bool ok = true;
    for (auto stage :
         {LbStage::PlanReady, LbStage::IoDrain, LbStage::ExDrain, LbStage::ClientDrain}) {
        f.stage(stage);
        auto result = f.start(false);
        std::printf(" stage%u=%u", unsigned(stage), unsigned(result));
        ok &= result == Result::Started && f.server.lb_stage() == LbStage::Idle;
        f.stage(LbStage::Idle);
        f.finish();
    }
    return ok && f.reloadable();
}

// Main enters its wait right after boot. Quiet service with the log open is not a stalled stop.
static bool idle(Fixture& f) {
    auto& map = f.server.databases();
    using Life = DatabaseMap::WorkerLifetime;
    std::vector<std::unique_ptr<Life>> lives;
    for (uint32_t i = 0; i < f.server.nthreads(); ++i)
        lives.push_back(std::make_unique<Life>(map, i));
    std::vector<std::thread> workers(f.server.nthreads());
    const auto lines = logged([&] {
        std::thread service([&] {
            for (int tick = 0; tick < 15; ++tick) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2 * Ring::kWaitTimeoutMs));
                clock_ns += second;
            }
            f.server.finish_shutdown();
            lives.clear();
        });
        map.join_workers(f.server, workers);
        service.join();
    }, {"shutdown"});
    std::printf(" lines=%zu", lines.size());
    return lines.empty();
}

// T0 has no phase of its own for the last file syncs. They end its capture phase.
template <class P> static constexpr P final_sync() {
    if constexpr (requires { P::Finalizing; })
        return P::Finalizing;
    else
        return P::Capture;
}

// Main's own wait for the stopping workers, one second per clock reading. The parent reads
// `elapsed` where the wait ends the process. All of it must hold in the single-database image too.
static uint64_t* elapsed;
bool Fixture::supervisor(std::string_view how) {
    auto& map = server.databases();
    using Life = DatabaseMap::WorkerLifetime;
    std::vector<std::unique_ptr<Life>> lives;
    for (uint32_t i = 0; i < server.nthreads(); ++i)
        lives.push_back(std::make_unique<Life>(map, i));
    std::vector<std::thread> workers(server.nthreads());
    auto& m = server.snapshot();
    // owners: captures are cancelled one by one. silent: a directory sync is out and does not come
    // back for 15 s. wedge: a worker with nothing to wait for just does not exit.
    const bool owners = how == "L.S09", wedge = how == "wedge";
    m.phase_.store(owners ? Phase::Failed : wedge ? Phase::Idle : final_sync<Phase>());
    server.finish_shutdown();
    const uint64_t begin = clock_ns;
    const auto reports = logged([&] {
        clock_hook = [&] {
            clock_ns += second;
            *elapsed = clock_ns - begin;
            const uint64_t at = *elapsed / second;
            if (at > 45) std::_Exit(2);
            if (wedge) return;
            if (owners && at % 2 == 0) m.owner_cancelled(m.epoch(), server.thread(0));
            if (!owners && at > 15) m.phase_.store(Phase::Idle);
            if (at > 16) lives.clear();
        };
        map.join_workers(server, workers);
        clock_hook = {};
    }, {"no progress"});
    m.phase_.store(Phase::Idle);
    std::printf(" reports=%zu", reports.size());
    return owners ? reports.empty()
                  : !wedge && reports.size() == 1 && strstr(reports[0].c_str(), "for the device");
}

// The log's last drain in real worker threads, behind the guards of run_fused_server. Either the
// final fdatasync does not return (log-silent, terminal), or one worker is still inside a command
// (command) or stays in its loop for no reason (log-wedge). The default shutdown-timeout, 0, sets
// no limit.
static bool drain(Fixture& f, std::string_view how) {
    auto& s = f.server;
    const bool command = how == "command", wedge = how == "log-wedge";
    const bool endless = how == "terminal" || wedge;
    std::atomic<bool> go{false};
    if (!command && !wedge) held_sync = &go;
    s.set_shutdown_timeout(how == "terminal" ? 20 : command ? 10 : 0);
    s.finish_shutdown();
    std::vector<std::thread> workers;
    for (uint32_t tid = 0; tid < s.nthreads(); ++tid)
        workers.emplace_back([&, tid] {
            DatabaseMap::WorkerLifetime database(s.databases(), tid);
            AofManager::WorkerLifetime log(s.aof(), tid);
            if ((!command && !wedge) || tid != 1) return;
            std::unique_ptr<Server::ClientWorkScope> running;
            if (command) running = std::make_unique<Server::ClientWorkScope>(s, tid);
            while (!go.load()) std::this_thread::yield();
        });
    const uint64_t begin = clock_ns;
    const auto reports = logged([&] {
        clock_hook = [&] {
            if (go.load()) return;  // the clock stands still while the threads finish
            clock_ns += second;
            *elapsed = clock_ns - begin;
            if (*elapsed > 45 * second) std::_Exit(2);
            if (!endless && *elapsed > 25 * second) go.store(true);
        };
        s.databases().join_workers(s, workers);
        clock_hook = {};
    }, {"no progress"});
    held_sync = nullptr;
    const bool drained = !s.aof().recording() && !s.aof().failed();
    std::printf(" reports=%zu drained=%d", reports.size(), drained);
    return drained && reports.size() == 1 &&
           strstr(reports[0].c_str(), command ? "for a worker" : "for the device");
}

static bool run(std::string_view name) {
    if (name == "handoff") return handoff();
    if (name == "enable-boundary" || name == "enable-both")
        return std::make_unique<Fixture>(false, false, true)->enable_boundary(name == "enable-both");
    const bool last_drain = name == "log-silent" || name == "command" || name == "terminal" ||
                            name == "log-wedge";
    auto fixture = std::make_unique<Fixture>(
        name == "L.S06", last_drain || name == "rewrite" || name == "backoff" || name == "idle");
    auto& f = *fixture;
    if (last_drain) return drain(f, name);
    if (name == "idle") return idle(f);
    if (name == "L.S07") return signals(f, false);
    if (name == "O.L03") return signals(f, true);
    if (name == "L.S06") return f.late_completion();
    if (name == "O.P06") return phase_race(f);
    if (name == "L.S09" || name == "silent" || name == "wedge") return f.supervisor(name);
    if (name == "K.P1") return storage_pause(f, 10 * second);
    if (name == "L.H03") return storage_pause(f, 60 * second);
    if (name == "below") return pause_cut(f, 10 * second - 1, false, false);
    if (name == "busy-owner") return pause_cut(f, 10 * second, false, true);
    if (name == "deadline") return pause_cut(f, 10 * second, true, true);
    if (name.starts_with("E.G01-")) return cron(f, name.substr(6));
    if (name == "C.C15") return placement(f);
    if (name == "rewrite") return PersistFixTest::rewrite(f);
    if (name == "backoff") return PersistFixTest::backoff(f);
    std::exit(2);
}

int main(int argc, char** argv) {
    unsigned failures = 0;
    check_save(command_registry_init(false, true), "commands");
    elapsed = static_cast<uint64_t*>(::mmap(nullptr, sizeof(*elapsed), PROT_READ | PROT_WRITE,
                                            MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    check_save(elapsed != MAP_FAILED, "shared clock");
    // The single-database image has its own wait for the workers, without a bound for a wedge.
    std::vector<const char*> names{"L.S09", "silent", "log-silent", "command", "terminal", "idle",
                                   "enable-boundary", "enable-both"};
    if (!kSingleDatabase)
        names.insert(names.begin(),
                     {"L.S07", "O.L03", "L.S06", "O.P06", "K.P1", "L.H03", "below", "busy-owner",
                      "deadline", "backoff", "E.G01-open", "E.G01-write", "E.G01-sync",
                      "E.G01-owner", "C.C15", "handoff", "rewrite", "wedge", "log-wedge"});
    for (const char* name : names) {
        if (argc > 1 && strcmp(name, argv[1])) continue;
        std::printf("%s", name);
        fflush(stdout);
        auto pid = fork();
        check_save(pid >= 0, "child");
        if (!pid) {
            alarm(15);
            std::exit(run(name) ? 0 : 1);
        }
        int status = 0;
        check_save(waitpid(pid, &status, 0) == pid, "wait");
        // The operator's 20 s end a silent stop with an error, not a crash and not sooner. A worker
        // that waits for nothing still ends the process, with the log open after 10 s.
        const bool wedge = !strcmp(name, "wedge"), log_wedge = !strcmp(name, "log-wedge");
        const bool ok = !strcmp(name, "terminal")
                            ? WIFEXITED(status) && WEXITSTATUS(status) == EXIT_FAILURE &&
                                  *elapsed >= 20 * second
                        : wedge || log_wedge
                            ? WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT &&
                                  *elapsed < 15 * second && (wedge || *elapsed >= 10 * second)
                            : status == 0;
        if (!ok) ++failures;
        std::printf(" %s status=%d", ok ? "PASS" : "FAIL", status);
        if (*elapsed) std::printf(" stopped-after=%llus", (unsigned long long)*elapsed / second);
        std::puts("");
        *elapsed = 0;
    }
    return failures ? 1 : 0;
}
