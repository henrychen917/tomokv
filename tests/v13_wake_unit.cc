// Wake card: handoffs to a consumer that never becomes idle. No idle audit, unmasked drain, park
// or timer runs here except where a lost handoff has to be recovered to continue counting.
// The two races are real threads on the product's own functions. x86 allows both losses; on the
// T0 base they appear about once per million rounds, so the counts there differ from run to run
// (v13_wake_litmus.py decides every ordering edge without luck).
#include "src/core/io_loop.h"
#include "src/cmd/xshard.cc"
#include "tests/post_from.h"
#include <cassert>
#include <fcntl.h>
#include <pthread.h>
#include <thread>
#include <unistd.h>

namespace tomo {
struct CoreConcurrencyTest {
    static constexpr uint64_t kRounds = 10'000'000;

    // Two threads on one CPU never race. Take the CPUs of the process, not of the creating thread.
    static void pin(unsigned which) {
        static const cpu_set_t allowed = [] {
            cpu_set_t set;
            assert(!sched_getaffinity(0, sizeof(set), &set) && CPU_COUNT(&set) > 1);
            return set;
        }();
        cpu_set_t one;
        CPU_ZERO(&one);
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
            if (CPU_ISSET(cpu, &allowed) && !which--) CPU_SET(cpu, &one);
        assert(!pthread_setaffinity_np(pthread_self(), sizeof(one), &one));
    }
    static void delay(uint64_t n) {
        while (n--) asm volatile("nop");
    }

    // O.O03. Two releases per round from one producer. The second can meet the first one's bit.
    static uint64_t release_race() {
        pin(0);
        ThreadCtx owner;
        owner.init(0, Role::Ifid, 2, 0);
        std::atomic<uint64_t> begun{0}, posted{0};
        std::thread producer([&] {
            pin(1);
            Ring ring;
            LoopSignals sig;
            char value;
            for (uint64_t round = 1; round <= kRounds; ++round) {
                while (begun.load(std::memory_order_acquire) != round) {}
                assert(post_from<Door::Release>(owner, 1, {1, &value}, ring, sig));
                delay(round % 1024);
                assert(post_from<Door::Release>(owner, 1, {1, &value}, ring, sig));
                posted.store(round, std::memory_order_release);
            }
        });
        uint64_t lost = 0;
        for (uint64_t round = 1; round <= kRounds; ++round) {
            begun.store(round, std::memory_order_release);
            uint32_t seen = 0;
            bool last = false;
            do {  // one more masked pass after both posts are visible must find everything
                last = posted.load(std::memory_order_acquire) == round;
                seen += owner.drain_releases([](const BorrowRelease&) {});
            } while (!last);
            if (seen == 2) continue;
            ++lost;
            seen += owner.drain_releases_unmasked([](const BorrowRelease&) {});
            assert(seen == 2);
        }
        producer.join();
        return lost;
    }

    // O.O01. A client past the 1,024 ready slots: completions use the claimed channel route. Its
    // connection is held under the default group policy, so only a notice can bring it back. The
    // younger operation completes first, then the head, while the IO drops the first claim.
    static uint64_t claim_race() {
        Server server;
        Config cfg;
        cfg.shards = 16;
        cfg.thread_mode = ThreadMode::Fused;
        cfg.key_lb = cfg.client_lb = 0;
        assert(server.prepare_boot(cfg) && server.init(cfg) && server.nthreads() >= 2);
        pin(0);
        IoLoop io;
        io.srv_ = &server;
        io.self_ = &server.thread(0);
        wblat::Binding binding(server.wb_group_thread(0));
        io.wb_group_bind();
        Client client(-1);
        client.set_ifid_thread(0);
        assert(client.wb_slot() == Client::kNoWbSlot);
        io.wb_group_attach(client);
        Op* head = nullptr;
        Op* next = nullptr;
        std::atomic<uint64_t> begun{0}, posted{0};
        std::thread owner([&] {
            pin(1);
            Ring ring;
            auto& self = server.thread(1);
            for (uint64_t round = 1; round <= kRounds; ++round) {
                while (begun.load(std::memory_order_acquire) != round) {}
                next->state.store(OpState::Done, std::memory_order_release);
                blocking_notify_sender(server, self, ring, &client);
                delay(round % 1024);
                head->state.store(OpState::Done, std::memory_order_release);
                blocking_notify_sender(server, self, ring, &client);
                posted.store(round, std::memory_order_release);
            }
        });
        uint64_t lost = 0;
        for (uint64_t round = 1; round <= kRounds; ++round) {
            for (Op** op : {&head, &next}) {
                *op = client.rob().acquire<false>();
                (*op)->wb_class = wblat::Read;
                (*op)->state.store(OpState::Issued, std::memory_order_relaxed);
                client.rob().publish();
            }
            wblat::local->begin_visit(client);
            wblat::local->hold(client);  // as Phase2::serve does for a head that is not Done
            wblat::local->end_visit(client);
            begun.store(round, std::memory_order_release);
            bool last = false;
            do {
                last = posted.load(std::memory_order_acquire) == round;
                io.collect_retire_work<false, false>();
            } while (!last && client.wb_dormant());
            while (posted.load(std::memory_order_acquire) != round) {}
            if (client.wb_dormant()) {
                ++lost;
                wblat::local->wake(client);
            }
            io.collect_retire_work<false, false>();  // the second notice of the round
            io.pending_serve_.clear();
            client.set_serve_pending(false);
            assert(client.rob().drain([](Op&) {}) == 2 && !client.retire_queued().load());
        }
        owner.join();
        io.wb_group_detach(client);
        io.active_.v.clear();
        io.self_ = nullptr;  // nothing here owns a listener, ring or role to shut down
        return lost;
    }

