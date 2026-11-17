// RLMIX: production parser/lane, bounded owner scheduling and ordered replies.
// No listener, io_uring setup, worker loop or timing assertion.
// The in-memory scaffold follows reorder_engagement_unit.cc.
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>
#include <sched.h>
#include "src/core/ex_loop.h"
#include "src/core/io_loop.h"
#include "src/core/reorder.h"

namespace tomo {
struct CoreConcurrencyTest {
    static void require(bool ok, const char* message) {
        if (!ok) {
            std::fprintf(stderr, "FAIL rlmix: %s\n", message);
            std::_Exit(1);
        }
    }
    static Slice slice(const std::string& s) { return {s.data(), static_cast<uint32_t>(s.size())}; }

    template <bool ReadLocal, bool FusedExecutor = ReadLocal>
    struct Fixture {
        Server server;
        ExLoopT<FusedExecutor> loop;
        uint32_t owner;
        uint64_t key_serial = 0;
        Fixture(ThreadMode mode, int32_t reorder, uint32_t databases = 1)
            : owner(mode == ThreadMode::Fused ? 0 : 6) {
            cpu_set_t cpus;
            CPU_ZERO(&cpus);
            require(sched_getaffinity(0, sizeof(cpus), &cpus) == 0, "read test affinity");
            std::string domain;
            uint32_t count = 0;
            for (int cpu = 0; cpu < CPU_SETSIZE && count < 8; cpu++) {
                if (!CPU_ISSET(cpu, &cpus)) continue;
                if (count++) domain += '+';
                domain += std::to_string(cpu);
            }
            require(count == 8, "eight allowed CPUs required, no skip");
            require(server.topo_.declare(domain.c_str()), "declare fixture topology");
            require(mode == ThreadMode::Fused ? server.placement_.build_fused(server.topo_, nullptr)
                                              : server.placement_.build_even(server.topo_, 6, 2),
                    "place fixture");
            require(server.placement_.reserve_runtime_roles(8), "reserve fixture roles");
            Config config;
            config.databases = databases;
            config.thread_mode = mode;
            config.shards = 16;
            // Pass the raw knob through production initialization. Pre-resolving it
            // here hid boot/allocation defects from the previous split witness.
            config.reorder = reorder;
            config.read_local = ReadLocal;
            config.atomic = config.key_lb = config.client_lb = 1;
            config.save.clear();
            require(server.init(config), "initialize in-memory fixture");
            require(server.nthreads() == 8 && server.nshards() == 16, "gate geometry");
            loop.srv_ = &server;
            loop.self_ = &server.thread(owner);
            require(mode == ThreadMode::Fused
                        ? loop.self_->init_task_inbox_local_fused()
                        : loop.self_->init_task_inbox_local(server.placement().ifid_threads(),
                                                            server.placement().ex_threads()),
                    "allocate the production task inbox");
            loop.cached_now_ms_ = 1000;
            if constexpr (ReadLocal) {
                loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
                loop.read_local_impl().lane =
                    std::make_unique<ReadLocalExImpl::LaneEntry[]>(kInboxSlots);
                loop.read_local_impl().lane_fallbacks =
                    std::make_unique<ReadLocalFallbackReason[]>(kInboxSlots);
                auto& deferred = loop.read_local_impl().deferred;
                require(deferred.init(&server, loop.self_), "owner QSBR queue");
                for (Shard* sh : loop.self_->shards())
                    sh->store().configure_read_local(true, *deferred.sink());
            }
            server.bind_owner_notify_pending(owner, &loop.notify_keyless_pending_);
            loop.refresh_live_config();
            loop.slowlog_armed_ = false;
            if constexpr (FusedExecutor)
                if (mode == ThreadMode::Fused)
                    loop.bind_fused_completion(nullptr, [](void*, Client*) {});
            require(loop.read_local_enabled() == ReadLocal && server.atomic_enabled(),
                    "requested owner paths");
            require((server.mode_schedule_stats() != nullptr) == (server.cfg().reorder != 0),
                    "both disabled mechanisms allocate no witness sidecar");
        }
        ~Fixture() {
            if constexpr (ReadLocal) {
                loop.read_local_impl().deferred.drain_shutdown();
                for (Shard* sh : loop.self_->shards()) sh->store().configure_read_local(false, {});
            }
        }
        int32_t sid() const { return server.thread(owner).shards().front()->id(); }
        std::string key(uint8_t ns = 0) {
            for (uint32_t tries = 0; tries < 100000; tries++) {
                std::string s = "owner-prefetch-" + std::to_string(key_serial++);
                if (server.router().shard_of(FlatStore::hash_key(Slice(s.data(), s.size(), ns))) ==
                    sid())
                    return s;
            }
            require(false, "bounded owner key search");
            return {};
        }
        void client(Client& c, uint64_t id) {
            c.set_id(id);
            const uint32_t io = server.thread_mode() == ThreadMode::Fused ? owner : 0;
            c.set_ifid_thread(io);
            c.set_wb_slot(server.thread(io).assign_wb_slot(&c));
        }
    };

