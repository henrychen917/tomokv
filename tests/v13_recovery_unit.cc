// E.A07 + L.S04. Post through real producers, fail the elected writer's fd, restore it,
// then read the replacement with the boot loaders. No network server or test hooks in product.
#include "v13_save_fixture.h"
#include <sys/wait.h>
#include <sys/stat.h>
#include <fcntl.h>

using namespace tomo;
namespace {
time_t elapsed;
bool lose_sync, renamed;
unsigned attempts;
AofManager* publishing;
constexpr unsigned client_id = 37;
}
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* t) {
    const int rc = __real_clock_gettime(id, t);
    if (!rc && id == CLOCK_MONOTONIC) t->tv_sec += elapsed;
    return rc;
}
extern "C" int __real_rename(const char*, const char*);
extern "C" int __wrap_rename(const char* from, const char* to) {
    const int rc = __real_rename(from, to);
    if (!rc && publishing && std::string_view(to).ends_with(".manifest")) renamed = true;
    return rc;
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
    if (renamed) {
        struct stat st{};
        check_save(!::fstat(fd, &st) && S_ISDIR(st.st_mode), "manifest directory sync");
        check_save(publishing->failed() && !publishing->local_ack(client_id),
                   "write fence and zero local credit through directory sync");
        renamed = false;
        ++attempts;
        if (std::exchange(lose_sync, false)) {
            errno = EIO;
            return -1;
        }
    }
    return __real_fsync(fd);
}

namespace tomo {
struct PersistFixTest {
    CoreConcurrencyTest f;
    Server& s = f.server;
    AofManager& a = s.aof();
    explicit PersistFixTest(bool uring) : f(uring, true) {}