    // O.P02. The epoch's last chunk completes the capture in one ordinary writer pass. `late`: the owner says
    // that it is through only when the writer has taken that chunk. Then the writer has work once more, and its look before
    // it sleeps has to find it.
    static void last_chunk(bool late) {
        ThreadCtx writer;
        writer.init(0, Role::Ifid, 3, 0);
        Ring ring;
        SnapshotManager mgr;
        char path[] = "build/wake-snapshot-XXXXXX";
        assert(mkdtemp(path));
        mgr.init(2, 1, 1, path, "image", PersistIoEngine::Normal);
        mgr.active_dir_ = path;
        mgr.temp_path_ = mgr.active_dir_ + "/pending";
        mgr.fd_ = open(mgr.temp_path_.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
        assert(mgr.fd_ >= 0 && mgr.write_header_normal());
        mgr.writer_tid_.store(writer.id());
        mgr.header_complete_ = true;
        mgr.phase_.store(SnapshotManager::Phase::Capture);
        for (unsigned seq : {0u, 1u}) {  // the second chunk coalesces with the first one's bit
            auto chunk = std::make_unique<SnapshotChunk>();
            chunk->sid = 0;
            chunk->sequence = seq;
            chunk->flags = seq ? SnapshotFrameEnd : SnapshotFrameBegin;
            assert(mgr.post_chunk(1, chunk, ring, writer.sig()) && !chunk);
        }
        if (!late) mgr.owner_finished(mgr.epoch(), writer);
        assert(mgr.writer_pass(writer, ring, false) == 2);
        if (late) {
            assert(mgr.in_progress() && mgr.ended_shards_ == 1 && !mgr.writer_runnable(writer.id()));
            mgr.owner_finished(mgr.epoch(), writer);
            assert(mgr.writer_runnable(writer.id()));
            assert(!mgr.writer_pass(writer, ring, false));
        }
        assert(!mgr.in_progress() && mgr.frame_count_ == 2 && mgr.ended_shards_ == 1);
        assert(!unlink(mgr.final_path_.c_str()) && !rmdir(path));
    }

    // O.M02. The write-back sampler looks at a two-wave command exactly after the last owner of
    // the first wave has cleared the group table.
    static unsigned sampler() {
        unsigned wrong = 0;
        for (auto kind : {Kind::Smove, Kind::Lmove, Kind::Rpoplpush, Kind::Sort, Kind::Msetnx,
                          Kind::RandomKey}) {
            ScatterState state;
            Op op;
            state.kind = kind;
            op.attach_scatter_state(&state);
            assert(!state.nsub);
            wrong += !xshard_wb_queued(op, 1, 0);
            op.detach_scatter_state();
        }
        ScatterState single;  // control: a one-wave command with no unfinished group
        Op op;
        single.kind = Kind::Mget;
        op.attach_scatter_state(&single);
        assert(!xshard_wb_queued(op, 1, 0));
        op.detach_scatter_state();
        return wrong;
    }
};
}  // namespace tomo

int main() {
    using T = tomo::CoreConcurrencyTest;
    assert(tomo::command_registry_init(true));
    for (const bool late : {false, true}) T::last_chunk(late);
    std::printf("O.P02 last chunk completes in one busy pass\n");
    const unsigned wrong = T::sampler();
    std::printf("O.M02 kinds sampled as finished between waves: %u of 5\n", wrong);
    // The next fixture discovers its workers from the caller's affinity.
    cpu_set_t allowed;
    assert(!sched_getaffinity(0, sizeof(allowed), &allowed));
    const uint64_t releases = T::release_race();
    assert(!sched_setaffinity(0, sizeof(allowed), &allowed));
    std::printf("O.O03 releases hidden from a busy owner: %llu of %llu rounds\n",
                (unsigned long long)releases, (unsigned long long)T::kRounds);
    const uint64_t claims = T::claim_race();
    std::printf("O.O01 replies stranded behind a dropped claim: %llu of %llu rounds\n",
                (unsigned long long)claims, (unsigned long long)T::kRounds);
    const bool ok = !wrong && !releases && !claims;
    std::puts(ok ? "PASS" : "FAIL");
    return !ok;
}
