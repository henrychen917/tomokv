// Replay the same traces on the parent and candidate. Only the submission queue and the
// completion schedule are synthetic. The two real writers, syncs and recovery readers run here.
#include "src/core/server.h"
#include "src/core/ex_loop.h"
#include <array>
#include <deque>
#include <atomic>
#include <functional>
#include <sys/uio.h>
#include <thread>

namespace {
constexpr int iov_limit = 8;
uint64_t tick = 1000000000;
unsigned calls, largest, fail_write;
// slow_write: a write of this thread takes that long by the clock, one of another thread waits for `go`.
uint64_t slow_ns;
std::atomic<int> aside{0}, go{0};
const std::thread::id here = std::this_thread::get_id();
#if TOMO_STRICT_BUILD
constexpr bool strict = true;
#else
constexpr bool strict = false;
#endif
#if TOMO_STRICT_BUILD
std::function<void()> on_clock;
#endif
}
extern "C" long __real_sysconf(int);
extern "C" long __wrap_sysconf(int name) {
    return name == _SC_IOV_MAX ? iov_limit : __real_sysconf(name);
}
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    if (id != CLOCK_MONOTONIC) return __real_clock_gettime(id, ts);
#if TOMO_STRICT_BUILD
    if (on_clock) on_clock();
#endif
    *ts = {time_t(tick / 1000000000), long(tick % 1000000000)};
    return 0;
}
extern "C" ssize_t __real_writev(int, const iovec*, int);
extern "C" ssize_t __wrap_writev(int fd, const iovec* vec, int count) {
    if (std::this_thread::get_id() != here) {
        ++aside;
        while (!go) std::this_thread::yield();
        if (go > 0) return __real_writev(fd, vec, count);
        if (aside > 1) {
            errno = ENOSPC;
            return -1;
        }
        const iovec first{vec[0].iov_base, 1};  // a byte, and then the device is full
        return __real_writev(fd, &first, 1);
    }
    tick += slow_ns;
    ++calls;
    largest = std::max(largest, unsigned(count));
    if (fail_write && !--fail_write) {
        errno = ENOSPC;
        return -1;
    }
    if (fail_write) {
        if (count != iov_limit) std::abort();
        iovec prefix[]{vec[0], vec[1], {vec[2].iov_base, 1}};
        return __real_writev(fd, prefix, 3);
    }
    return __real_writev(fd, vec, count);
}

#define V13_LOG_CASES "v13_storageio_log.inc"
#include "fixed_window.h"
#include "v13_writer_fixture.h"

namespace tomo {
struct CoreConcurrencyTest : PersistFixTest {
    using Phase = SnapshotManager::Phase;
    SnapshotManager& snap = server.snapshot();
    std::string final;
    std::array<io_uring_sqe, 128> entries{};
    unsigned head = 0, cq_head = 0, cq_tail = 0;
    std::deque<io_uring_sqe> device;

