// Exercise the real private writer, including the callbacks for both kernel request kinds.
// -DV13_WRITER_BASE compiles the same schedules against the T0 source for the failing-before run.
#include "src/persist/aof.cc"
#include "src/core/ex_loop.h"
#include <sys/wait.h>

namespace {
int fault_fd = -1;
unsigned writes, truncates, syncs;
bool deny_truncate, deny_sync;
std::atomic<bool> hold_header, deny_header, release_header;
std::atomic<int> held_header{-1};
std::thread::id test_writer;
// A ring whose kernel is this test: entries run in submission order, a severed link cancels its
// sync, and `delay` or `hard_error` stand in for the device and for a dead ring.
struct Submission {
    io_uring_sqe sq[8]{};
    io_uring_cqe cq[8]{};
    unsigned sent{}, head{}, tail{}, flags{}, calls{}, delay{}, nops{}, syncs{};
    bool hard_error{}, hold_syncs{};
    int fail_sync{};
    std::vector<io_uring_sqe> held;  // syncs that the device has not answered yet
    void bind(io_uring* r) {
        r->sq.sqes = sq;
        r->sq.khead = &sent;
        r->sq.kflags = &flags;
        r->sq.ring_entries = std::size(sq);
        r->sq.ring_mask = std::size(sq) - 1;
        r->cq.cqes = cq;
        r->cq.khead = &head;
        r->cq.ktail = &tail;
        r->cq.ring_entries = std::size(cq);
        r->cq.ring_mask = std::size(cq) - 1;
    }
    int enter(io_uring* r) {
        ++calls;
        if (hard_error) {
            // Returning a real completion later would hide an infinite retry.
            if (calls > 2) std::_Exit(77);
            return -EIO;
        }
        if (calls <= delay) return calls == 1 ? -EINTR : -ETIME;
        while (sent < r->sq.sqe_tail || (!hold_syncs && !held.empty())) {
            io_uring_sqe s;
            if (!hold_syncs && !held.empty()) {
                s = held.front();
                held.erase(held.begin());
            } else {
                s = sq[sent++ & r->sq.ring_mask];
                syncs += s.opcode == IORING_OP_FSYNC;
                if (s.opcode == IORING_OP_FSYNC && hold_syncs) {
                    held.push_back(s);
                    continue;
                }
            }
            auto& c = cq[tail++ & r->cq.ring_mask];
            c.user_data = s.user_data;
            if (s.opcode == IORING_OP_FSYNC) {
                c.res = fail_sync ? -1 : ::fdatasync(s.fd);
                if (fail_sync) errno = fail_sync;
            }
            else if (s.opcode == IORING_OP_NOP)
                c.res = 0, ++nops;
            else {
                if (s.opcode != IORING_OP_WRITEV) std::_Exit(78);
                c.res = ::pwritev(s.fd, reinterpret_cast<iovec*>(s.addr), s.len, s.off);
            }
            if (c.res < 0) c.res = -errno;
        }
        return tail - head;
    }
};
Submission* active;
}
extern "C" int __wrap_io_uring_submit_and_wait_timeout(io_uring* ring, io_uring_cqe**,
                                                        unsigned, __kernel_timespec*, sigset_t*) {
    return active->enter(ring);
}
extern "C" int __wrap_io_uring_submit_and_get_events(io_uring* ring) {
    return active->enter(ring);
}
extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int fd, const void* bytes, size_t length) {
    if (hold_header && length == tomo::kFileHeaderBytes && !std::memcmp(bytes, "TOMOAOF", 7)) {
        if (std::this_thread::get_id() == test_writer) std::_Exit(79);
        held_header = fd;
        while (!release_header) std::this_thread::yield();
        if (deny_header) {
            errno = ENOSPC;
            return -1;
        }
    }
    return __real_write(fd, bytes, length);
}
extern "C" ssize_t __real_writev(int, const iovec*, int);
extern "C" ssize_t __wrap_writev(int fd, const iovec* vec, int count) {
    if (fd == fault_fd) {
        if (++writes == 1) return ::write(fd, vec[0].iov_base, 1);
        if (writes == 2) { errno = ENOSPC; return -1; }
    }
    return __real_writev(fd, vec, count);
}
extern "C" int __real_ftruncate(int, off_t);
extern "C" int __wrap_ftruncate(int fd, off_t len) {
    if (fd == fault_fd && ++truncates && deny_truncate) { errno = EIO; return -1; }
    return __real_ftruncate(fd, len);
}
extern "C" int __real_fdatasync(int);
extern "C" int __wrap_fdatasync(int fd) {
    if (fd == fault_fd && ++syncs && deny_sync) { errno = EIO; return -1; }
    return __real_fdatasync(fd);
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
    if (fd == fault_fd && ++syncs && deny_sync) { errno = EIO; return -1; }
    return __real_fsync(fd);
}

#define V13_LOG_CASES "v13_writer_cases.inc"
#include "v13_writer_fixture.h"

