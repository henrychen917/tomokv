// Production R7 inbox drain: real queues, ROBs, owner dispatch and handlers.
// No listener, io_uring setup, worker loop or timing assertion.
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
            std::fprintf(stderr, "FAIL R7 engagement: %s\n", message);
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
            // This owner-only scheduler fixture has no transport rings. Policy
            // 2's slow-command wake publishes through real IO rings.
            config.wb_policy = 1;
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
        Task prepare(Client& c, std::initializer_list<Slice> args) {
            Op* op = c.rob().acquire<false>();
            require(op != nullptr, "acquire ROB slot");
            for (Slice arg : args) require(op->push_arg(arg), "append argument");
            op->spec = command_lookup(op->arg(0));
            require(op->spec != nullptr, "registered command");
            op->hash = FlatStore::hash_key(op->arg(1));
            op->shard = sid();
            op->state.store(OpState::Issued, std::memory_order_release);
            Task task{&c, c.rob().dispatch_id(), -1, nullptr};
            c.rob().publish();
            return task;
        }
        uint32_t drain() {
            if constexpr (FusedExecutor) {
                if (server.cfg().reorder) return loop.template r7_drain_tasks<>(true);
            } else {
                require(!server.cfg().reorder, "split executor must stay FIFO");
            }
            return loop.template drain_tasks<>(true);
        }
    };

    template <bool ReadLocal>
    static void tracking_lb_drain() {
        Fixture<ReadLocal, true> f(ThreadMode::Fused, 1);
        const bool epoll = g_ring_epoll_mode;
        g_ring_epoll_mode = true;
        require(f.loop.ring_.init(8), "initialize owner completion mailbox");
        g_ring_epoll_mode = epoll;
        f.loop.lb_controller_armed_ = true;
        auto pass = [&] {
            if (f.server.cfg().reorder)
                f.loop.template r7_fused_pass_impl<32, true, false, ReadLocal>();
            else
                f.loop.template fused_pass_impl<32, true, false, ReadLocal>();
        };
        auto acknowledge_other_owners = [&](uint64_t version) {
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
                if (tid != f.owner) f.server.tracking_config_applied(tid, version);
        };
        f.server.climon_tracking_added();
        const uint64_t enabled = f.server.live_config_snapshot(f.owner).version;
        acknowledge_other_owners(enabled);
        require(f.loop.live_config_version_ < enabled && !f.server.tracking_config_ready(enabled),
                "tracking enable must wait for this actual owner");
        f.server.lb_stage_.store(LbStage::IoDrain, std::memory_order_release);
        pass();
        require(f.loop.live_config_version_ == enabled && f.server.tracking_config_ready(enabled),
                "R7 owner did not acknowledge tracking during LB IoDrain");

        // ExDrain owns the shard-vector handover. The same correction must
        // retain its freeze even when a newer configuration is pending.
        f.server.climon_tracking_removed();
        const uint64_t disabled = f.server.live_config_snapshot(f.owner).version;
        acknowledge_other_owners(disabled);
        require(disabled > enabled && !f.server.tracking_config_ready(disabled),
                "second publication must be pending before ExDrain");
        f.server.lb_stage_.store(LbStage::ExDrain, std::memory_order_release);
        f.server.lb_ack(f.owner);
        pass();
        require(f.loop.live_config_version_ == enabled && !f.server.tracking_config_ready(disabled),
                "R7 owner refreshed configuration while ExDrain owned shards");
        f.server.lb_stage_.store(LbStage::Idle, std::memory_order_release);
        pass();
        require(f.loop.live_config_version_ == disabled && f.server.tracking_config_ready(disabled),
                "tracking publication did not finish after ExDrain");
        std::printf(
            "PASS R7 tracking/LB read-local=%u reorder=%d: armed IoDrain receipt, "
            "ExDrain freeze, Idle completion\n",
            ReadLocal, f.server.cfg().reorder);
    }

    inline static std::vector<uint64_t> observed;
    static void record(Shard&, Op& op) {
        observed.push_back(op.hash);
        op.reply.append("+OK\r\n", 5);
    }
    template <bool ReadLocal>
    static void run(ThreadMode mode, int32_t requested, bool expect_available,
                    bool use_sweep = false) {
        require(reorder_available() == expect_available,
                "binary capability differs from expected arm");
        Fixture<ReadLocal> f(mode, requested);
        const int32_t reorder = f.server.cfg().reorder;
        CommandSpec short_op = *command_lookup(Slice("GET"));
        CommandSpec long_op = *command_lookup(Slice("BITCOUNT"));
        short_op.handler = short_op.handler_notify = record;
        long_op.handler = long_op.handler_notify = record;
        const uint32_t count = mode == ThreadMode::Split ? 2 * kSplitDrainCap : 64;
        std::vector<std::unique_ptr<Client>> clients;
        std::vector<Task> tasks;
        for (uint32_t i = 0; i < count; i++) {
            // One ROB slot per connection, all on producer 0, lets the split
            // witness span two quanta even when one quantum exceeds a ROB.
            clients.push_back(std::make_unique<Client>(-1));
            auto& c = *clients.back();
            f.client(c, i + 1);
            Task task = f.prepare(c, {Slice(i % 2 || use_sweep ? "GET" : "BITCOUNT"), Slice("probe")});
            Op& op = c.rob().at(task.op_id);
            op.spec = i % 2 || use_sweep ? &short_op : &long_op;
            if (reorder) r7::learn_stamp(task, f.server.reorder_learning());
            op.hash = i;  // Stable handler-order identity; neither handler reads the store.
            tasks.push_back(task);
            require(f.loop.self_->post_task_quiet(0, task, f.server.thread(0).sig()),
                    "publish all owner tasks");
        }
        const bool active = reorder && r7::shadow_available() && !use_sweep;
        if (active) {
            auto& held = *f.server.held_owner(f.owner);
            held.rotation_ns = held.last_short_ns = now_ns();
        }
        observed.clear();
        uint32_t drained = [&] {
            if constexpr (ReadLocal) {
                if (use_sweep) {
                    require(mode == ThreadMode::Fused, "sweep witness must use the fused owner");
                    return reorder ? f.loop.template r7_sweep<>() : f.loop.template sweep<>();
                }
            }
            return f.drain();
        }();
        if (mode == ThreadMode::Split) {
            // Split owners retire at most kSplitDrainCap tasks per producer per turn.
            // Prove both exact turns; an unbounded drain must fail this witness too.
            require(drained == kSplitDrainCap && observed.size() == kSplitDrainCap,
                    "split first producer quantum");
            const uint32_t second = f.drain();
            require(second == count - kSplitDrainCap && observed.size() == count,
                    "split second producer quantum");
            drained += second;
        }
        require(drained == count && observed.size() == (active ? count / 2 : count),
                "drain lost work or failed to hold long reads");
        std::vector<uint64_t> expected;
        if (active) {
            for (uint32_t i = 1; i < count; i += 2) expected.push_back(i);
            require(observed == expected && f.server.held_owner(f.owner)->size == count / 2,
                    "short tasks must pass held reads from other connections");
            f.loop.held_admit_all(r7::BarrierAdmissions);
            for (uint32_t i = 0; i < count; i += 2) expected.push_back(i);
            const auto& stats = f.server.mode_schedule_stats(f.owner);
            require(stats.reorder_batches.load() == 2 && stats.reorder_permuted_runs.load() > 0,
                    "fresh production held drain did not engage");
        } else {
            for (uint32_t i = 0; i < count; i++) expected.push_back(i);
        }
        require(observed == expected, "production handler order disagrees with held/FIFO oracle");
        require(f.loop.xshard_retries_.empty() && f.loop.ordered_deferred_.empty(),
                "unexpected retry debt");
        for (const auto& task : tasks) {
            Op& op = task.client->rob().at(task.op_id);
            require(op.state.load() == OpState::Done, "all ROB slots completed");
            require(task.client->rob().drain([](Op&) {}) == 1, "ready prefix retires");
        }
        std::printf(
            "PASS R7 production drain %s read-local=%u requested=%d effective=%d: "
            "%u handlers, %s, empty carry\n",
            mode == ThreadMode::Fused ? "1s" : "2s", ReadLocal, requested, reorder,
            count, active ? "held reads" : "FIFO");
    }

    static void held_engagement(bool expect_available) {
        require(reorder_available() == expect_available,
                "binary capability differs from expected arm");
        Fixture<false, true> f(ThreadMode::Fused, 1);
        const bool armed = f.server.cfg().reorder && r7::shadow_available();
        Client a(-1), b(-1); f.client(a, 1); f.client(b, 2);
        auto read = *command_lookup(Slice("BITCOUNT"));
        auto get = *command_lookup(Slice("GET"));
        auto write = *command_lookup(Slice("SET"));
        for (auto* spec : {&read, &get, &write}) spec->handler = spec->handler_notify = record;
        auto post = [&](Client& c, const CommandSpec& spec, unsigned id) {
            auto task = f.prepare(c, {Slice(spec.name), Slice("probe")});
            auto& op = c.rob().at(task.op_id); op.spec = &spec; op.hash = id;
            if (armed) r7::learn_stamp(task, f.server.reorder_learning());
            require(f.loop.self_->post_task_quiet(0, task, f.server.thread(0).sig()), "post engagement");
        };
        if (armed) {
            auto& held = *f.server.held_owner(f.owner);
            held.rotation_ns = held.last_short_ns = now_ns();
        }
        observed.clear(); post(a, read, 0); post(b, get, 1); post(a, write, 2);
        require(f.drain() == 3 && observed == (armed ? std::vector<uint64_t>{1, 0, 2}
                                                                    : std::vector<uint64_t>{0, 1, 2}),
                "write forces its held predecessor after another connection passes");
        if (armed) require(f.server.held_owner(f.owner)->counts[r7::ForcedAdmissions] == 1,
                           "forced admission mechanism did not fire");
        // Full short batches reach the ordinary body without constructing queue entries.
        observed.clear(); post(a, get, 3); post(b, get, 4);
        const auto before = armed ? f.server.held_owner(f.owner)->counts[r7::UniformBatches] : 0;
        require(f.drain() == 2 && observed == std::vector<uint64_t>{3, 4}, "uniform batch stays ordinary");
        if (armed) require(!f.server.held_owner(f.owner)->size &&
                           f.server.held_owner(f.owner)->counts[r7::UniformBatches] == before + 1,
                           "uniform batch counter must witness ordinary admission");
        std::puts("PASS held engagement: bypass, forced own predecessor, uniform ordinary, FIFO twin");
    }

    // The ordinary and generated parsers must retain the same active-set work.
    // Fresh fixtures make an unentered incomplete-frame window an assertion failure.
    template <bool ReadLocal, bool FusedExecutor = ReadLocal>
    static void io_dispatch_membership(ThreadMode mode, int32_t requested) {
        Fixture<ReadLocal, FusedExecutor> f(mode, requested);
        IoLoop io;
        io.srv_ = &f.server;
        io.self_ = &f.server.thread(mode == ThreadMode::Fused ? f.owner : 0);
        if constexpr (ReadLocal) io.fused_executor_ = &f.loop;
        io.refresh_notify_config();  // Match the production pass before parsing.
        Client client(-1), dead(-1);
        f.client(client, 1);
        const std::string key = f.key();
        const std::string wire =
            "*3\r\n$3\r\nSET\r\n$" + std::to_string(key.size()) + "\r\n" + key + "\r\n$1\r\nv\r\n";
        auto parse = [&]<uint32_t B>() {
            if constexpr (B == kGenthreadIfidBatchOps)
                if (f.server.cfg().reorder)
                    return io.r7_parse_and_dispatch<false, B>(&client);
            return io.parse_and_dispatch<false, B>(&client);
        };
        auto dispatch = [&] {
            return mode == ThreadMode::Fused
                       ? parse.template operator()<kGenthreadIfidBatchOps>()
                   : parse.template operator()<0>();
        };
        const uint32_t prefix = wire.size() - 1;
        std::memcpy(client.rbuf(), wire.data(), prefix);
        client.commit_read(prefix);
        require(dispatch() == IoLoop::DispatchResult::NeedInput && client.rpos() == 0 &&
                    client.rob().quiesced() && io.active_.size() == 0 && !client.in_active(),
                "iotemplates incomplete frame entered without dispatch or active membership");
        std::memcpy(client.rbuf() + prefix, wire.data() + prefix, 1);
        client.commit_read(1);
        require(dispatch() == IoLoop::DispatchResult::Progress && client.rpos() == wire.size() &&
                    client.rob().in_flight() == 1,
                "iotemplates completed frame made parser progress");
        require(client.in_active() && io.active_.size() == 1 && io.active_.at(0) == &client,
                "iotemplates dispatched frame has active membership");
        io.mark_active(&client);
        io.fused_executor_completion(&client);
        require(client.in_active() && client.serve_pending() && io.active_.size() == 1,
                "iotemplates active membership is deduplicated");
        dead.mark_dead();
        io.mark_active(&dead);
        io.fused_executor_completion(&dead);
        require(!dead.in_active() && !dead.serve_pending() && io.active_.size() == 1,
                "iotemplates dead client never enters active or serve set");
        std::vector<Task> tasks;
        f.loop.self_->drain_tasks_unmasked([&](const Task& task) { tasks.push_back(task); });
        require(tasks.size() == 1 && tasks[0].client == &client && tasks[0].op_id == 0,
                "iotemplates completed frame posted exactly one owner task");
        CommandSpec spec = *command_lookup(Slice("SET"));
        spec.handler = spec.handler_notify = record;
        client.rob().at(0).spec = &spec;
        client.rob().at(0).hash = 17;
        require(f.loop.self_->post_task_quiet(io.self_->id(), tasks[0], io.self_->sig()),
                "iotemplates requeue owner task");
        observed.clear();
        require(f.drain() == 1 && observed == std::vector<uint64_t>{17} &&
                    client.rob().drain([](Op&) {}) == 1,
                "iotemplates owner progress and ordered retirement");
        std::printf("PASS iotemplates membership %s rl=%u ro=%d\n",
                    mode == ThreadMode::Fused ? "1s" : "2s", ReadLocal, requested);
    }

    static void io_dispatch_membership_all() {
        for (auto mode : {ThreadMode::Fused, ThreadMode::Split})

            for (int32_t requested : {0, 1, -1}) {
                // Split mode refuses a reorder request at boot (validate_config) and
                // Server::init no longer turns one into 0, so 0 is the only split fixture.
                if (mode == ThreadMode::Split && requested != 0) continue;
                if (mode == ThreadMode::Fused)
                    io_dispatch_membership<false, true>(mode, requested);
                else
                    io_dispatch_membership<false>(mode, requested);
                if (mode == ThreadMode::Fused) io_dispatch_membership<true>(mode, requested);
            }
    }

    static void database_dispatch(int32_t requested) {
        Fixture<false, true> f(ThreadMode::Fused, requested, kSingleDatabase ? 1 : 16);
        command_bind_server(&f.server);
        IoLoop io;
        io.srv_ = &f.server;
        io.self_ = &f.server.thread(f.owner);
        Client client(-1), boundary(-1);
        f.client(client, 1);
        constexpr uint8_t logical = kSingleDatabase ? 0 : 3;
        constexpr uint8_t physical = kSingleDatabase ? 0 : 5;
        if constexpr (!kSingleDatabase)
            require(f.server.databases().swap(logical, 9), "initial nonidentity database map");
        // Both identities must reach the initialized fixture owner. A deliberately
        // missing stamp then fails the identity assertion, not a foreign-inbox fault.
        std::string key;
        for (uint32_t i = 0; i < 100000; ++i) {
            const std::string candidate = "reorder-database-" + std::to_string(i);
            if (f.server.router().shard_of(FlatStore::hash_key(slice(candidate))) == f.sid() &&
                f.server.router().shard_of(FlatStore::hash_key(
                    Slice(candidate.data(), candidate.size(), physical))) == f.sid()) {
                key = candidate;
                break;
            }
        }
        require(!key.empty(), "bounded database key search");
        const std::string wire = "*2\r\n$6\r\nSELECT\r\n$1\r\n" + std::to_string(logical) +
                                 "\r\n*2\r\n$8\r\nBITCOUNT\r\n$" + std::to_string(key.size()) +
                                 "\r\n" + key + "\r\n*3\r\n$3\r\nSET\r\n$" +
                                 std::to_string(key.size()) + "\r\n" + key + "\r\n$1\r\nv\r\n";
        std::memcpy(client.rbuf(), wire.data(), wire.size());
        client.commit_read(wire.size());
        auto parse = [&] {
            return f.server.cfg().reorder
                       ? io.r7_parse_and_dispatch<false, kGenthreadIfidBatchOps>(&client)
                       : io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&client);
        };
        require(parse() == IoLoop::DispatchResult::Progress &&
                    client.session().db_index == logical && client.rob().dispatch_id() == 1 &&
                    client.rpos() < client.rlen(),
                "SELECT ends the current parser pass");
        require(client.rob().drain([](Op&) {}) == 1, "SELECT retires before its following pipe");
        if constexpr (!kSingleDatabase) {
            require(!f.server.database_boundary_begin(boundary, f.owner, 0),
                    "fresh SWAPDB boundary must open");
            const uint32_t before = client.rpos();
            (void)parse();
            require(client.flip_backpressure() && client.rpos() == before &&
                        client.rob().dispatch_id() == 1 && client.rob().quiesced(),
                    "armed parser dispatched inside the SWAPDB boundary");
            require(f.server.databases().swap(logical, physical),
                    "publish changed physical database");
            f.server.database_boundary_end(boundary, 0);
            client.set_flip_backpressure(false);
        }
        require(parse() == IoLoop::DispatchResult::Progress && client.rpos() == client.rlen(),
                "database pipe did not resume after the boundary");
        std::vector<Task> queued;
        f.loop.self_->drain_tasks_unmasked([&](const Task& task) { queued.push_back(task); });
        require(queued.size() == 2, "database-stamped tasks missed their expected owner");
        for (const auto& task : queued) {
            const Op& op = client.rob().at(task.op_id);
            require(op.db == logical && op.physical_db == physical && op.arg(1).ns == physical &&
                        op.shard == f.sid() &&
                        op.hash == FlatStore::hash_key(Slice(key.data(), key.size(), physical)),
                    "database stamp/hash/shard must use the post-boundary map");
            require(f.loop.self_->post_task_quiet(f.owner, task, io.self_->sig()),
                    "requeue database pipe");
        }
        if (f.server.cfg().reorder && r7::shadow_available())
            require(r7::learned_length(queued[0], 0) == 2 && r7::learned_length(queued[1], 2) == 0,
                    "database stamping preserves long read and short write ranks");
        require((f.server.cfg().reorder ? f.loop.r7_drain_tasks<>(true)
                                        : f.loop.drain_tasks<>(true)) == 2,
                "database pipe did not execute");
        std::string replies;
        const auto retired = client.rob().drain([&](Op& op) {
            op_materialise_code(op);
            replies.append(op.reply.data(), op.reply.size());
        });
        if (retired != 2 || replies != ":0\r\n+OK\r\n")
            std::fprintf(stderr, "database pipe requested=%d retired=%u replies=%s\n", requested,
                         static_cast<unsigned>(retired), replies.c_str());
        require(retired == 2 && replies == ":0\r\n+OK\r\n", "database pipe replies/retirement");
        command_bind_server(nullptr);
        std::printf(
            "PASS reorder database parser %s requested=%d: SELECT, boundary, stamp, ranks, replies\n",
            kSingleDatabase ? "db0" : "multidb", requested);
    }


};
}  // namespace tomo