    // Every turn appends 32 owner tasks and 288 local GETs. Two preloaded owner
    // chunks keep owner work pending even after every captured producer is serviced.
    // Distinct client ROBs avoid making network/WB progress a prerequisite of the test.
    static void schedule() {
        Fixture<true> f(ThreadMode::Fused, 0);
        IoLoop io;
        io.srv_ = &f.server;
        io.self_ = f.loop.self_;
        io.fused_executor_ = &f.loop;
        io.refresh_notify_config();
        f.loop.note_rl_drain_turn();
        const auto read_key = f.key(), missing_key = f.key(), write_key = f.key();
        auto frame = [](bool write, const std::string& key) {
            return std::string(write ? "*3\r\n$3\r\nSET\r\n" : "*2\r\n$3\r\nGET\r\n") +
                "$" + std::to_string(key.size()) + "\r\n" + key + "\r\n" +
                (write ? "$1\r\nv\r\n" : "");
        };
        std::vector<std::unique_ptr<Client>> clients;
        std::vector<std::string> expected;
        auto add = [&](const std::string& wire, const std::string& replies) -> Client* {
            auto c = std::make_unique<Client>(-1);
            f.client(*c, clients.size() + 1);
            c->rob().set_read_local_arm_stats(io.self_->read_local_arm_stats_or_null());
            io.mark_active(c.get());
            std::memcpy(c->rbuf(), wire.data(), wire.size());
            c->commit_read(wire.size());
            clients.push_back(std::move(c));
            expected.push_back(replies);
            return clients.back().get();
        };
        Client* seed = add(frame(true, read_key), "+OK\r\n");
        io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(seed);
        require(f.loop.drain_tasks(true) == 1, "seed known local value through its owner");
        std::string writes, reads, write_reply, read_reply;
        for (unsigned i = 0; i < 32; ++i) {
            writes += frame(true, write_key);
            write_reply += "+OK\r\n";
            reads += frame(false, i % 2 ? missing_key : read_key);
            read_reply += i % 2 ? "$-1\r\n" : "$1\r\nv\r\n";
        }
        for (unsigned i = 0; i < 2; ++i)
            io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(add(writes, write_reply));
        constexpr unsigned read_pipelines = 9;
        uint32_t high = 0;
        for (unsigned turn = 0; turn < 12; ++turn) {
            io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(add(writes, write_reply));
            for (unsigned i = 0; i < read_pipelines; ++i) {
                const auto& counters = f.server.rl_drain_counters(f.owner);
                const auto entries = counters.parser_entries.load();
                const auto drains = counters.parser_drains.load();
                io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(add(reads, read_reply));
                require(counters.parser_entries.load() - entries <= 512 &&
                            counters.parser_drains.load() - drains <= 1,
                        "each parser invocation performs at most one 512-entry drain");
                high = std::max(high, f.loop.read_local_impl().lane_count);
            }
            // The early quantum and production owner-boundary callback, with no idle tail.
            f.loop.drain_local_reads_bounded(kReadLocalDrainChunkOps);
            const auto before = io.self_->notified_task_depth_capped(UINT32_MAX);
            bool remains = false;
            f.loop.drain_tasks_read_local_interleaved(true, remains);
            require(remains && before - io.self_->notified_task_depth_capped(UINT32_MAX) ==
                                   kReadLocalOwnerTaskChunkOps,
                    "owner makes progress every turn with continuous pending work");
            f.loop.note_rl_drain_turn();
            if (f.loop.read_local_impl().lane_pressure)
                --f.loop.read_local_impl().lane_pressure;
        }
        const auto& stats = io.self_->read_local_stats();
        const auto& c = f.server.rl_drain_counters(f.owner);
        std::printf("rlmix read_pipelines=%u high=%u full=%llu quota=%llu pressure=%llu "
                    "carry=%llu boundary_entries=%llu boundary_max=%llu parser_entries=%llu\n",
                    read_pipelines, high, (unsigned long long)stats.defer_lane_full,
                    (unsigned long long)stats.defer_quota,
                    (unsigned long long)c.pressure_episodes.load(),
                    (unsigned long long)c.carry.load(),
                    (unsigned long long)c.boundary_entries.load(),
                    (unsigned long long)c.boundary_max.load(),
                    (unsigned long long)c.parser_entries.load());
        std::fflush(stdout);
        require(c.boundaries.load() == 12 && c.boundary_max.load() <= 32,
                "one fixed 32-entry local turn per retired owner chunk");
#ifdef TOMO_RLMIX_NO_WATERMARK_CONTROL
        require(stats.defer_lane_full > 0 && stats.defer_quota > 0 &&
                    c.pressure_episodes.load() > 0,
                "removing watermark restores full lane and quota feedback");
#endif
        require(stats.defer_lane_full == 0 && stats.defer_quota == 0 &&
                    c.pressure_episodes.load() == 0 && !f.loop.read_local_impl().lane_pressure,
                "watermark never fills lane or arms quota under nine-to-one arrivals");
        require(c.parser_entries.load() > 0, "parser watermark drain actually ran");
        // Complete all deferred input, then compare every connection's ordered wire reply.
        bool complete = false;
        for (unsigned pass = 0; pass < 64 && !complete; ++pass) {
            f.loop.drain_local_reads();
            f.loop.drain_tasks(true);
            complete = true;
            for (auto& client : clients) {
                io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(client.get());
                complete &= client->rpos() == client->rlen();
            }
        }
        require(complete, "bounded cleanup of deferred parser input");
        f.loop.drain_local_reads();
        f.loop.drain_tasks(true);
        for (size_t i = 0; i < clients.size(); ++i) {
            std::string actual;
            clients[i]->rob().drain([&](Op& op) {
                if (op.direct_len) actual.append(op.direct, op.direct_len);
                op_materialise_code(op);
                actual.append(op.reply.data(), op.reply.size());
            });
            require(actual == expected[i] && clients[i]->rob().quiesced(),
                    "values and ordered replies equal the policy-independent oracle");
            io.active_.erase(clients[i].get());
        }
    }