    void setup(PersistIoEngine engine, AppendFsyncPolicy policy, unsigned depth = 8) {
        begin(engine, policy);
        auto* r = ring.raw();
        r->sq.sqes = entries.data();
        r->sq.khead = &head;
        r->sq.ring_entries = depth;
        r->sq.ring_mask = depth - 1;
        r->cq.ring_entries = depth;
        r->cq.ring_mask = depth - 1;
        r->cq.khead = &cq_head;
        r->cq.ktail = &cq_tail;
        final = std::string(file) + ".snapshot";
        snap.init(2, 2, 1, "build", "private", engine);
        snap.final_path_ = final;
        snap.temp_path_ = final + ".tmp";
        snap.active_dir_ = "build";
        snap.fd_ = ::open(snap.temp_path_.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
        snap.writer_->image_epoch = 1;
        snap.epoch_.store(1);
        snap.writer_tid_.store(0);
        snap.writer_ring_.store(&ring);
        snap.phase_.store(Phase::Capture);
        require(snap.fd_ >= 0 && snap.write_header_normal(), "snapshot file header");
        snap.header_complete_ = true;
    }
    ~CoreConcurrencyTest() { if (!final.empty()) ::unlink(final.c_str()); }
    bool section(unsigned sid, unsigned seq, bool last, size_t bytes = 1) {
        auto c = std::make_unique<SnapshotChunk>();
        c->sid = sid;
        c->sequence = seq;
        if (!seq) c->flags |= SnapshotFrameBegin;
        if (last) c->flags |= SnapshotFrameEnd;
        c->bytes.assign(bytes, 'A' + seq);
        const bool ok = snap.post_chunk(sid, c, ring, owner.sig());
        require(bool(c) != ok, "one owner of the section");
        return ok;
    }
    void submit() {
        auto& sq = ring.raw()->sq;
        require(sq.sqe_tail - head <= sq.ring_entries, "SQ capacity");
        while (head != sq.sqe_tail) device.push_back(entries[head++ & sq.ring_mask]);
        sq.sqe_head = head;
    }
    void complete(unsigned limit = UINT_MAX, int error = 0) {
        require(!device.empty(), "outstanding completion");
        auto s = device.front();
        device.pop_front();
        int result = error;
        if (!error && s.opcode == IORING_OP_FSYNC)
            result = ::fsync(s.fd);
        else if (!error) {
            require(s.opcode == IORING_OP_WRITEV, "frame operation");
            const auto* v = reinterpret_cast<iovec*>(s.addr);
            std::vector<iovec> vec;
            for (unsigned i = 0; i < s.len && limit; ++i) {
                auto n = std::min<size_t>(limit, v[i].iov_len);
                vec.push_back({v[i].iov_base, n});
                limit -= n;
            }
            result = ::pwritev(s.fd, vec.data(), vec.size(), s.off);
            require(result > 0, "frame bytes reached disk");
        }
        void* request = ur_ptr<void>(s.user_data);
        if (ur_kind(s.user_data) == UrKind::AofIo)
            aof.on_io_complete(owner, ring, request, result);
        else {
            require(ur_kind(s.user_data) == UrKind::SnapshotIo, "snapshot completion");
            snap.on_io_complete(owner, ring, request, result);
        }
        submit();
    }
    void cold() {
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        unsigned log = 0, image = 0;
        while (log < 65 && post(0, log, true)) ++log;
        while (image < 65 && section(0, image, false, kSnapshotChunkBytes)) ++image;
        require(log && image && owner.sig().full_events, "two channels backpressured");
        std::printf("cold queued payload=%u+%u\n", log*kAofChunkBytes, image*kSnapshotChunkBytes);
        check(log == 1 && image == 1, "K.P3 one full initial credit per producer and stream");
    }
    void thin() {
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        constexpr unsigned hot = 40;
        for (unsigned i = 0; i < hot; ++i)
            require(post(0, i) && section(0, i, i + 1 == hot), "thin hot frames");
        require(post(1, 0) && section(1, 0, true), "thin peer");
        calls = largest = 0;
        auto log = aof.writer_pass(owner, ring);
        auto image = snap.writer_pass(owner, ring);
        std::printf("thin first turn=%u+%u writes=%u max_iov=%u\n", log, image, calls, largest);
        check(log && image && log <= iov_limit/2 && image <= iov_limit/2,
              "L.H05 turn follows actual IOV limit");
        check(calls == 2 && largest == iov_limit, "K.P3 packed syscall frames");
        tick += 100;
        aof.writer_pass(owner, ring);
        snap.writer_pass(owner, ring);
        check(!queued(1) && !snap.writer_->channels[1].depth(), "L.H05 peer by second turn");
        snap.finished_owners_.store(1);
        for (unsigned i = 0; i <= hot && (aof.pending_chunks() || snap.in_progress()); ++i) {
            tick += 100;
            aof.writer_pass(owner, ring, true);
            snap.writer_pass(owner, ring, true);
        }
        std::string error;
        auto snapshot = snapshot_read_plan(final.c_str(), 2, error);
        auto plan = replay();
        std::vector<uint8_t> expected;
        for (unsigned i = 0; i < hot; ++i) expected.push_back('A' + i);
        check(snapshot && stream_bytes(*snapshot, 0) == expected &&
              stream_bytes(*snapshot, 1) == std::vector<uint8_t>{'A'} && plan &&
              plan->replayed_records == hot + 1 && !aof.pending_chunks(),
              "bounded final drain, both native readers");
    }
    void paused() {
        setup(PersistIoEngine::Uring, AppendFsyncPolicy::No);
        for (unsigned i = 0; i < 6; ++i) {
            require(post(0, i) && section(0, i, false), "stalled media arrivals");
            tick += 1000000;
            aof.writer_pass(owner, ring, true);
            snap.writer_pass(owner, ring, true);
            submit();
        }
        std::printf("stalled pending=%u+%u queued=%u+%u\n", requests(), snap.io_inflight_,
                    queued(0), snap.writer_->channels[0].depth());
        check(requests() == 1 && snap.io_inflight_ == 1 && device.size() == 2,
              "K.P3 no credit growth without return, even on drain");
        snap.fail(1, "cancel held frame");
        snap.cancelled_owners_.store(1);
        snap.writer_pass(owner, ring);
        check(snap.in_progress() && snap.requests_pending(), "cancellation waits for DMA");
        while (!device.empty()) complete();
        for (unsigned i = 0; i < 6 && snap.in_progress(); ++i) snap.writer_pass(owner, ring, true);
        for (int i = 0; i < 12 && aof.pending_chunks(); ++i) {
            tick += 10;
            aof.writer_pass(owner, ring, true);
            submit();
            while (!device.empty()) complete();
        }
        auto plan = replay();
        check(!snap.in_progress() && !snap.requests_pending() && snap.fd_ == -1 &&
              ::access(final.c_str(), F_OK) != 0 && plan && plan->replayed_records == 6,
              "cancel recovers credits after last CQE, surviving stream replays");
    }
    void cancel_queue() {
        setup(PersistIoEngine::Uring, AppendFsyncPolicy::No);
        require(section(0, 0, false), "one device frame");
        snap.writer_pass(owner, ring);
        submit();
        for (unsigned i = 1; i <= 5; ++i) require(section(0, i, false), "resident suffix");
        require(device.size() == 1 && snap.writer_->channels[0].depth() == 5,
                "one DMA request and five queued frames");
        snap.fail(1, "cancel resident suffix");
        snap.cancelled_owners_.store(1);
        complete();
        const auto retired = snap.writer_pass(owner, ring, true);
        const auto left = snap.writer_->channels[0].depth();
        std::printf("cancel first pass retired=%u remaining=%u\n", retired, left);
        check(retired == iov_limit / 2 && left == 1 && snap.writer_runnable(owner.id()),
              "cancellation retires one bounded turn and stays runnable");
        for (unsigned i = 0; i < 6 && snap.in_progress(); ++i) snap.writer_pass(owner, ring);
        check(!snap.in_progress() && !snap.requests_pending() && snap.fd_ == -1 &&
              !snap.writer_->channels[0].depth() && ::access(final.c_str(), F_OK),
              "cancelled suffix retires before Idle without publication");
    }
    void partial() {
        setup(PersistIoEngine::Uring, AppendFsyncPolicy::Always, 16);
        for (unsigned i = 0; i < 4; ++i)
            require(post(0, i) && section(0, i, i == 3), "four frame batch");
        aof.writer_pass(owner, ring);
        snap.writer_pass(owner, ring);
        submit();
        require(device.size() >= 3 && device[0].flags & IOSQE_IO_LINK, "linked sync");
        check(device.size() == 3 && device[0].len == iov_limit && device[2].len == iov_limit,
              "K.P3 one vectored write per stream, one sync");
        complete(82);  // through the first 40+41 byte log frame into the next header
        complete(0, -ECANCELED);
        require(!written() && !durable(), "severed sync holds receipt");
        complete(34);  // through one snapshot frame and into the next when packed
        while (!device.empty()) complete();
        require(section(1, 0, true, 0), "empty last section");
        snap.finished_owners_.store(1);
        for (int i = 0; i < 12 && (snap.in_progress() || !durable()); ++i) {
            tick += 100;
            aof.writer_pass(owner, ring, true);
            snap.writer_pass(owner, ring, true);
            submit();
            while (!device.empty()) complete();
        }
        auto plan = replay();
        std::string error;
        auto image = snapshot_read_plan(final.c_str(), 2, error);
        check(plan && plan->replayed_records == 4 && written() == 4 && durable() == 4 &&
              image && stream_bytes(*image, 0) == std::vector<uint8_t>({'A','B','C','D'}) &&
              stream_bytes(*image, 1).empty() && snap.writer_->completed_frames == 5,
              "short cross-frame writes, resync and empty section replay");
    }
    // Two logical shards use one producer. Stop after a large prefix, run the
    // writer, then offer the other shard before the tail (also possible at stop).
    void interrupted_large() {
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        AofProducer a, b;
        a.init(&aof, 0, 0);
        b.init(&aof, 1, 0);
        AofOwnerContext ctx{0, &ring, &owner.sig()};
        // Nine frames: more than the channel's credit and more than one write of the writer.
        constexpr unsigned capacity = 8;
        std::string large(kAofChunkBytes * capacity, 'x');
        require(a.record_delete(Slice(large.data(), large.size())) &&
                b.record_delete(Slice("peer")), "two shard records");
        require(a.flush(ctx) && !a.has_pending() && queued(0) == 1 &&
                    aof.pending_chunks() == capacity + 1,
                "the long record goes to the writer whole, as one unit");
        require(aof.writer_pass(owner, ring, true) && !queued(0) && aof.pending_chunks(),
                "the writer began the record and holds the rest");
        // The other shard of the same producer posts while the record is half written.
        require(b.flush(ctx) && queued(0) == 1, "peer frame behind the record");
        for (unsigned i = 0; i < capacity + 4 && !aof.failed(); ++i) {
            (void)a.flush(ctx);
            (void)b.flush(ctx);
            aof.writer_pass(owner, ring, true);
            if (!a.has_pending() && !b.has_pending() && !aof.pending_chunks()) break;
        }
        auto plan = replay();
        check(plan && plan->replayed_records == 2 && !aof.failed() && !aof.pending_chunks(),
              "K.P3 same-producer shard cannot split a large frame sequence");
    }

    void owners(uint32_t shards = 2) {
        cpu_set_t allowed;
        require(!sched_getaffinity(0, sizeof(allowed), &allowed), "allowed CPUs");
        std::string cpus;
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (!CPU_ISSET(cpu, &allowed)) continue;
            if (!cpus.empty()) {
                cpus += "+" + std::to_string(cpu);
                break;
            }
            cpus = std::to_string(cpu);
        }
        require(server.topo_.declare(cpus.c_str()) &&
                server.placement_.build_fused(server.topo_, nullptr) &&
                server.placement_.total_threads() == 2, "owner geometry");
        Config cfg;
        cfg.shards = shards;
        cfg.appendonly = true;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.appendfsync = AppendFsyncPolicy::No;
        cfg.read_local = 0;
        cfg.save.clear();
        require(server.init(cfg) && aof.writer_tid() == 1, "remote writer");
    }
    void last_pass() {
        owners();
        begin(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        auto& producer = server.thread(0);
        auto& writer = server.thread(1);
        require(producer.init_task_inbox_local_fused(), "owner inbox");
        ExLoop loop;
        loop.srv_ = &server;
        loop.self_ = &producer;
        loop.aof_manager_ = &aof;
        g_ring_epoll_mode = true;
        require(loop.ring_.init(8), "owner eventfd");
        auto* shard = producer.shards().at(0);
        auto& log = shard->store().aof();
        log.init(&aof, shard->id(), 0);
        AofOwnerContext ctx{0, &loop.ring_, &producer.sig()};
        const auto capacity = slots();
        // A small DEL no longer reserves an entire frame. Occupy the
        // advertised full-size credit and prove the next offer is refused.
        std::string large(kAofChunkBytes - 40, 'x');
        for (unsigned i = 0; i < capacity; ++i)
            require(log.record_delete(Slice(large.data(), large.size())) && log.flush(ctx), "full channel");
        require(capacity && !slots() && log.record_delete(Slice("waiting")), "staged work");
        require(!log.flush(ctx) && log.has_pending() && producer.sig().full_events, "blocked before freeze");
        rewriting(true);
        snap.epoch_.store(1);
        snap.phase_.store(Phase::Freeze);
        loop.snapshot_manager_ = &snap;
        loop.snapshot_epoch_ = 1;
        loop.snapshot_owner_state_ = ExLoop::SnapshotOwnerState::Prepared;
        constexpr unsigned legacy = 100000;
        for (unsigned i = 1; i < legacy; ++i) loop.snapshot_control_pass();
        large.resize(kAofChunkBytes, 'x');
        require(log.record_delete(Slice(large.data(), large.size())), "staging on last pass");
        loop.snapshot_control_pass();
        require(producer.sig().full_events && log.has_pending(), "last blocked post");
        check(!snap.frozen_owners_.load() && loop.snapshot_blocks_tasks(),
              "K.P2 last legacy pass does not acknowledge unpublished work");
        for (unsigned i = 0; i < capacity + 8 && (aof.pending_chunks() || log.has_pending()); ++i) {
            aof.writer_pass(writer, ring, true);
            loop.snapshot_control_pass();
        }
        auto plan = replay();
        check(!log.has_pending() && snap.frozen_owners_.load() == 1 && plan &&
              plan->replayed_records == capacity + 2 && written() == aof.posted_sequence(),
              "K.P2 rewrite publication, consumption and complete written prefix");
        snap.phase_.store(Phase::Idle);
        loop.snapshot_owner_state_ = ExLoop::SnapshotOwnerState::None;
        loop.snapshot_manager_ = nullptr;
    }
    // PERSIST.1. The writer takes nothing for a while and an owner logs one small record in each
    // of its passes. Every pass used to make a frame, and every frame was charged the price of a
    // full one, until the budget was gone and the log closed itself with ENOMEM.
    void paused_writer() {
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        const auto ledger = account();
        AofProducer log;
        log.init(&aof, 0, 0);
        AofOwnerContext ctx{0, &ring, &owner.sig()};
        // Room for 64 full frames. At a full frame's price per pass that was gone after 28 passes.
        constexpr uint64_t budget = 64ull * kAofChunkBytes;
        pin(*ledger, budget);
        constexpr unsigned passes = 4096;
        uint64_t logged = 0;
        bool refused = false;
        for (unsigned pass = 0; pass < passes && !aof.failed(); ++pass) {
            const std::string key = "paused:" + std::to_string(pass);
            require(log.record_delete(Slice(key.data(), key.size())), "small record");
            logged += 40 + key.size();
            refused |= !log.flush(ctx);
        }
        require(refused && owner.sig().full_events, "the channel filled");
        std::printf("paused writer: %u passes logged %llu bytes, charged %llu of %llu\n", passes,
                    (unsigned long long)logged, (unsigned long long)ledger->used.load(),
                    (unsigned long long)budget);
        check(!aof.failed() && aof.recording(), "PERSIST.1 a paused writer does not close the log");
        check(ledger->used < 2 * logged && !ledger->over(), "frames are charged what they hold");
        auto wait = aof.room_wait(0, log.waiting_since());
        check(wait.owed && !wait.hold, "refused frames wait for the writer's wake, the budget has room");
        pin(*ledger, ledger->used.load());  // the machine has no more than this to give
        wait = aof.room_wait(0, log.waiting_since());
        check(wait.owed && wait.hold, "budget used up behind a full channel: the owner takes no new work");
        ledger->read_cost.store(10);  // nanoseconds, by the fixture's clock
        ledger->read_at.store(tick);
        tick += 999;
        wait = aof.room_wait(0, log.waiting_since());
        check(wait.hold, "the last reading is still fresh: asking again would cost more than it is worth");
        tick += 1;
        wait = aof.room_wait(0, log.waiting_since());
        check(wait.owed && !wait.hold && ledger->limit > budget,
              "the budget is read from the machine again, not kept from an earlier hour");
        aof.writer_pass(owner, ring, true);
        check(!room_waiting(0), "the writer takes the waiter's word with the frames");
        for (unsigned i = 0; i < passes && (log.has_pending() || aof.pending_chunks()); ++i) {
            (void)log.flush(ctx);
            aof.writer_pass(owner, ring, true);
        }
        const auto plan = replay();
        check(plan && plan->replayed_records == passes && !log.has_pending() && !ledger->used,
              "every record of the pause reaches the file");
        const unsigned frames = plan ? plan->next_sequence[0] : 0;
        std::printf("paused writer: %u frames for %u passes\n", frames, passes);
        check(frames && frames <= storage::slots + logged / kAofChunkBytes + 2,
              "the open frame takes the passes that found no room");
        wait = aof.room_wait(0, log.waiting_since());
        check(!wait.owed && !wait.hold, "nothing waits once everything is posted");
    }
    // PERSIST.6. A record of many frames. Its owner used to hand the frames over one at a time
    // and waited in a loop until the writer had taken each. Now it posts the record once and is
    // done, whatever the channel's credit and however slow the device; the writer stages the
    // rest from its own hands, and no other frame gets between.
    void whole_record(bool fail) {
        setup(PersistIoEngine::Uring, AppendFsyncPolicy::No, 16);
        const auto ledger = account();
        const auto start = size();
        AofProducer a, b;
        a.init(&aof, 0, 0);
        b.init(&aof, 1, 0);
        AofOwnerContext ctx{0, &ring, &owner.sig()};
        constexpr unsigned frames = 21;
        std::string large(kAofChunkBytes * (frames - 1), 'x');
        require(a.record_delete(Slice(large.data(), large.size())) && a.flush(ctx),
                "a record of 21 frames posted in one offer");
        check(!a.has_pending() && queued(0) == 1 && aof.pending_chunks() == frames,
              "PERSIST.6 the owner posts a long record once and waits for nobody");
        // The other shard's frame finds the channel's credit taken by the record's first frame.
        require(b.record_delete(Slice("peer")) && !b.flush(ctx) && queued(0) == 1, "peer frame");
        unsigned writes = 0;
        bool apart = true;
        for (unsigned i = 0; i < 4 * frames && !aof.failed() &&
                             (aof.pending_chunks() || b.has_pending()); ++i) {
            aof.writer_pass(owner, ring, true);
            submit();
            // It is posted as soon as the writer has taken the record, and stays in the channel
            // until the record's last frame is staged.
            if (b.has_pending()) (void)b.flush(ctx);
            apart &= !train() || b.has_pending() || queued(0) == 1;
            while (!device.empty()) {
                ++writes;
                if (fail && writes == 3) {
                    complete(0, -ENOSPC);
                    break;
                }
                tick += 100;
                complete();
            }
        }
        while (!device.empty()) complete();  // what was in flight behind the failed write
        const auto plan = replay();
        if (fail) {
            check(aof.failed() && size() == start && plan && !plan->replayed_records,
                  "a write error inside a long record cuts the file back to the record's begin");
            return;
        }
        check(apart && writes > 2, "the writer stages the rest itself, over several writes");
        check(plan && plan->replayed_records == 2 && plan->next_sequence[0] == frames &&
                  plan->next_sequence[1] == 1 && !aof.failed() && !ledger->used,
              "the record is whole in the file and the peer's frame follows it");
    }
    // The owner's half of the same wait, with its real pass.
    void held_owner() {
        owners();
        begin(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        auto& producer = server.thread(0);
        auto& writer = server.thread(1);
        require(producer.init_task_inbox_local_fused(), "owner inbox");
        ExLoop loop;
        loop.srv_ = &server;
        loop.self_ = &producer;
        loop.aof_manager_ = &aof;
        g_ring_epoll_mode = true;
        require(loop.ring_.init(8), "owner eventfd");
        auto* shard = producer.shards().at(0);
        auto& log = shard->store().aof();
        log.init(&aof, shard->id(), 0);
        AofOwnerContext ctx{0, &loop.ring_, &producer.sig()};
        const auto ledger = account();
        const auto capacity = slots();
        std::string large(kAofChunkBytes - 40, 'x');
        for (unsigned i = 0; i < capacity; ++i)
            require(log.record_delete(Slice(large.data(), large.size())) && log.flush(ctx), "full channel");
        require(capacity && !slots() && log.record_delete(Slice("waiting")), "staged work");
        require(loop.intake_clear() && !loop.aof_flush_pass() && log.has_pending(), "refused pass");
        check(loop.intake_clear(), "frames without room hold nothing while the budget has room");
        pin(*ledger, 1);
        const auto idle = loop.aof_flush_pass();
        check(!loop.intake_clear() && loop.storage_holds_intake(),
              "PERSIST.1 no room and no budget: the owner takes nothing new from its inbox");
        check(!idle && !producer.any_fused_inbound(false),
              "a held owner has nothing to look for until the writer wakes it");
        aof.writer_pass(writer, ring, true);
        const auto work = loop.aof_flush_pass();
        check(work && !log.has_pending() && loop.intake_clear(), "the writer's take ends the wait");
        aof.fail("test: the log closes");
        require(log.record_delete(Slice("late")) || true, "a record on a closed log");
        (void)loop.aof_flush_pass();
        check(loop.intake_clear(), "a closed log holds nobody");
    }
    // Rule 3 in time, with the owner's real pass: its own oldest record is not in the file (no), or not
    // on the device (everysec), after two seconds. No frame was refused, so no word stands in the channel.
    void late_owner(AppendFsyncPolicy policy) {
        owners();
        setup(PersistIoEngine::Uring, policy, 16);
        const bool synced = policy == AppendFsyncPolicy::Everysec, epoll = g_ring_epoll_mode;
        auto& producer = server.thread(0);
        auto& writer = server.thread(1);
        require(producer.init_task_inbox_local_fused(), "owner inbox");
        ExLoop loop;
        loop.srv_ = &server;
        loop.self_ = &producer;
        loop.aof_manager_ = &aof;
        g_ring_epoll_mode = true;
        require(loop.ring_.init(8), "owner eventfd");
        producer.set_ring(&loop.ring_);
        auto* shard = producer.shards().at(0);
        auto& log = shard->store().aof();
        log.init(&aof, shard->id(), 0);
        constexpr uint64_t second = 1000000000;
        const auto turn = [&] {
            aof.writer_pass(writer, ring, true);
            submit();
        };
        producer.door<Door::Owner>().store(0);  // rung at the boot, and a worker's first pass takes it
        require(log.record_delete(Slice("first")), "a record");
        (void)loop.aof_flush_pass();
        tick += second / 2;
        require(log.record_delete(Slice("second")), "another, half a second later");
        (void)loop.aof_flush_pass();
        tick += 3 * second / 2;
        (void)loop.aof_flush_pass();
        check(!log.has_pending() && loop.intake_clear() && !aof.holds(true),
              "a record that is owed for two seconds holds nobody yet");
        tick += second / 100;
        const auto idle = loop.aof_flush_pass();
        check(!loop.intake_clear() && !idle && !producer.any_fused_inbound(false) && aof.holds(true) == 1 &&
                  !aof.holds(false) && gate(0),
              "older: its owner takes no new command, and sleeps at the log's gate");
        check(!aof.room_wait(1).late && !gate(1), "an owner without a late record is not held");
        turn();
        require(!device.empty(), "the late records are on their way");
        (void)loop.aof_flush_pass();
        check(!loop.intake_clear(), "on its way is not there");
        while (!device.empty() && device.front().opcode != IORING_OP_FSYNC) complete();
        if (synced) {
            (void)loop.aof_flush_pass();
            check(!loop.intake_clear() && aof.holds(true) == 1, "everysec: written is not synced, one hold");
            for (unsigned i = 0; i < 8 && device.empty(); ++i) turn();
            require(!device.empty() && gate(0), "a sync under way, the owner at the gate");
            while (!device.empty()) complete();
        }
        check(!gate(0), "the writer has told who waits at its gate");
        (void)loop.aof_flush_pass();
        check(loop.intake_clear() && aof.holds(true) == 1, "the hold ends with the step of the log");
        // Again, and the log closes: nobody waits for it any more.
        require(log.record_delete(Slice("third")), "a record");
        (void)loop.aof_flush_pass();
        tick += 3 * second;
        (void)loop.aof_flush_pass();
        require(!loop.intake_clear() && aof.holds(true) == 2, "held again");
        aof.fail("test: the log closes");
        (void)loop.aof_flush_pass();
        check(loop.intake_clear(), "a closed log holds nobody");
        producer.set_ring(nullptr);
        g_ring_epoll_mode = epoll;
    }
    // A group whose last fragment is late. What its other shard logs behind it is a picture of keys that the group has
    // changed: it is not in the file before the marker, or a crash would take the group and keep the picture. Its owner
    // is owed those records all the same, and is held when that lasts longer than the policy allows. The fragment does
    // not wait for him: so the hold ends.
    void work(ThreadCtx& writer) {
        aof.writer_pass(writer, ring, true);
        for (int i = 0; i < 1000 && aof.writer_runnable(); ++i) aof.writer_pass(writer, ring, true);
    }
    void behind_late_group() {
        owners();
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::Everysec);
        auto& writer = server.thread(1);
        AofProducer a, b;
        a.init(&aof, 0, 0);
        b.init(&aof, 1, 0);
        AofOwnerContext left{0, &ring, &owner.sig()}, right{1, &ring, &writer.sig()};
        require(a.record_delete(Slice("before")) && a.flush(left), "a record before the group");
        auto group = aof_create_group(aof, {0, 1});
        require(group && a.begin_group(group) && b.begin_group(group) &&
                a.record_group_flush(0) && b.record_group_flush(0) && a.finish_group() && b.finish_group() &&
                aof_commit_group(aof, group, server.atomic_commit(), left), "a decided group");
        const uint64_t gap = aof.posted_sequence();
        constexpr uint64_t second = 1000000000;
        unsigned held = 0;
        for (unsigned i = 0; i < 30; ++i) {
            const std::string key = "k" + std::to_string(i);
            require(a.record_delete(Slice(key.data(), key.size())), "a record behind the group");
            (void)a.flush(left);
            work(writer);
            tick += second / 10;
            if (aof.may_be_late(0, UINT64_MAX) && aof.room_wait(0).late && !held) held = i + 1;
        }
        const auto shut = frames();
        check(shut.size() == 2 && shut[1].second == 1 && written() < gap && !aof.writer_runnable(),
              "of what stands behind a late group nothing is in the file, and it is nobody's work");
        // (The question is asked with the time of the last post, a step of this loop before.)
        check(held >= 18 && held <= 22, "its owner is held when it is owed for two seconds");
        require(b.flush(right), "the late fragment");
        work(writer);
        const auto open = frames();
        bool right_order = open.size() == 2 + 2 + 30 && open[2] == std::pair(1, 0u) && open[3].first == -1;
        for (unsigned i = 4; i < open.size(); ++i) right_order &= open[i] == std::pair(0, i - 2);
        check(right_order && written() == aof.posted_sequence(),
              "with it the marker is written, and then all that has waited, in its order");
        tick += 2 * second;
        work(writer);
        (void)a.flush(left);
        const auto plan = replay();
        check(plan && plan->committed_groups.size() == 1 && durable() == written() && !aof.pending_chunks() &&
                  !aof.room_wait(0).late, "the sync ends the hold");
    }
#if !TOMO_STRICT_BUILD
    // The two lines of one owner have their groups in reverse staging order.
    void ticket_order() {
        owners(4);
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        auto& producer = server.thread(0);
        auto& writer = server.thread(1);
        const auto& shards = producer.shards();
        require(shards.size() == 2, "two shards of one owner");
        for (auto* shard : shards) shard->store().aof().init(&aof, shard->id(), 0);
        AofOwnerContext context{0, &ring, &producer.sig()};
        std::vector<uint32_t> both{uint32_t(shards[0]->id()), uint32_t(shards[1]->id())};
        auto first = aof_create_group(aof, both), second = aof_create_group(aof, both);
        for (auto* shard : shards) {
            auto& log = shard->store().aof();
            for (auto g : {second, first})
                require(log.begin_group(g) && log.record_group_flush(0) && log.finish_group(), "stage in reverse");
        }
        require(aof_commit_group(aof, first, server.atomic_commit(), context) &&
                aof_commit_group(aof, second, server.atomic_commit(), context), "both markers posted");
        ExLoop loop;
        loop.self_ = &producer;
        require(loop.aof_post_oldest(context) == 4, "both pairs posted");
        work(writer);
        require(aof.groups_committed() == 2 && !aof.pending_chunks(), "both groups reached the file");
        check(!held_back(0), "the writer gets the whole first group before either part of the second");

        // While another shard has a group this one can have both a sealed plain frame
        // and an open one. Both must be eligible in this pass, even on the first offer.
        auto& log = shards.front()->store().aof();
        const std::string half(kAofChunkBytes / 2, 'x');  // headers put two records over the frame size
        const Slice key(half.data(), half.size());
        require(log.record_delete(key) && log.record_delete(key), "two buffered plain records");
        const uint64_t pass = tick;
        log.line_up(pass);
        require(log.post_front(context) && log.has_pending(), "a sealed frame and a trailing open frame");
        check(log.waiting_since() == pass, "the open frame has the age of this pass as well");
        work(writer);
        require(log.flush(context), "the open frame has room");
        work(writer);

        // A COPY from this shard would name the last group. After a live off/on the
        // same shard reads the same value, but the new writer has no such marker.
        AofReads reads;
        AofGroupDecision copy;
        reads.note(aof, log);
        reads.give(&copy);
        require(copy.after_places.size() == 1 && copy.after_places.front().second == 2,
                "the old stream has a marker to wait for");
        log.init(nullptr, log.sid(), 0);
        log.init(&aof, log.sid(), 0);
        AofGroupDecision next;
        reads.note(aof, log);
        reads.give(&next);
        check(next.after_places.empty() && next.after.empty(),
              "a new stream cannot depend on a marker of the old one");
    }
    // Two groups, and a third that has read where the first one is late and logs elsewhere: a COPY of its value. Its
    // marker waits too, unless the first one turns out to come after it, or aborts.
    void reads_elsewhere(int end) {
        owners();
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        auto& writer = server.thread(1);
        AofProducer a, b;
        a.init(&aof, 0, 0);
        b.init(&aof, 1, 0);
        AofOwnerContext left{0, &ring, &owner.sig()}, right{1, &ring, &writer.sig()};
        const auto first = aof_create_group(aof, {0}), copy = aof_create_group(aof, {1});
        require(first && a.begin_group(first) && a.record_group_candidate(Slice("x"), nullptr) && a.finish_group(), "a group");
        AofReads reads;
        reads.note(aof, a);
        reads.give(copy.get());
        require(copy->after.empty(), "nobody can have seen a group that is not near its decision");
        aof_deciding(first);
        reads.note(aof, a);
        require(b.begin_group(copy) && b.record_group_candidate(Slice("y"), nullptr) && b.finish_group(), "a copy");
        reads.give(copy.get());
        require(copy->after.size() == 1 && aof_commit_group(aof, copy, 5, right) && b.flush(right), "it is decided");
        work(writer);
        check(!aof.groups_committed() && !aof.writer_runnable(), "the copy waits for the group that it may have read");
        if (end == 2) {
            aof_abort_decided(aof, first, ring);
        } else {
            require(aof_commit_group(aof, first, end ? 9 : 4, left), "the log hears of the group");
            work(writer);
            check(aof.groups_committed() == unsigned(end), end ? "it comes later: the copy goes" : "it came before: the copy waits");
            require(a.flush(left), "its fragment");
        }
        work(writer);
        const auto order = frames();
        check(aof.groups_committed() == (end == 2 ? 1u : 2u) && !aof.pending_chunks(),
              end == 2 ? "it has aborted: the copy goes" : "both are in the file");
        if (!end) check(order.size() == 4 && order[0].first == 1 && order[1].first == 0, "the marker of the group before that of the copy");
    }
#endif
    // Frames in a line behind a refused one have their own age, and a long record counts with its last frame.
    void late_line() {
        owners();
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        (void)account();
        auto& writer = server.thread(1);
        AofProducer log;
        log.init(&aof, 0, 0);
        AofOwnerContext ctx{0, &ring, &owner.sig()};
        constexpr uint64_t second = 1000000000;
        const std::string large(3 * kAofChunkBytes, 'x');
        require(log.record_delete(Slice(large.data(), large.size())) && log.flush(ctx), "a long record");
        require(log.record_delete(Slice("refused")) && !log.flush(ctx), "a frame without room");
        const uint64_t refused = log.waiting_since();
        tick += second;
        require(log.record_delete(Slice("behind")) && !log.flush(ctx), "a second frame behind it");
        check(refused == tick - second && log.waiting_since() == refused, "a refused frame waits since then");
        tick += second + second / 2;
        check(aof.room_wait(0, log.waiting_since()).late, "the long record is late");
        for (unsigned i = 0; i < 20 && aof.pending_chunks(); ++i) aof.writer_pass(writer, ring, true);
        // In the strict order a record has one place, however many frames it takes.
        check(!aof.room_wait(0).late && written() == (strict ? 1 : 4), "and paid with its last frame");
        check(aof.room_wait(0, log.waiting_since()).late, "the refused frame is late in its line");
        require(log.flush(ctx) && !log.waiting_since(), "room again");
        check(aof.room_wait(0).late, "and in the channel");
        for (unsigned i = 0; i < 20 && aof.pending_chunks(); ++i) aof.writer_pass(writer, ring, true);
        check(!aof.room_wait(0).late && !aof.pending_chunks(), "not when it is written");
        // At the pace of the writes: a machine of any memory, and a budget of what is written in the time.
        const auto ledger = account();
        credit().pace.store(1000000);
        storage::Charge staged;
        staged.set(ledger, 1000001);
        check(!aof.room_wait(1).late, "an owner that has nothing to write is not held for that");
        const auto held = aof.holds(true);
        require(post(1, 0) && !room_waiting(1), "a frame that was not refused");
        check(aof.room_wait(1).late && aof.holds(true) == held + 1 && !aof.holds(false),
              "more is staged than the log writes in a second: that hold is for time too");
        aof.set_fsync_policy(AppendFsyncPolicy::Everysec);
        staged.set(ledger, 500001);
        check(aof.room_wait(1).late, "in half a second, when a sync has to follow");
        staged.set(ledger, 1);
        check(!aof.room_wait(1).late, "room again");
        staged.set(ledger, 1000001);
        credit().pace.store(UINT64_MAX);
        check(!aof.room_wait(1).late, "at a better pace there is room");
        credit().pace.store(1000000);
        check(aof.room_wait(0, 0, true).late, "what stands behind an undecided group is not written either");
        aof.set_fsync_policy(AppendFsyncPolicy::Always);
        check(!aof.room_wait(1).late && !aof.room_wait(0, 0, true).late, "under always the replies wait, and no owner");
    }
    // The writer is behind. Its room goes to the frame of this owner that has waited longest, and not to the shard
    // that the owner looks at first.
    void oldest_first() {
        owners(4);
        begin(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        auto& producer = server.thread(0);
        auto& writer = server.thread(1);
        ExLoop loop;
        loop.srv_ = &server;
        loop.self_ = &producer;
        loop.aof_manager_ = &aof;
        auto& shards = producer.shards();
        require(shards.size() > 1, "an owner of several shards");
        auto& first = shards.front()->store().aof();
        auto& last = shards.back()->store().aof();
        first.init(&aof, shards.front()->id(), 0);
        last.init(&aof, shards.back()->id(), 0);
        const std::string full(60000, 'x');  // no second one fits into the room of one frame
        const auto log = [&](AofProducer& shard) {
            require(shard.record_delete(Slice(full.data(), full.size())), "a record");
            (void)loop.aof_flush_pass();
            tick += 1000000;
        };
        const auto frames = [&](const Shard& shard) {
            const auto plan = replay();
            return plan ? plan->next_sequence.at(shard.id()) : UINT32_MAX;
        };
        credit().posting.store(1);
        log(first);  // it has the only place
        log(last);
        for (int i = 0; i < 5; ++i) log(first);
        require(last.waiting_since() && first.waiting_since() > last.waiting_since(), "both wait, the last one longer");
        aof.writer_pass(writer, ring, true);
        credit().posting.store(1);
        (void)loop.aof_flush_pass();
        check(!last.waiting_since() && first.waiting_since(), "the oldest frame has the room, of whatever shard");
        aof.writer_pass(writer, ring, true);
        check(frames(*shards.front()) == 1 && frames(*shards.back()) == 1, "and is in the log before the others");
        for (int i = 0; i < 50 && (first.has_pending() || aof.pending_chunks()); ++i) {
            (void)loop.aof_flush_pass();
            aof.writer_pass(writer, ring, true);
        }
        (void)loop.aof_flush_pass();
        check(!first.has_pending() && !loop.aof_lines_wait_ && frames(*shards.front()) == 6 &&
                  frames(*shards.back()) == 1, "then the others");
        // Meanwhile the open frame of every shard grows, also of one without a line.
        credit().posting.store(1);
        log(first);
        log(first);
        for (int i = 0; i < 100; ++i) {
            require(last.record_delete(Slice("small")), "a small record");
            (void)loop.aof_flush_pass();
        }
        require(first.waiting_since() && last.waiting_since(), "the channel is full");
        for (int i = 0; i < 50 && (first.has_pending() || last.has_pending() || aof.pending_chunks()); ++i) {
            aof.writer_pass(writer, ring, true);
            (void)loop.aof_flush_pass();
        }
        check(!last.has_pending() && frames(*shards.back()) == 2, "a hundred small records that waited are one frame");
    }
    // Rule 4. No group waits for a held owner: it goes on while one is in flight, and a new group waits for a
    // step of the log, then goes with those that wait beside it.
    void groups_and_holds() {
        owners();
        begin(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        const bool epoll = g_ring_epoll_mode;
        auto& producer = server.thread(0);
        auto& writer = server.thread(1);
        require(producer.init_task_inbox_local_fused(), "owner inbox");
        ExLoop loop;
        loop.srv_ = &server;
        loop.self_ = &producer;
        loop.aof_manager_ = &aof;
        g_ring_epoll_mode = true;
        require(loop.ring_.init(8), "owner eventfd");
        producer.set_ring(&loop.ring_);
        auto& log = producer.shards().at(0)->store().aof();
        log.init(&aof, producer.shards().at(0)->id(), 0);
        fixed_window(server);
        const auto next_pass = [&](unsigned io) { server.thread(io).sig().iterations++; };
        const auto admitted = [&](unsigned io) {
            uint64_t token = 0;
            if (!server.atomic_try_admit(io, token, 1, true)) return false;
            server.atomic_retire_group(io, token);
            return true;
        };
        require(log.record_delete(Slice("late")), "a record");
        (void)loop.aof_flush_pass();
        check(admitted(0) && admitted(1), "a log that holds nobody lets every group in");
        tick += 3000000000;
        (void)loop.aof_flush_pass();
        require(loop.storage_holds_ && loop.storage_holds_intake(), "held for time");
        // Its inbox: a write, a part of a group, a write.
        const auto post = [&](bool part) {
            Task task;
            task.scatter = part ? reinterpret_cast<ScatterState*>(uintptr_t(64)) : nullptr;
            require(producer.post_task_quiet(1, task, writer.sig()), "a task");
            producer.flush_task_notify(1, loop.ring_, writer.sig());
        };
        std::atomic<bool> flag{false};
        post(false);
        server.atomic_apply_open(1, flag);
        check(loop.storage_holds_intake(), "a group in flight that needs nothing of a held owner changes nothing");
        post(true);
        post(false);
        check(!loop.storage_holds_intake() && loop.storage_holds_, "a held owner goes on as far as its part of a group");
        const auto take = [&] {
            bool part = false;
            require(producer.drain_tasks_capped<false, 1>([&](const Task& task) { part = task.scatter; }) == 1, "a task taken");
            return part;
        };
        require(!take() && !loop.storage_holds_intake() && take(), "the write before it, then the part");
        check(loop.storage_holds_intake() && producer.any_ex_inbound(), "and stops behind it");
        server.atomic_apply_close(1, flag);
        require(!take() && !producer.drain_tasks_capped<false, 1>([](const Task&) {}) && !producer.any_ex_inbound(), "the rest");
        for (int i = 0; i < 3; ++i) {
            check(!admitted(0) && !server.atomic_can_admit(0) && !server.atomic_can_admit_turn(0) &&
                      !server.atomic_line_ready(0) && !server.atomic_window_full_only(0, true),
                  "a new group waits while an owner is held");
            next_pass(0);
        }
#if !TOMO_STRICT_BUILD
        using atomic_window::Wait;
        auto& line = producer.atomic_admission_state().queued;
        line.change(Wait::None, Wait::Group);
        line.change(Wait::None, Wait::Read);
        check(server.atomic_line_ready(0) && !server.atomic_window_open(0, true),
              "queued read can go through the log barrier, a later read cannot pass it");
        line.change(Wait::Read, Wait::None);
        uint64_t receipt = 0;
        require(server.atomic_try_admit(0, receipt, 2, false, true),
                "with only a log-barred group waiting, a fresh read can go");
        server.atomic_retire_group(0, receipt);
        check(!server.atomic_line_ready(0) && !admitted(0), "read did not spend the next log step");
        line.change(Wait::Group, Wait::None);
#endif
        require(!server.atomic_credit_wait_arm(0) && server.atomic_credit_waiters_ == 1, "its IO may sleep");
        aof.writer_pass(writer, ring, true);  // a step of the log. The owner has not looked yet
        check(!server.atomic_credit_waiters_, "the step rings the IOs whose groups wait");
        check(server.atomic_credit_wait_arm(0) && server.atomic_line_ready(0), "it has not to sleep any more");
        next_pass(0);
        check(admitted(0) && admitted(0), "after a step the groups go that wait, although an owner is held");
        next_pass(0);
        check(admitted(0), "nothing is staged: there is nothing to wait for");
        storage::Charge staged;
        staged.set(account(), 1000);
        next_pass(0);
        check(!admitted(0), "in one pass, and the others wait for what is staged now");
        check(!admitted(1), "another IO begins to wait when its first group comes");
        (void)loop.aof_flush_pass();
        check(!loop.storage_holds_ && admitted(0) && admitted(1), "nobody is held: all groups go");
        // Behind with its writes, and nobody late by age: a group waits as a single write does, and for no sync.
        aof.set_fsync_policy(AppendFsyncPolicy::Everysec);
        staged.set(account(), 1);
        require(log.record_delete(Slice("in time")), "a record");
        (void)loop.aof_flush_pass();
        aof.writer_pass(writer, ring, true);  // the time of the new policy counts from the next write
        credit().pace.store(1000000);
        staged.set(account(), 500001);
        require(log.record_delete(Slice("behind")), "a record");
        (void)loop.aof_flush_pass();
        (void)loop.aof_flush_pass();
        next_pass(0);
        require(loop.storage_holds_ && !admitted(0), "more is staged than the log writes in its time");
        staged.set(account(), 1);
        check(loop.storage_holds_ && admitted(0) && admitted(0), "when it fits into that again the groups go, whoever is held");
        (void)loop.aof_flush_pass();
        check(!loop.storage_holds_, "and so does the owner");
        for (unsigned i = 0; i < 20 && aof.pending_chunks(); ++i) aof.writer_pass(writer, ring, true);
        aof.set_fsync_policy(AppendFsyncPolicy::No);
        credit().pace.store(UINT64_MAX);
        // A hold outlives neither the log nor its closing.
        require(log.record_delete(Slice("late again")), "a record");
        (void)loop.aof_flush_pass();
        tick += 3000000000;
        (void)loop.aof_flush_pass();
        next_pass(1);
        require(!admitted(1), "held again");
        aof.fail("test: the log closes");
        (void)loop.aof_flush_pass();
        check(!loop.storage_holds_ && admitted(1), "a closed log bars no group");
        producer.set_ring(nullptr);
        g_ring_epoll_mode = epoll;
    }
    // PERSIST.3, the writes. A write that took long says that the device is slow. The next one is made by another
    // thread, one at a time, and its end comes back like that of a ring.
    void slow_write(bool fail) {
        owners();
        begin(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        const bool epoll = g_ring_epoll_mode;
        g_ring_epoll_mode = true;
        Ring mail;
        require(mail.init(8), "a mailbox");
        auto& writer = server.thread(1);
        const auto turn = [&] { return aof.writer_pass(writer, mail, true); };
        const auto wait = [&] {
            while (requests()) {
                pump(writer, mail);
                std::this_thread::yield();
            }
        };
        aside = go = 0;
        slow_ns = storage::LogWindow::noticeable;
        require(post(0, 0) && turn() && written() == 1 && !requests() && !aside, "the first write is made here");
        const auto whole = size();
        require(post(0, 1) && post(1, 0) && turn(), "two frames for the next one");
        while (!aside) std::this_thread::yield();
        check(requests() == 1 && written() == 1, "behind a slow write another thread makes the next one");
        require(post(1, 1), "a frame meanwhile");
        check(!turn() && queued(1) == 1 && !aof.writer_runnable(), "one at a time, and this worker goes on");
        tick += slow_ns;
        go = fail ? -1 : 1;
        wait();
        if (fail) {
            const auto plan = replay();
            check(aof.failed() && size() == whole && plan && plan->replayed_records == 1 && written() == 1,
                  "a failed write is cut away whole");
        } else {
            check(written() == 3 && !aof.failed(), "its frames are in the file");
            slow_ns = 0;
            require(turn() && requests() == 1, "the next one goes there too");
            tick += 1000;  // hardly any time this time
            wait();
            require(post(0, 2) && turn(), "a frame for a fast device");
            check(!requests() && written() == 5 && aside == 2, "a write that took hardly any time brings them back");
            const auto plan = replay();
            check(plan && plan->replayed_records == 5 && plan->next_sequence == std::vector<uint32_t>({3, 2}) &&
                      !aof.pending_chunks(), "all in order");
        }
        slow_ns = 0;
        g_ring_epoll_mode = epoll;
    }
    void prefix_error() {
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        const auto start = size();
        for (unsigned i = 0; i < 4; ++i) require(post(0, i), "short syscall batch");
        fail_write = 2;
        aof.writer_pass(owner, ring);
        require(!fail_write && aof.failed(), "ENOSPC after one complete frame and one byte");
        auto plan = replay();
        check(plan && plan->replayed_records == 1 && size() == start + 81 &&
              written() == 1 && !durable() && !aof.pending_chunks() && !retained(),
              "packed syscall credits and repairs only whole frames");
    }
    void serial_returns() {
        setup(PersistIoEngine::Uring, AppendFsyncPolicy::No, 16);
        constexpr unsigned frames = 3 * (iov_limit / 2) + 1;
        for (unsigned i = 0; i < frames; ++i) require(post(0, i), "continuous backlog");
        for (unsigned i = 0; i < 3; ++i) {
            aof.writer_pass(owner, ring);
            submit();
            require(device.size() == 1 && queued(0), "return before next issue");
            tick += 100;
            complete();
            if (!i) require(credit().credit() == 2, "trial of a second outstanding request");
        }
        require(credit().rounds == 2 && queued(0) == 1, "trial returned with spare depth");
        check(credit().credit() == 1, "a backlog of serial returns does not demand more overlap");
        aof.writer_pass(owner, ring);
        submit();
        complete();
        check(written() == frames && !aof.pending_chunks(), "serial tail drains");
    }
    void delayed_head() {
        setup(PersistIoEngine::Uring, AppendFsyncPolicy::No, 16);
        for (unsigned i = 0; i < 13; ++i) require(post(0, i), "occupied producer");
        auto turn = [&] {
            aof.writer_pass(owner, ring);
            submit();
        };
        turn();
        require(device.size() == 1 && credit().credit() == 1, "warm one chain");
        tick += 100;
        complete();
        require(credit().rounds == 1 && credit().credit() == 2 && written() == 4,
                "first measured return with backlog");
        turn();
        turn();
        require(device.size() == 2, "two distinct writes");
        std::swap(device.front(), device.back());
        tick += 10;
        complete();
        turn();
        check(written() == 4 && retained() == 2 && queued(0) == 1 &&
              credit().rounds == 1 && device.size() == 1,
              "resident later batch cannot pass a slow physical prefix");
        tick += 1000;
        complete();
        check(credit().credit() == 1 && credit().rounds == 2 && written() == 12,
              "unprofitable round halves once and releases the contiguous prefix");
        turn();
        complete();
        const auto plan = replay();
        check(plan && plan->replayed_records == 13 && written() == 13 &&
              !aof.pending_chunks() && !retained(), "reordered CQEs replay every frame");
    }
    // Both orders at the writer. The decision can reach the writer before
    // the fragments, or the last fragment can finish before its GCMT posts.
    void group_cut(bool early) {
        owners();
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        const auto start = size();
        auto& writer = server.thread(aof.writer_tid());
        snap.writer_tid_.store(writer.id());
        const auto ledger = account();
        auto group = aof_create_group(aof, {0, 1});
        const std::string large(2 * kAofChunkBytes, 'x');
        AofProducer a, b;
        a.init(&aof, 0, 0);
        b.init(&aof, 1, 0);
        AofOwnerContext left{0, &ring, &owner.sig()}, right{1, &ring, &writer.sig()};
        require(group && a.begin_group(group) && b.begin_group(group) &&
                a.record_group_candidate(Slice(large.data(), large.size()), nullptr) &&
                b.record_group_candidate(Slice("other"), nullptr) && a.finish_group() &&
                b.finish_group(), "stage two participants and a large token");
        group->ticket.store(1);
        if (early) require(aof_commit_group(aof, group, 1, left), "early GCMT");
        require(section(1, 0, true, kSnapshotChunkBytes), "full peer section");
        unsigned image = 0;
        bool blocked = false;
        constexpr unsigned frames = 3;
        for (unsigned turn = 0; turn < 4 * frames; ++turn) {
            if (a.has_pending()) blocked |= !a.flush(left);
            if (b.has_pending()) (void)b.flush(right);
            if (image < frames && section(0, image, image + 1 == frames, kSnapshotChunkBytes))
                ++image;
            if (image == frames) snap.finished_owners_.store(1);
            aof.writer_pass(writer, ring, true);
            snap.writer_pass(writer, ring, true);
            if (!a.has_pending() && !b.has_pending() && !snap.in_progress() &&
                !aof.pending_chunks()) break;
        }
        // The fragment with its long record is one unit: behind an early marker it waits for
        // the channel to empty, alone it is taken at once.
        require(blocked == early && !a.has_pending() && !b.has_pending() && !aof.pending_chunks(),
                "both producers reached their terminal state");
        if (!early) {
            require(!aof.groups_committed() && aof_commit_group(aof, group, 1, right), "late GCMT");
            for (unsigned i = 0; i < frames && aof.pending_chunks(); ++i)
                aof.writer_pass(writer, ring, true);
        }
        auto full = replay();
        std::string error;
        auto capture = snapshot_read_plan(final.c_str(), 2, error);
        require(full && full->committed_groups.count(1) && !full->groups_skipped &&
                aof.groups_committed() == 1 && written() == aof.posted_sequence() &&
                !ledger->used && capture && capture->frames[0].bytes() == frames * kSnapshotChunkBytes &&
                capture->frames[1].bytes() == kSnapshotChunkBytes, "two complete replay streams");
        const int fd = ::open(file, O_RDWR);
        uint64_t at = start, cut = 0;
        while (at < size()) {
            uint8_t header[40];
            require(::pread(fd, header, sizeof(header), at) == sizeof(header), "physical header");
            if (snapshot_get_u32(header + 4) == UINT32_MAX) cut = at;
            at += sizeof(header) + snapshot_get_u32(header + 16);
        }
        require(cut > start && at == size() && !::ftruncate(fd, cut), "cut off only the decision");
        ::close(fd);
        auto before = replay();
        std::printf("group %s peak_charge=%llu turns=%llu image_bytes=%llu\n",
                    early ? "early" : "late", (unsigned long long)ledger->peak.load(),
                    (unsigned long long)credit().turns,
                    (unsigned long long)snap.writer_->window.completed_bytes);
        check(before && before->committed_groups.empty() && before->groups_skipped == 2,
              early ? "early GCMT waits for both fragments before commit" :
                      "late GCMT makes both held fragments replayable together");
    }
    void failed_head() {
        setup(PersistIoEngine::Uring, AppendFsyncPolicy::No, 16);
        for (unsigned i = 0; i < 12; ++i) require(post(0, i), "three batches");
        aof.writer_pass(owner, ring);
        submit();
        tick += 100;
        complete();
        const auto safe = size();
        require(written() == 4 && credit().credit() == 2, "measured two-chain window");
        for (int i = 0; i != 2; ++i) {
            aof.writer_pass(owner, ring);
            submit();
        }
        require(device.size() == 2, "two writes hold the next round");
        std::swap(device.front(), device.back());
        complete();
        require(written() == 4 && retained() == 2, "earlier physical hole");
        complete(0, -ENOSPC);
        auto plan = replay();
        check(aof.failed() && !retained() && !aof.pending_chunks() && size() == safe &&
              plan && plan->replayed_records == 4 && written() == 4,
              "failed earlier batch cuts off settled later batch without credit");
    }
    void tiny_joint() {
        setup(PersistIoEngine::Uring, AppendFsyncPolicy::Always, 2);
        bind_device();
        snap.server_ = &server;
        constexpr unsigned count = 12;
        for (unsigned i = 0; i < count; ++i)
            require(post(0, i) && section(0, i, i + 1 == count), "tiny joint backlog");
        require(section(1, 0, true), "tiny peer");
        snap.finished_owners_.store(1);
        unsigned first_image = 0;
        for (unsigned i = 1; i <= 4 * count && (snap.in_progress() || durable() < count); ++i) {
            aof.writer_pass(owner, ring);
            snap.writer_pass(owner, ring);
            require(ring.sq_ready() == 1, "one tiny-ring opportunity, one spare");
            submit();
            if (!first_image && ur_kind(device.front().user_data) == UrKind::SnapshotIo)
                first_image = i;
            tick += 100;
            complete();
            while (!device.empty()) complete();  // chained footer and directory sync
        }
        auto plan = replay();
        std::string error;
        auto image = snapshot_read_plan(final.c_str(), 2, error);
        check(first_image == 2 && image && stream_bytes(*image, 0).size() == count &&
              stream_bytes(*image, 1).size() == 1 && plan && plan->replayed_records == count &&
              durable() == count && !snap.in_progress(), "tiny shared SQ alternates and finalizes");
    }
    void funded_large() {
        setup(PersistIoEngine::Uring, AppendFsyncPolicy::No);
        const auto ledger = account();
        AofProducer producer;
        producer.init(&aof, 0, 0);
        AofOwnerContext ctx{0, &ring, &owner.sig()};
        std::string large(2 * kAofChunkBytes, 'x');
        require(producer.record_delete(Slice(large.data(), large.size())), "three private frames");
        const auto before = ledger->used.load();
        require(before > large.size() && before <= ledger->limit, "charged private frames");
        require(producer.flush(ctx) && !producer.has_pending(), "the record is posted whole");
        aof.writer_pass(owner, ring);
        submit();
        require(device.size() == 1, "one write holds the record");
        check(ledger->used == before && ledger->peak == before, "one charge through owner, queue and kernel");
        complete(1);
        check(ledger->used == before, "short CQE keeps the full buffer");
        for (unsigned i = 0; i < 8 && (producer.has_pending() || aof.pending_chunks()); ++i) {
            if (!device.empty()) complete();
            (void)producer.flush(ctx);
            aof.writer_pass(owner, ring);
            submit();
        }
        const auto plan = replay();
        check(!ledger->used && plan && plan->replayed_records == 1 && !producer.has_pending(),
              "large tail replay and final byte return");
    }
    void stalled_controls() {
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        auto& w = credit();
        const auto ledger = account();
        park_controls(4 * iov_limit);
        require(ledger->used && post(1, 0), "parked group controls and ready data");
        aof.writer_pass(owner, ring);
        check(written() == 1 && w.visits <= iov_limit / 2 + 1 && ledger->used,
              "deferred controls get bounded visits and leave a data turn");
        for (int i = 0; i < 2 * iov_limit && aof.writer_runnable(); ++i)
            aof.writer_pass(owner, ring);
        check(!aof.writer_runnable() && !aof.failed(), "unready scan parks after a full circuit");
    }
    // A marker that misses a fragment waits by itself, and its last fragment brings it back.
    void marker_comes_back() {
        owners();
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        auto& writer = server.thread(aof.writer_tid());
        AofProducer a, b;
        a.init(&aof, 0, 0);
        b.init(&aof, 1, 0);
        AofOwnerContext left{0, &ring, &owner.sig()}, right{1, &ring, &writer.sig()};
        park_controls(1000);  // of groups whose fragments never come
        auto group = aof_create_group(aof, {0, 1});
        require(group && a.begin_group(group) && b.begin_group(group) &&
                    a.record_group_candidate(Slice("x"), nullptr) &&
                    b.record_group_candidate(Slice("y"), nullptr) && a.finish_group() && b.finish_group() &&
                    aof_commit_group(aof, group, 1001, left) && a.flush(left),
                "a decided group, of which one fragment is missing");
        for (int i = 0; i < 100000 && aof.writer_runnable(); ++i) aof.writer_pass(writer, ring);
        check(!aof.writer_runnable() && !aof.groups_committed() && aof.pending_chunks() == 1001,
              "markers that miss a fragment are nobody's work");
        require(b.flush(right), "the last fragment");
        const auto visits = credit().visits;
        aof.writer_pass(writer, ring);
        check(strict || (aof.groups_committed() == 1 && !aof.writer_runnable()), "it takes its marker with it, in one pass");
        for (int i = 0; i < 100000 && aof.writer_runnable(); ++i) aof.writer_pass(writer, ring);
        // (In the strict order the writer's own bit can mean that a reserved marker has lost its group.)
        check(aof.groups_committed() == 1 && !aof.writer_runnable() &&
                  (strict || credit().visits - visits <= 3), "and nobody has looked at the others");
    }
    void late_control() {
        owners();
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        auto& writer = server.thread(aof.writer_tid());
        server.fused_drain_budget(writer.id()).sweep->cost.seed(1, rounds::width);
        auto group = aof_create_group(aof, {0});
        AofProducer log;
        log.init(&aof, 0, 0);
        AofOwnerContext ctx{0, &ring, &owner.sig()};
        constexpr unsigned blocked = iov_limit / 2 - 1;
        require(group && log.begin_group(group) &&
                log.record_group_candidate(Slice("first"), nullptr) && log.finish_group(),
                "prepare late decision");
        group->ticket.store(blocked + 1);
        require(log.flush(ctx), "publish participant");
        aof.writer_pass(writer, ring);
        require(!aof.pending_chunks() && group->dependency_seen[0], "fragment reached file");
        park_controls(blocked);
        require(aof_commit_group(aof, group, blocked + 1, ctx) && queued(0) == 1,
                "ready marker behind blocked controls");
        aof.writer_pass(writer, ring);
        check(!queued(0) && aof.groups_committed() == 1 && aof.pending_chunks() == blocked && !aof.failed(),
              "a marker that can go is written in the pass that takes it, whatever waits before it");
        check(!aof.writer_runnable(), "those that miss a fragment are nobody's work");
    }
#if TOMO_STRICT_BUILD
    void abort_during_scan() {
        setup(PersistIoEngine::Normal, AppendFsyncPolicy::No);
        AofOwnerContext ctx{0, &ring, &owner.sig()};
        constexpr unsigned count = iov_limit / 2;
        for (unsigned i = 0; i < count; ++i) {
            auto group = aof_create_group(aof, {0});
            require(group && aof_prepare_commit(aof, group, ctx), "reserve undecided marker");
        }
        aof.writer_pass(owner, ring);
        require(!queued(0) && aof.pending_chunks() == count && aof.writer_runnable(),
                "consume exactly one turn of markers");
        const auto first = all_markers_again(count);
        const auto visits = credit().visits;
        bool fired = false;
        // The deadline check follows the splice of the first blocker. Publish
        // its decision before the writer takes the data-ready mask.
        on_clock = [&] {
            if (!fired && credit().visits == visits + 1) {
                fired = true;
                aof_abort_prepared(aof, first, ring);
            }
        };
        aof.writer_pass(owner, ring);
        on_clock = {};
        require(fired && !written() && credit().visits == visits + count + 1,
                "abort wake taken by the same turn after its control visit");
        if (aof.writer_runnable()) aof.writer_pass(owner, ring);
        check(written() == 1 && aof.pending_chunks() == count - 1 && !aof.failed(),
              "an abort during the scan cannot sleep behind its own consumed wake");
    }
#endif
    void tiny() {
        setup(PersistIoEngine::Uring, AppendFsyncPolicy::Always, 2);
        require(post(0, 0), "one write");
        aof.writer_pass(owner, ring);
        check(ring.sq_ready() == 1, "L.H05 two-entry SQ leaves control room");
        submit();
        while (!device.empty()) complete();
        check(written() == 1, "tiny ring data progress");
        for (int i = 0; i < 3 && !durable(); ++i) {
            aof.writer_pass(owner, ring, true);
            submit();
            while (!device.empty()) complete();
        }
        check(durable() == 1 && aof.fsyncs() == 1, "tiny ring final sync receipt");
    }
    void tiny_relax() {
        server.threads_.push_back(std::make_unique<ThreadCtx>());  // the policy's change can wake the writer
        setup(PersistIoEngine::Uring, AppendFsyncPolicy::Always, 2);
        require(post(0, 0), "always post");
        aof.writer_pass(owner, ring);
        submit();
        require(device.size() == 1 && device.front().opcode == IORING_OP_WRITEV,
                "only data fits before policy change");
        aof.set_fsync_policy(AppendFsyncPolicy::No);
        complete();
        require(written() == 1 && !durable() && device.empty(), "sync owed on idle ring");
        check(aof.writer_runnable(), "writer stays runnable for an earlier always receipt under no");
        require(post(0, 1), "new data under no");
        aof.writer_pass(owner, ring);
        submit();
        check(device.size() == 1 && device.front().opcode == IORING_OP_FSYNC,
              "an unbroken stream of new posts cannot displace the owed sync");
        while (!device.empty()) complete();
        aof.writer_pass(owner, ring);
        submit();
        while (!device.empty()) complete();
        check(durable() == 1 && written() == 2 && aof.fsyncs() == 1 && !aof.writer_runnable(),
              "only the old prefix required a data-sync");
    }
};
}
int main(int argc, char** argv) {
    using namespace tomo;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 2 && std::string_view(argv[1]) == "cancel") {
        std::make_unique<CoreConcurrencyTest>()->cancel_queue();
        return failures != 0;
    }
    for (bool early : {true, false}) std::make_unique<CoreConcurrencyTest>()->group_cut(early);
    std::make_unique<CoreConcurrencyTest>()->failed_head();
    if (argc == 2 && std::string_view(argv[1]) == "cuts") return failures != 0;
#if TOMO_STRICT_BUILD
    std::make_unique<CoreConcurrencyTest>()->abort_during_scan();
#endif
    for (auto test : {&CoreConcurrencyTest::cold, &CoreConcurrencyTest::thin,
                      &CoreConcurrencyTest::paused, &CoreConcurrencyTest::cancel_queue,
                      &CoreConcurrencyTest::partial,
                      &CoreConcurrencyTest::tiny, &CoreConcurrencyTest::tiny_relax,
                      &CoreConcurrencyTest::interrupted_large,
                      &CoreConcurrencyTest::last_pass, &CoreConcurrencyTest::prefix_error,
                      &CoreConcurrencyTest::delayed_head, &CoreConcurrencyTest::serial_returns,
                      &CoreConcurrencyTest::tiny_joint,
                      &CoreConcurrencyTest::funded_large, &CoreConcurrencyTest::stalled_controls,
                      &CoreConcurrencyTest::late_control, &CoreConcurrencyTest::paused_writer,
                      &CoreConcurrencyTest::held_owner, &CoreConcurrencyTest::behind_late_group,
                      &CoreConcurrencyTest::late_line, &CoreConcurrencyTest::groups_and_holds,
                      &CoreConcurrencyTest::marker_comes_back,
                      &CoreConcurrencyTest::oldest_first})
        (std::make_unique<CoreConcurrencyTest>().get()->*test)();
    for (auto policy : {AppendFsyncPolicy::No, AppendFsyncPolicy::Everysec})
        std::make_unique<CoreConcurrencyTest>()->late_owner(policy);
#if !TOMO_STRICT_BUILD
    std::make_unique<CoreConcurrencyTest>()->ticket_order();
    for (int end : {0, 1, 2}) std::make_unique<CoreConcurrencyTest>()->reads_elsewhere(end);
#endif
    for (bool fail : {false, true}) std::make_unique<CoreConcurrencyTest>()->slow_write(fail);
    for (bool fail : {false, true}) std::make_unique<CoreConcurrencyTest>()->whole_record(fail);
    return failures != 0;
}
