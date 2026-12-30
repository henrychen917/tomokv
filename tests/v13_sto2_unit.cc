// Run the real CONFIG rendezvous without listeners. Worker zero is in a command
// that cannot finish its post until the IO worker gives the channel room.
#include "src/core/io_loop.h"
#define V13_LOG_CASES "v13_storageio_log.inc"
#include "v13_writer_fixture.h"
#include <thread>

// Virtual issue/return times. The count verdict never samples machine speed.
namespace {
uint64_t tick;
constexpr uint64_t device = 100000;
unsigned writes, syncs;
}
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* ts) {
    if (id != CLOCK_MONOTONIC || !tick) return __real_clock_gettime(id, ts);
    tick += tomo::rounds::width;
    *ts = {time_t(tick / 1000000000), long(tick % 1000000000)};
    return 0;
}
extern "C" ssize_t __real_writev(int, const iovec*, int);
extern "C" ssize_t __wrap_writev(int fd, const iovec* vec, int count) {
    if (tick) {
        tick += device;
        ++writes;
    }
    return __real_writev(fd, vec, count);
}
extern "C" int __real_fdatasync(int);
extern "C" int __wrap_fdatasync(int fd) {
    if (!tick) return __real_fdatasync(fd);
    tick += device;
    ++syncs;
    return 0;
}