namespace tomo {
struct CoreConcurrencyTest {
    static void shutdown_undecided() {
        PersistFixTest f;
        PersistFixTest::place_owners(f.server.topo_, f.server.placement_);
        f.shutdown_undecided();
    }
    static void freeze_and_move(bool rewrite) {
        PersistFixTest f;
        auto& server = f.server;
        PersistFixTest::place_owners(server.topo_, server.placement_);
        Config cfg;
        cfg.shards = 2;
        cfg.appendonly = true;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.appendfsync = AppendFsyncPolicy::No;
        cfg.read_local = 0;
        cfg.save.clear();
        require(server.init(cfg), "serverless owners");
        // Keep the writer on the other worker. No worker threads are started.
        require(f.aof.writer_tid() == 1, "remote writer");
        f.open_log();
        auto& producer = server.thread(0);
        auto& writer = server.thread(1);
        require(producer.init_task_inbox_local_fused(), "inbox");
        ExLoop loop;
        loop.srv_ = &server;
        loop.self_ = &producer;
        loop.aof_manager_ = &f.aof;
        g_ring_epoll_mode = true;
        require(loop.ring_.init(8), "owner eventfd");
        auto* shard = producer.shards().at(0);
        auto& log = shard->store().aof();
        log.init(&f.aof, shard->id(), 0);
        AofOwnerContext context{0, &loop.ring_, &producer.sig()};
        require(loop.owner_quiesced(), "idle transfer allowed");
        const auto capacity = f.room(0);
        require(capacity > 0, "initial space");
        for (uint32_t i = 0; i < capacity; ++i)
            require(log.record_delete(Slice("old")) && log.flush(context), "fill channel");
        require(!f.room(0) && !log.has_pending(), "posted but unconsumed");
        if (rewrite)
            check(!loop.owner_quiesced(), "O.P01/C.C13 ExDrain waits for writer consumption");
        std::string large(kAofChunkBytes, 'z');
        require(log.record_delete(Slice(large.data(), large.size())) && log.has_pending(),
                "stage large delete");
        f.rewriting(rewrite);
        auto& snap = server.snapshot();
        snap.epoch_.store(1);
        snap.phase_.store(SnapshotManager::Phase::Freeze);
        loop.snapshot_manager_ = &snap;
        loop.snapshot_epoch_ = 1;
        loop.snapshot_owner_state_ = ExLoop::SnapshotOwnerState::Prepared;
        loop.snapshot_control_pass();
        require(producer.sig().full_events && log.has_pending(), "publication blocked");
        if (!rewrite) {
            check(snap.frozen_owners_.load() == 1,
                  "adjacent control, a save without a segment switch does not wait for the log");
            snap.phase_.store(SnapshotManager::Phase::Idle);
            loop.snapshot_owner_state_ = ExLoop::SnapshotOwnerState::None;
            loop.snapshot_manager_ = nullptr;
            while (f.aof.pending_chunks() || log.has_pending()) {
                (void)f.aof.writer_pass(writer, f.ring, true);
                (void)log.flush(context);
            }
            return;
        }
        for (int pass = 0; pass < 5; ++pass) loop.snapshot_control_pass();
        check(!snap.frozen_owners_.load() && loop.snapshot_blocks_tasks(),
              "K.P2 no Freeze ACK while channel full, no task after the cut");
        // A strict tail can cross another byte-credit boundary. Run an
        // owner turn after each return and prove the last post was consumed.
        while (f.aof.pending_chunks()) {
            require(f.aof.writer_pass(writer, f.ring, true), "writer progress");
            loop.snapshot_control_pass();
            check(!log.has_pending() || !snap.frozen_owners_.load(),
                  "no Freeze ACK with a private suffix after a credit return");
        }
        auto plan = f.replay();
        check(!log.has_pending() && snap.frozen_owners_.load() == 1 && plan &&
              plan->replayed_records == capacity + 1, "K.P2 replay includes one large tail");
        snap.phase_.store(SnapshotManager::Phase::Idle);
        loop.snapshot_owner_state_ = ExLoop::SnapshotOwnerState::None;
        loop.snapshot_manager_ = nullptr;
        check(!log.has_pending() && loop.owner_quiesced(), "consumption permits ExDrain");
        // A closed log consumes nothing more. It must not hold every later shard move.
        require(log.record_delete(Slice("late")) && log.flush(context), "last post");
        f.aof.fail("fixture failure", EIO);
        check(loop.owner_quiesced(), "O.P01 a closed log releases the move barrier");
    }
};
}

int main(int argc, char**) {
    using namespace tomo;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 1) {
        PersistFixTest{}.reset_race();
        return failures != 0;
    }
    PersistFixTest{}.short_frame(false, false);
    PersistFixTest{}.short_frame(true, false);
    PersistFixTest{}.short_frame(true, true);
    PersistFixTest{}.control_failure();
    for (unsigned index : {1u, 2u}) PersistFixTest{}.marker_alloc(index);
    PersistFixTest{}.staged_prefix();
    PersistFixTest{}.sync_target();
    PersistFixTest{}.linked_sync();
    PersistFixTest{}.severed_sync();
    PersistFixTest{}.physical_prefix();
    PersistFixTest{}.late_sync(false);
    PersistFixTest{}.late_sync(true);
    CoreConcurrencyTest::shutdown_undecided();
    PersistFixTest{}.shutdown_sync();
    PersistFixTest{}.disable_sync();
    PersistFixTest{}.mark_late_write();
    PersistFixTest{}.mark_missing();
    PersistFixTest{}.create_increment();
    for (int fail : {0, 1, 2}) PersistFixTest{}.turn(fail);
    for (bool sync : {false, true}) PersistFixTest{}.control_wait(sync);
    CoreConcurrencyTest::freeze_and_move(true);
    CoreConcurrencyTest::freeze_and_move(false);
    return failures != 0;
}