int main(int argc, char** argv) {
    using T = tomo::CoreConcurrencyTest;
    if (argc == 2 && std::string(argv[1]) == "iotemplates") {
        T::require(tomo::command_registry_init(false), "command registry");
        T::io_dispatch_membership_all();
        return 0;
    }
    T::require(argc == 3 && (std::string(argv[1]) == "on" || std::string(argv[1]) == "off") &&
                   (std::string(argv[2]) == "shadow" || std::string(argv[2]) == "r7"),
               "supply independently expected capabilities: on|off shadow|r7");
    T::require(tomo::r7::shadow_available() == (std::string(argv[2]) == "shadow"),
               "shadow capability");
    T::require(tomo::command_registry_init(false), "command registry");
    T::held_engagement(std::string(argv[1]) == "on");
    T::tracking_lb_drain<false>();
    T::tracking_lb_drain<true>();
    T::io_dispatch_membership_all();
    for (auto mode : {tomo::ThreadMode::Fused})

        for (uint32_t reorder : {0u, 1u}) T::run<true>(mode, reorder, std::string(argv[1]) == "on");

    for (uint32_t reorder : {0u})
        T::run<false>(tomo::ThreadMode::Split, reorder, std::string(argv[1]) == "on");
    // The idle/parking sweep is shared by the fused scheduler, so trimming the
    // split owner loop must not silently send this path through FIFO.
    T::run<true>(tomo::ThreadMode::Fused, 1, std::string(argv[1]) == "on", true);
    for (int32_t requested : {0, 1}) T::database_dispatch(requested);
    return 0;
}
