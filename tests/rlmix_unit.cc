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
        ExLoop loop;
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
            require(mode == ThreadMode::Fused && server.placement_.build_fused(server.topo_, nullptr),
                    "place fixture");
            require(server.placement_.total_threads() == 8, "reserve fixture roles");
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
            const auto slots = task_lane_slots(server.nthreads(), server.nshards());
            require(loop.self_->init_task_inbox_local_fused(slots),
                    "allocate the production task inbox");
            loop.cached_now_ms_ = 1000;
            if constexpr (ReadLocal) {
                loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
                loop.read_local_impl().lane =
                    std::make_unique<ReadLocalExImpl::LaneEntry[]>(slots);
                loop.read_local_impl().lane_fallbacks =
                    std::make_unique<ReadLocalFallbackReason[]>(slots);
                loop.read_local_impl().lane_mask = slots - 1;
                loop.read_local_impl().lane_admit_cap = slots;
                auto& deferred = loop.read_local_impl().deferred;
                require(deferred.init(&server, loop.self_), "owner QSBR queue");
                loop.self_->bind_read_local_retire_sink(*deferred.sink());
                loop.self_->set_read_local_lane_active(true);
                loop.self_->publish_read_local_quiescent(server.read_local_epoch());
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
                loop.self_->require_read_local_quiescent();
                loop.self_->set_read_local_lane_active(false);
                loop.self_->publish_read_local_parked(server.read_local_epoch());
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

    // Overfill the local lane by one whole pipeline on every turn. Distinct ROBs
    // let us check ordered wire replies without relying on socket or WB progress.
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
        auto& lane = f.loop.read_local_impl();
        const auto slots = lane.lane_admit_cap;
        require(slots == 8 * 32, "eight producer waves of local handles");
        const auto& stats = io.self_->read_local_stats();
        const auto& counters = f.server.rl_drain_counters(f.owner);
        constexpr unsigned turns = 12;
        for (unsigned turn = 0; turn < turns; ++turn) {
            const auto hits = stats.hits;
            io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(add(writes, write_reply));
            for (unsigned i = 0; i < slots / 32; ++i)
                io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(add(reads, read_reply));
            auto* last = add(reads, read_reply);
            io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(last);
            require(lane.lane_count == slots && stats.hits == hits &&
                    last->capacity_wait() && last->has_frame() && !last->rob().in_flight(),
                    "parser fills lane without draining or consuming the refused frame");
            const auto before = io.self_->notified_task_depth_capped(UINT32_MAX);
            const auto entries = counters.boundary_entries.load();
            f.loop.drain_tasks_read_local_interleaved<false, kGenthreadExBatchOps>();
            require(before == 32 && !io.self_->notified_task_depth_capped(UINT32_MAX) &&
                    counters.boundary_entries.load() - entries == slots &&
                    stats.hits == hits + slots && lane.lane_count == 0,
                    "owner and captured local prefix both finish through the shared sweep");
#ifndef TOMO_RLMIX_NO_RETRY_CONTROL
            io.capacity_wait_retry([&](Client* c) {
                io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(c);
            });
#endif
            require(!last->capacity_wait() && last->rpos() == last->rlen() &&
                    f.loop.drain_local_reads() == 32 && stats.hits == hits + slots + 32,
                    "released space resumes the refused pipeline exactly once");
            f.loop.note_rl_drain_turn();
        }
        require(counters.boundaries.load() == turns * slots / kReadLocalDrainChunkOps &&
                counters.boundary_max.load() == kReadLocalDrainChunkOps,
                "bounded local chunks across the shared owner sweep");
        require(stats.defer_lane_full == turns && !stats.defer_quota &&
                !lane.lane_demotion_demand, "one physical refusal per wave and no debt");
        std::printf("rlmix turns=%u slots=%u full=%llu boundary_entries=%llu boundary_max=%llu\n",
                    turns, slots, (unsigned long long)stats.defer_lane_full,
                    (unsigned long long)counters.boundary_entries.load(),
                    (unsigned long long)counters.boundary_max.load());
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

    static void run(bool writes, unsigned cap) {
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
        // Limit usable handles to force partial prefixes within one ROB window.
        if (cap) lane.lane_admit_cap = cap;
        const unsigned reads = writes ? 29 : 32;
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
        while (client.has_input()) {
            require(++passes <= 32, "bounded parse passes");
            const auto before = client.rob().dispatch_id();
            auto parse = [&](Client* c) { io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(c); };
            if (client.capacity_wait()) io.capacity_wait_retry(parse);
            else parse(&client);
            const unsigned remaining = reads - io.self_->read_local_stats().hits;
            require(lane.lane_count == std::min<unsigned>(lane.lane_admit_cap, remaining) &&
                    client.capacity_wait() == (remaining > lane.lane_admit_cap),
                    "fill precisely the available handles before a refusal");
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
        const unsigned expected = (reads - 1) / lane.lane_admit_cap;
        const auto& stats = io.self_->read_local_stats();
        require(!stats.defer_quota && stats.defer_lane_full == expected &&
                !client.capacity_wait() && passes == expected + 1,
                "each physical refusal costs exactly one additional parse pass");
        require(io.self_->read_local_arm_stats_or_null()->write_ring_records == (writes ? 3u : 0u),
                "established mixed stream records exactly three precise writes");
        require(stats.hits == reads && lane.lane_count == 0 && lane.lane_demotion_demand == 0,
                "every read completed and all lane/demotion credits returned");
        std::printf("rlmix writes=%u cap=%u hits=%llu defer_quota=%llu lane_full=%llu parse_batches=",
                    writes ? 3 : 0, cap,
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
    for (unsigned cap : {0u, 4u, 17u}) {
        T::run(false, cap);
        T::run(true, cap);
    }
    T::schedule();
    return 0;
}