namespace tomo {
struct CoreConcurrencyTest : PersistFixTest {
    void toggle(bool group) {
        place_owners(server.topo_, server.placement_);
        Config cfg;
        cfg.shards = 2;
        cfg.appendonly = true;
        cfg.appendfsync = AppendFsyncPolicy::Always;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.dir = "build";
        cfg.port = 24590;
        cfg.save.clear();
        require(server.init(cfg) && aof.writer_is(1), "elect IO writer");
        begin(PersistIoEngine::Normal, AppendFsyncPolicy::Always);
        g_ring_epoll_mode = true;
        auto loops = std::make_unique<IoLoop[]>(2);
        for (unsigned tid = 0; tid < 2; ++tid) {
            auto& loop = loops[tid];
            loop.srv_ = &server;
            loop.self_ = &server.thread(tid);
            loop.self_->bind_io_context(&loop);
            require(loop.ring_.init(8), "mailbox");
            loop.self_->set_ring(&loop.ring_);
        }
        AofProducer producer;
        producer.init(&aof, 0, 0);
        AofOwnerContext context{0, &loops[0].ring_, &server.thread(0).sig()};
        std::string key(kAofChunkBytes - 40, 'a');
        unsigned count = 0;
        do {
            require(++count <= storage::slots + 1 &&
                    producer.record_delete(Slice(key.data(), key.size())), "fill channel");
        } while (producer.flush(context));
        require(producer.has_pending() && aof.pending_chunks() == count - 1 && count > 1,
                "producer positively refused");
        std::shared_ptr<AofGroupDecision> decision;
        if (group) {
            decision = aof_create_group(aof, {0});
            require(decision && producer.begin_group(decision) &&
                    producer.record_group_candidate(Slice("commit"), nullptr) &&
                    producer.finish_group(), "stage the participant before CONFIG");
        }

        struct Owner {
            AofProducer& log;
            AofOwnerContext& context;
        } owner{producer, context};
        cfgfix_register_executor(&server, 0, &owner, [](void* p, int action) {
            auto& state = *static_cast<Owner*>(p);
            return action != 2 || (state.log.flush(state.context) && !state.log.has_pending());
        });
        cfgfix_register_executor(&server, 1, nullptr, [](void*, int) { return true; });
        auto& pause = server.debug_sleep_coordinator();
        Server::DebugSleepWorker first(pause, 0), second(pause, 1);
        std::string error;
        std::atomic<bool> done{false}, rejected{false};
        std::thread peer([&] {
            while (!pause.pending()) {
                if (rejected.load()) {
                    done.store(true);
                    return;
                }
                std::this_thread::yield();
            }
            if (group) {
                require(aof_commit_group(aof, decision, 1, context), "publish group decision");
            } else {
                // An ordinary DEL crosses a frame boundary inside the command.
                key.resize(kAofChunkBytes);
                const Slice missing(key.data(), key.size());
                require(producer.record_post_image(server.shard(0).store(), FlatStore::hash_key(missing),
                                                   missing, context), "serialize large DEL");
            }
            server.debug_sleep_poll(0);
            done.store(true);
        });
        const bool disabled = cfgfix_rebind(server, 1, cfg.port, cfg.bind_addr, error, 0);
        if (!disabled) {
            rejected.store(true);
            std::fprintf(stderr, "CONFIG: %s\n", error.c_str());
            // A timed-out PRE must release the blocked producer before joining.
            while (!done.load()) aof.runtime_pump(server.thread(1), loops[1].ring_);
        }
        peer.join();
        std::string warning;
        bool exists = false;
        const auto plan = aof_read_plan(file, cfg.shards, false, exists, warning, error);
        if (!plan) std::fprintf(stderr, "replay: %s %s\n", warning.c_str(), error.c_str());
        // The last two physical frames share one strict slot in both cases.
#if TOMO_STRICT_BUILD
        const auto positions = count + 1;
#else
        const auto positions = count + 2;
#endif
        check(disabled && !aof.configured() && !producer.has_pending() &&
              aof.posted_sequence() == positions && plan &&
              plan->replayed_records == count + 1 + group &&
              (!group || (plan->committed_groups.count(1) && !plan->groups_skipped)),
              group ? "CONFIG drains the full channel needed by a committing owner" :
                      "CONFIG drains a large record sealed behind a full channel before the last arrival");
    }
    void continuous_demand() {
        auto& window = credit();
        auto round = [&](uint64_t start, uint64_t time) {
            std::vector<storage::Ticket> requests;
            window.pressured = true;
            while (!window.full()) {
                window.observe(start, kAofChunkBytes, false);
                requests.push_back(window.issue(kAofChunkBytes, start, storage::slots));
            }
            for (auto ticket : requests) window.complete(ticket, start + time, true);
        };
        round(1, device);
        require(window.credit() == 2, "backlog grew depth");
        round(2 * device, 4 * device);
        require(window.credit() == 1 && window.hold, "unprofitable trial backed off");
        round(7 * device, device);
        round(9 * device, device);
        check(window.credit() == 2, "a loss cannot pin a continuously backlogged writer at one");
    }
    void burst(unsigned workers, bool full, bool async, AppendFsyncPolicy policy) {
        cpu_set_t allowed;
        require(sched_getaffinity(0, sizeof(allowed), &allowed) == 0, "allowed CPUs");
        std::string cpus;
        unsigned n = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && n < workers; ++cpu) {
            if (!CPU_ISSET(cpu, &allowed)) continue;
            cpus += (n++ ? "+" : "") + std::to_string(cpu);
        }
        require(n == workers && server.topo_.declare(cpus.c_str()) &&
                server.placement_.build_fused(server.topo_, nullptr), "worker topology");
        Config cfg;
        cfg.dir = "build";
        cfg.shards = workers;
        cfg.appendonly = true;
        cfg.read_local = 0;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.save.clear();
        require(server.init(cfg), "initialize producers");
        const auto tid = aof.writer_tid();
        auto& writer = server.thread(tid);
        auto& cost = server.fused_drain_budget(tid).sweep->cost;
        cost.seed(1, rounds::width); // one pass of slack costs less than a clock sample
        begin(async ? PersistIoEngine::Uring : PersistIoEngine::Normal, policy);
        std::array<io_uring_sqe, 256> entries{};
        auto& sq = ring.raw()->sq;
        unsigned head = 0;
        sq.sqes = entries.data();
        sq.khead = &head;
        sq.ring_entries = ring.raw()->cq.ring_entries = entries.size();
        sq.ring_mask = entries.size() - 1;
        auto turn = [&] {
            aof.writer_pass(writer, ring);
            while (head != sq.sqe_tail) {
                const auto& entry = entries[head++ & sq.ring_mask];
                sq.sqe_head = head;
                int rc = 0;
                if (entry.opcode == IORING_OP_FSYNC) {
                    ++syncs;
                } else {
                    require(entry.opcode == IORING_OP_WRITEV, "log SQE");
                    rc = ::pwritev(entry.fd, reinterpret_cast<iovec*>(entry.addr),
                                   entry.len, entry.off);
                    require(rc > 0, "write frame");
                    ++writes;
                }
                tick += device;
                aof.on_io_complete(writer, ring, ur_ptr<void>(entry.user_data), rc);
            }
        };
        auto logs = std::make_unique<AofProducer[]>(workers);
        for (unsigned i = 0; i < workers; ++i) logs[i].init(&aof, i, 0);
        std::string key(full ? kAofChunkBytes - 40 : 1, 'b');
        const auto run = [&](unsigned producers) {
            std::vector<unsigned> remaining(producers, storage::slots);
            for (unsigned i = 0; i <= producers * storage::slots; ++i) {
                bool private_work = false;
                for (unsigned j = 0; j < producers; ++j) {
                    auto& log = logs[j];
                    AofOwnerContext context{j, &ring, &server.thread(j).sig()};
                    while (remaining[j]) {
                        if (!log.has_pending())
                            require(log.record_delete(Slice(key.data(), key.size())), "stage DEL");
                        if (!log.flush(context)) break;
                        --remaining[j];
                    }
                    private_work |= remaining[j] != 0;
                }
                turn();
                if (!private_work && !aof.pending_chunks()) return;
            }
            require(false, "fixed burst did not drain");
        };