    static void run(bool writes, unsigned quota) {
        Fixture<true> f(ThreadMode::Fused, 0);
        IoLoop io;
        io.srv_ = &f.server;
        io.self_ = f.loop.self_;
        io.fused_executor_ = &f.loop;
        io.refresh_notify_config();
        Client client(-1);
        f.client(client, 1);
        client.rob().set_read_local_arm_stats(io.self_->read_local_arm_stats_or_null());
        // Match an established connection: its earlier local read armed the RYOW protocol.
        Op* warm = client.rob().acquire_read_local();
        require(warm != nullptr, "arm established connection");
        client.rob().publish();
        warm->state.store(OpState::Done);
        require(client.rob().drain([](Op&) {}) == 1, "retire arming operation");
        require(!client.rob().read_local_write_conflicts(0, [](const Op& op, uint64_t hash) {
                    return op.hash == hash;
                }), "first local-read safety probe arms without an older write");
        const auto base = client.rob().dispatch_id();
        io.mark_active(&client);
        auto& lane = f.loop.read_local_impl();
        // Controlled pressure input, not a claim to reproduce a network schedule.
        // active_.size()==1, so cap==quota gives the production quota formula.
        if (quota) {
            lane.lane_admit_cap = quota;
            f.loop.note_local_read_lane_full();
            --lane.lane_pressure;  // a decayed window must not be rearmed by quota refusals
        }
        std::vector<std::string> keys;
        for (unsigned i = 0; i < 32; ++i) keys.push_back(f.key());
        std::string wire;
        for (unsigned i = 0; i < 32; ++i) {
            const bool write = writes && (i == 0 || i == 10 || i == 20);
            wire += write ? "*3\r\n$3\r\nSET\r\n" : "*2\r\n$3\r\nGET\r\n";
            wire += "$" + std::to_string(keys[i].size()) + "\r\n" + keys[i] + "\r\n";
            if (write) wire += "$1\r\nv\r\n";
        }
        std::memcpy(client.rbuf(), wire.data(), wire.size());
        client.commit_read(wire.size());
        std::vector<unsigned> batches;
        unsigned passes = 0;
        while (client.rpos() < client.rlen()) {
            require(++passes <= 32, "bounded parse passes");
            const auto before = client.rob().dispatch_id();
            io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&client);
            batches.push_back(client.rob().dispatch_id() - before);
#ifdef TOMO_RLMIX_PREFIX_CONTROL
            // Removed independent completion: model the proposed older-write prefix hold.
            if (!writes)
#endif
                f.loop.drain_local_reads();
            require(client.rob().pending_read_local_count() == 0,
                    "unrelated reads return pending credit before owner executes");
            if (writes) {
                require(client.rob().at(base).state.load() != OpState::Done,
                        "oldest SET deliberately unexecuted");
                require(client.rob().drain([](Op&) {}) == 0,
                        "ROB still holds every younger reply");
            }
        }
        if (quota)
            require(lane.lane_pressure == kReadLocalLanePressureRotations - 1,
                    "quota deferrals never rearm their own pressure window");
        const unsigned reads = writes ? 29 : 32;
        const unsigned expected = quota ? (reads - 1) / quota : 0;
        const auto& stats = io.self_->read_local_stats();
        require(stats.defer_quota == expected && stats.defer_lane_full == 0,
                "exact quota refusal count, no full-lane refusal");
        require(io.self_->read_local_arm_stats_or_null()->write_ring_records == (writes ? 3u : 0u),
                "established mixed stream records exactly three precise writes");
        require(stats.hits == reads && lane.lane_count == 0 && lane.lane_demotion_demand == 0,
                "every read completed and all lane/demotion credits returned");
        std::printf("rlmix writes=%u quota=%u hits=%llu defer_quota=%llu lane_full=%llu parse_batches=",
                    writes ? 3 : 0, quota,
                    (unsigned long long)stats.hits, (unsigned long long)stats.defer_quota,
                    (unsigned long long)stats.defer_lane_full);
        for (auto n : batches) std::printf("%u,", n);
        std::puts("");
        std::fflush(stdout);
        // Execute queued writes only after proving all reads completed independently.
        if (writes) require(f.loop.drain_tasks(true) == 3, "one owner batch of three writes");
        require(client.rob().drain([](Op&) {}) == 32, "ordered retirement after owner progress");
        io.active_.erase(&client);
    }
};
} // namespace tomo
int main() {
    using T = tomo::CoreConcurrencyTest;
    T::require(tomo::command_registry_init(false), "command registry");
    for (unsigned quota : {0u, 4u, 17u}) {
        T::run(false, quota);
        T::run(true, quota);
    }
    T::schedule();
    return 0;
}