    // Run the real handler and record its post-image, optionally leaving an owner buffer open.
    std::string run(Server& server, std::vector<std::string> args, bool post = true,
                    bool admitted = false) {
        Op op;
        op.reset();
        for (const auto& arg : args) check_save(op.push_arg(Slice(arg)), "argument");
        op.spec = command_lookup(op.arg(0));
        check_save(op.spec, "command");
        if (admitted || !server.aof().failed() || !server.aof().deny_command(op)) {
            op.hash = FlatStore::hash_key(op.arg(1));
            op.shard = server.router().shard_of(op.hash);
            auto& shard = server.shard(op.shard);
            shard.set_cached_now_ms(now_realtime_ms());
            if (admitted)
                check_save(shard.store().snapshot_prepare_write(op.hash, op.arg(1)) ==
                           FlatStore::SnapshotWriteResult::Ready, "snapshot write admission");
            op.spec->handler(shard, op);
            if (args.front() == "SET") {
                const auto id = server.worker_of_shard(op.shard);
                AofOwnerContext ctx{id, &f.ring, &server.thread(id).sig(), client_id};
                auto& producer = shard.store().aof();
                check_save(aof_record_local_op(shard, op, ctx) && (!post || producer.flush(ctx)),
                           "stage SET");
            }
        }
        op_materialise_code(op);
        return {op.reply.data(), op.reply.size()};
    }
    void put(std::string key, std::string value, bool post = true) {
        check_save(run(s, {"SET", key, value}, post) == "+OK\r\n", "write");
    }
    void drain() {
        while (a.pending_chunks() || a.io_inflight_) {
            if (a.recording()) {
                const auto progress = a.writer_pass(f.writer(), f.ring);
                check_save(progress || !a.pending_chunks() || a.io_inflight_ || !a.recording(),
                           "writer consumed its runnable producer");
            }
            f.ring.submit_and_reap();
            a.pump_io_completions(f.writer(), f.ring);
            if (!a.recording() && !a.io_inflight_) return;
        }
        check_save(!a.pending_chunks() && !a.io_inflight_, "writer settled");
    }
    void close_log() {
        put("before", "kept");
        drain();
        check_save(a.written_sequence_ && !a.failed(), "prefix");
        const int saved = dup(a.fd_);
        const int ro = open(a.file_path_.c_str(), O_RDONLY);
        check_save(ro >= 0 && saved >= 0 && dup2(ro, a.fd_) == a.fd_, "read-only writer");
        close(ro);
        put("failed", "once");
        put("queued", "two");
        put("unposted", "three", false);
        check_save(a.pending_chunks() >= 2, "at least two posted frames");
        drain();
        check_save(a.failed() && !a.recording() && a.last_write_errno_ == EBADF &&
                   a.posted_sequence() > a.written_sequence_ && !a.local_ack(client_id),
                   "real write failed behind a good prefix");
        check_save(dup2(saved, a.fd_) == a.fd_, "storage restored");
        close(saved);
        check_save(run(s, {"GET", "failed"}) == "$4\r\nonce\r\n" &&
                   run(s, {"SET", "denied", "x"}).starts_with("-MISCONF ") &&
                   run(s, {"PING"}).starts_with("-MISCONF ") &&
                   a.fsync_policy_conflict(AppendFsyncPolicy::Always), "failed commands and read");
    }
    void pass(const char* admitted = nullptr, bool fail_again = false) {
        a.writer_pass(f.writer(), f.ring);
        if (admitted) {
            check_save(s.snapshot().phase() == SnapshotManager::Phase::Capture &&
                       a.failed() && a.recording() && !a.local_ack(client_id) &&
                       run(s, {"SET", "denied", "x"}).starts_with("-MISCONF "), "private capture");
            if (fail_again) {
                int ro = open(a.file_path_.c_str(), O_RDONLY);
                check_save(ro >= 0 && dup2(ro, a.fd_) == a.fd_, "private IO failure");
                close(ro);
            }
            // An effect already admitted at the cut must land in the new increment.
            check_save(run(s, {"SET", admitted, "live"}, true, true) == "+OK\r\n", "post-cut SET");
            // The fixture only steps snapshot_control_pass. Complete the owner flush as
            // ExLoop::aof_flush_pass does, after verifying no owner buffer remains.
            for (uint32_t tid = 0; tid != s.nthreads(); ++tid) {
                for (auto* shard : s.thread(tid).shards())
                    check_save(!shard->store().aof().has_pending(), "owner posted");
                check_save(!a.finish_completions(tid, true, nullptr,
                                                 [](void*, Client*) { std::abort(); }),
                           "no waiting command");
            }
            drain();
            check_save(a.failed() && a.recording() != fail_again && !a.local_ack(client_id),
                       "private post never releases the fence");
        }
        f.finish();
        f.progress();
    }
    void restart(bool after, bool manual) {
        std::unique_ptr<SnapshotLoadPlan> base;
        std::vector<std::unique_ptr<AofReplayPlan>> increments;
        std::string warning, error;
        check_save(aof_read_recovery(s.cfg(), s.nshards(), base, increments, warning, error)
                   && warning.empty() && base && increments.size() == 1, "boot recovery plan");
        auto fresh = std::make_unique<Server>();
        auto cfg = s.cfg();
        cfg.appendonly = false;
        check_save(fresh->prepare_boot(cfg) && fresh->init(cfg), "fresh stores");
        // FUNCTION metadata restores into the command server bound by the boot loader.
        command_bind_server(fresh.get());
        const auto& incr = *increments.front();
        for (auto tid : fresh->placement().ex_threads()) {
            auto& owner = fresh->thread(tid);
            check_save(snapshot_load_owned(*base, *fresh, owner, error) &&
                       aof_load_owned(incr, *fresh, owner, error), "restart loaders");
        }
        command_bind_server(&s);
        check_save(run(*fresh, {"GET", "before"}) == "$4\r\nkept\r\n" &&
                   run(*fresh, {"GET", "failed"}) == "$4\r\nonce\r\n" &&
                   run(*fresh, {"GET", "queued"}) == "$3\r\ntwo\r\n" &&
                   run(*fresh, {"GET", "unposted"}) == "$5\r\nthree\r\n" &&
                   run(*fresh, {"GET", "denied"}) == "$-1\r\n", "exact live cut");
        check_save(!incr.order_cut_records && !incr.groups_skipped &&
                   run(*fresh, {"GET", "carried"}) == (manual ? "$4\r\nlive\r\n" : "$-1\r\n") &&
                   run(*fresh, {"GET", "during"}) == (after && manual ? "$4\r\nlive\r\n" : "$-1\r\n") &&
                   incr.replayed_records == unsigned(after) * (1 + unsigned(manual)) &&
                   run(*fresh, {"GET", "after"}) == (after ? "$3\r\nnew\r\n" : "$-1\r\n"),
                   "no old suffix in the replacement increment");
    }
    bool late_sync() {
        a.set_fsync_policy(AppendFsyncPolicy::No);
        put("late", "sync");
        drain();
        a.set_fsync_policy(AppendFsyncPolicy::Everysec);
        elapsed += 2;
        const int saved = dup(a.fd_);
        check_save(saved >= 0 && !close(a.fd_), "closed sync target");
        a.writer_pass(f.writer(), f.ring);
        check_save(a.io_inflight_ == 1 && a.everysec_fsync_inflight_, "real everysec sync");
        while (!io_uring_cq_ready(f.ring.raw())) f.ring.submit_and_reap();
        check_save(dup2(saved, a.fd_) == a.fd_, "fresh descriptor before late CQE");
        close(saved);
        std::string error;
        const bool accepted = a.runtime_disable(f.writer(), f.ring, error);
        check_save(a.failed() && a.last_write_errno_ == EBADF, "failed sync delivered");
        if (accepted || !a.configured() || error != "AOF producers could not drain" ||
            a.durable_sequence_ >= a.posted_sequence()) {
            std::puts("FAIL late sync error mistaken for a drained log");
            return false;
        }
        std::puts("PASS late sync error refused without durability credit");
        return true;
    }
    bool recovery(bool manual) {
        a.set_fsync_policy(manual ? AppendFsyncPolicy::No : AppendFsyncPolicy::Everysec);
        close_log();
        publishing = &a;
        if (manual) {
            if (!a.request_rewrite()) {
                std::puts("FAIL L.S04 BGREWRITEAOF refused after storage returned");
                return false;
            }
            pass("carried", true);
            check_save(attempts == 0 && a.failed() && !a.recording() && !a.last_rewrite_ok() &&
                       a.secondary_failures_ && a.persistence_report().refused && a.request_rewrite(),
                       "private frame failure retains refusal evidence");
            lose_sync = true;
            pass();
            check_save(attempts == 1 && !lose_sync && !a.last_rewrite_ok() && a.failed() &&
                       !a.local_ack(client_id) && a.persistence_report().refused &&
                       a.last_write_errno_ == EBADF &&
                       a.fsync_policy_conflict(AppendFsyncPolicy::Always), "uncertain manifest");
            restart(false, manual);
            check_save(!a.fsync_policy_conflict(AppendFsyncPolicy::Everysec), "everysec allowed");
            a.set_fsync_policy(AppendFsyncPolicy::Everysec);
            check_save(a.request_rewrite(), "manual retry");
            pass("during");
        } else {
            for (elapsed = 0; elapsed <= 5 && a.failed(); ++elapsed) pass();
            if (a.failed()) {
                std::printf("FAIL E.A07 still fenced after 5 s, attempts=%u\n", attempts);
                return false;
            }
        }
        publishing = nullptr;
        check_save(attempts == 1 + unsigned(manual) && !a.failed() && a.recording() &&
                   a.last_rewrite_ok() && !a.pending_chunks() && a.local_ack(client_id) != manual &&
                   a.durable_sequence_ + unsigned(manual) == a.posted_sequence() &&
                   a.written_sequence_ == a.posted_sequence() &&
                   !a.fsync_policy_conflict(AppendFsyncPolicy::Always), "durable reopen");
        check_save(!a.persistence_report().refused, "replacement covers refused posts");
        for (unsigned sid = 0; sid < s.nshards(); ++sid)
            check_save(!s.shard(sid).store().aof().has_pending(), "old buffers retired");
        for (unsigned tid = 0; tid < s.nthreads(); ++tid)
            check_save(a.consumed(tid) && a.chunk_in_[tid].buffered == a.chunk_in_[tid].published,
                       "no held producer receipt");
        a.set_fsync_policy(AppendFsyncPolicy::Always);
        put("after", "new");
        drain();
        check_save(a.local_ack(client_id) && a.durable_sequence_ == a.posted_sequence(),
                   "fresh record synced");
        restart(true, manual);
        std::string error;
        check_save(a.runtime_disable(f.writer(), f.ring, error) && !a.configured(), "disable");
        std::puts(manual ? "PASS L.S04 manual, second failure, policy, restart, disable" :
                           "PASS E.A07 automatic, restart, disable");
        return true;
    }
};
}  // namespace tomo

int main(int argc, char**) {
    check_save(command_registry_init(false, true), "commands");
    if (argc > 1) {
        alarm(30);
        return !std::make_unique<PersistFixTest>(true)->late_sync();
    }
    int failures = 0;
    for (bool uring : {false, true}) for (bool manual : {false, true}) {
        std::printf("%s %s ", uring ? "uring" : "normal", manual ? "no" : "everysec");
        std::fflush(nullptr);
        const auto pid = fork();
        check_save(pid >= 0, "fork");
        if (!pid) {
            alarm(30);
            const bool ok = std::make_unique<PersistFixTest>(uring)->recovery(manual);
            std::fflush(nullptr);
            _exit(!ok);
        }
        int status;
        check_save(waitpid(pid, &status, 0) == pid, "wait");
        if (!WIFEXITED(status) || WEXITSTATUS(status)) {
            std::printf("child status=%d\n", status);
            ++failures;
        }
    }
    return failures != 0;
}