        tick = 2000000000;
        // Two fixed cold bursts allow the slot list of a full strict
        // frame to cross the nominal 64-frame byte allowance as well.
        run(1);
        run(1);
        writes = syncs = 0;
        run(workers);
        if (policy == AppendFsyncPolicy::Everysec) {
            tick += 1000000000;
            turn();
        }
        tick = 0;
        const unsigned frames = storage::slots * workers;
        const auto limit = std::min(storage::capacity().vectors / storage::vectors_per_frame, frames);
        const unsigned expected = (frames + limit - 1) / limit;
        const unsigned expected_syncs = policy == AppendFsyncPolicy::No ? 0 :
            policy == AppendFsyncPolicy::Always ? expected : 1;
        const auto plan = replay();
        std::printf("%s owners=%u payload=%zu policy=%s frames=%u writes=%u syncs=%u\n",
                    async ? "ring" : "normal", workers, key.size() + 40,
                    policy == AppendFsyncPolicy::Always ? "always" :
                    policy == AppendFsyncPolicy::Everysec ? "everysec" : "no", frames, writes, syncs);
        check(writes == expected && syncs == expected_syncs && plan &&
              plan->replayed_records == 2 * storage::slots + frames &&
              written() == aof.posted_sequence() &&
              (policy == AppendFsyncPolicy::No ? !durable() : durable() == written()),
              "pack the funded burst in IOV-limited writes and cover exactly the required prefix");
    }

};
}

int main(int argc, char**) {
    using namespace tomo;
    if (argc == 1) {
        std::make_unique<CoreConcurrencyTest>()->toggle(false);
        std::make_unique<CoreConcurrencyTest>()->toggle(true);
    }
    g_ring_epoll_mode = false;
    std::make_unique<CoreConcurrencyTest>()->continuous_demand();
    for (unsigned workers : {1u, 8u})
        for (bool async : {false, true})
            for (bool full : {false, true})
                for (auto policy : {AppendFsyncPolicy::Always, AppendFsyncPolicy::Everysec,
                                    AppendFsyncPolicy::No})
                    std::make_unique<CoreConcurrencyTest>()->burst(workers, full, async, policy);
    return failures != 0;
}
