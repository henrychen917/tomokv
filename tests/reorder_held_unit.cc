#define TOMO_HELD_UNIT
#define TOMO_LONG_YIELD_TEST_BUDGETS
#include "src/core/reorder.cc"
#include <sched.h>
#include <deque>
#include "src/cmd/latency_tracking.h"
namespace tomo {
struct CoreConcurrencyTest {
    static void require(bool ok, const char* message) {
        if (!ok) {
            std::fprintf(stderr, "FAIL R7 engagement: %s\n", message);
            std::_Exit(1);
        }
    }
    static Slice slice(const std::string& s) { return {s.data(), static_cast<uint32_t>(s.size())}; }

    inline static bool native_ring = false;  // the owner's ring: a mailbox, or a real one
    template <bool ReadLocal, bool FusedExecutor = ReadLocal>
    struct Fixture {
        Server server;
        ExLoop loop;
        uint32_t owner;
        uint64_t key_serial = 0;
        std::deque<std::string> distinct;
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
                                              : server.placement_.build_fused(server.topo_, nullptr),
                    "place fixture");
            require(server.placement_.total_threads() == 8, "reserve fixture roles");
            Config config;
            config.databases = databases;
            config.thread_mode = mode;
            config.shards = 16;
            // Pass the raw knob through production initialization. Pre-resolving it
            // here hid boot/allocation defects from the previous split witness.
            config.reorder = reorder;
#if TOMO_STRICT_BUILD
            config.strict_order = mode == ThreadMode::Fused;
#endif
            config.read_local = ReadLocal;
            config.atomic = config.key_lb = config.client_lb = 1;
            config.save.clear();
            config.enable_debug_command = DebugCommandMode::Yes;
            require(server.init(config), "initialize in-memory fixture");
            // Deletion control: erase the result of the new boot allocation.
            if (ExLoop::held_test_control_ == 13 && server.cfg().reorder)
                server.reorder_learn_storage_.reset();
            require(server.nthreads() == 8 && server.nshards() == 16, "gate geometry");
            const bool epoll = g_ring_epoll_mode;
            g_ring_epoll_mode = !native_ring;
            require(loop.ring_.init(8), "initialize owner completion mailbox");
            g_ring_epoll_mode = epoll;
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
            require(server.reorder_learning() &&
                        bool(server.held_owner(owner)) == bool(server.cfg().reorder),
                    "every owner has history and only reorder has held storage");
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
            // A service cut may leave an uncollected prefix. Tests of held
            // policy finish the finite input, without admitting held work.
            const auto prior = server.fused_drain_budget(owner).sweep->cuts;
            const auto first = visit();
            const auto depth = first + loop.self_->notified_task_depth_capped(UINT32_MAX);
            uint32_t total = first;
            if (total == depth || !loop.round_inbox_open()) return total;
            require(server.fused_drain_budget(owner).sweep->cuts > prior, "split by a cut");
            auto& sweep = *server.fused_drain_budget(owner).sweep;
            do {
                const auto cuts = sweep.cuts;
                auto n = visit();
                total += n;
                if (!loop.round_inbox_open()) return total;
                require(n && (total >= depth || sweep.cuts > cuts),
                        "only a measured cut can split the finite fixture");
            } while (total < depth);
            return total;
        }
        uint32_t visit() {
            if constexpr (FusedExecutor) {
                if (server.cfg().reorder) return loop.template r7_drain_tasks<>(true);
            } else {
                require(!server.cfg().reorder, "split executor must stay FIFO");
            }
            return loop.template drain_tasks<>(true);
        }
    };

    inline static uint64_t clock_ns = 1000;
    inline static std::vector<uint64_t> seen;
    static uint64_t clock() { return clock_ns; }
    static bool slow_probe(const Op& op) {
        return op.spec->id == command_lookup(Slice("BITPOS"))->id ||
               op.spec->id == command_lookup(Slice("LPOS"))->id;
    }
    static void record(Shard&, Op& op) {
        seen.push_back(op.hash);
        clock_ns += slow_probe(op) ? 100 : 1;
        reply_ok(op.sink());
    }
    using F = Fixture<false, true>;
    static void enqueue(F& f, Task t) {
        require(f.loop.self_->post_task_quiet(0, t, f.server.thread(0).sig()), "enqueue held witness");
    }
    static auto& state(F& f) { return *f.server.held_owner(f.owner); }
    static Task stamped(F& f, Task t) {
        const auto& op = t.client->rob().at(t.op_id);
        r7::parser_stamp(t, *op.spec, op, f.loop.owner_late(op));
        return t;
    }
    static void select_at(cost::Worker& worker, unsigned offset) {
        for (uint64_t seed = 0; seed < 4096; ++seed) {
            if ((std::mt19937_64(seed)() & (cost::B-1)) != offset) continue;
            worker.sampler = cost::Sampler(seed);
            return;
        }
        require(false, "seed for selected start");
    }
    static Task task(F& f, Client& c, const CommandSpec& spec, uint64_t id, const char* key = "probe") {
        Task t = f.prepare(c, {Slice(spec.name), Slice(key)});
        auto& op = c.rob().at(t.op_id); op.spec = &spec; op.hash = id;
        return stamped(f, t);
    }
    // S3 compares command keys, not the synthetic hash used by record().
    static Task independent(F& f, Client& c, const CommandSpec& spec, uint64_t id) {
        f.distinct.push_back("held-" + std::to_string(f.distinct.size()));
        return task(f, c, spec, id, f.distinct.back().c_str());
    }
    static void init(F& f) {
        // Fix the cost history independently of host timing. Exercise both
        // parser prediction and the executing owner's authoritative rank.
        auto* costs = f.server.reorder_learning();
        auto& worker = costs->workers[f.owner];
        f.server.fused_drain_budget(f.owner).sweep->cost.seed(1, 1000000 * rounds::width);
        for (auto name : {"GET", "SET", "BITPOS", "BITCOUNT", "LPOS"}) {
            const auto id = command_lookup(Slice(name))->id;
            const bool late = id != command_lookup(Slice("GET"))->id &&
                              id != command_lookup(Slice("SET"))->id;
            for (unsigned width = 0; width < cost::widths; ++width) {
                const auto cell = id * cost::widths + width;
                auto& history = worker.table.cells[cell];
                if (late) for (int i=0;i<4;++i) history.observe(32*cost::recovery,32);
                else history.observe(0,32);
                worker.hints.publish(f.owner,cell,costs->generation(),!late);
                worker.hints.collect(costs->generation());
            }
        }
        // The synthetic clock used by record() advances in single nanoseconds.
        f.loop.seed_round_cost();
        f.loop.long_yield_service_end_ = 0;
        clock_ns = 1000; seen.clear(); f.loop.held_test_clock_ = clock;
        command_bind_server(&f.server);
        f.loop.refresh_live_config();
    }
    static void finish(F& f) {
        f.loop.held_admit_all(r7::BarrierAdmissions);
        f.loop.long_yield_rotation(true);
        f.loop.held_test_clock_ = nullptr;
        command_bind_server(nullptr);
    }
    static void record19(Shard& shard, Op& op) {
        const auto before = clock_ns;
        record(shard, op);
        clock_ns = before + (slow_probe(op) ? 10000 : 1000);
    }
    static void revision19() {
        F f(ThreadMode::Fused, 1); init(f);
        Client a(-1); f.client(a, 1);
        auto get = *command_lookup(Slice("GET")); get.handler = record19;
        auto slow = *command_lookup(Slice("BITPOS")); slow.handler = record19;
        const unsigned ranks[] = {2,1,1,1,2,1};
        for (unsigned i = 0; i < 6; ++i) {
            auto t = task(f, a, ranks[i] == 2 ? slow : get, i);
            t.shard = ~int32_t(ranks[i]); state(f).push(t, clock_ns);
        }
        auto& worker = f.server.reorder_learning()->workers[f.owner];
        auto& head = worker.table.cells[cost::shape(a.rob().at(0))];
        auto& follower = worker.table.cells[cost::shape(a.rob().at(1))];
        const auto prior_head = head.seen, prior_follower = follower.seen;
        select_at(worker,0);
        f.loop.held_admit_unit(clock_ns);
        require(worker.starts == 1 && worker.selected == 1 && worker.accepted == 1 &&
                head.seen == prior_head+1 && follower.seen == prior_follower,
                "single long unit sampled alone");
        select_at(worker,1); // sample the middle follower
        require(seen == std::vector<uint64_t>({0}), "follower batch stops before long");
        f.loop.held_admit_unit(clock_ns);
        require(state(f).counts[r7::FollowerBatchTasks] >= 3,
                "follower batch contains three tasks");
        require(seen == std::vector<uint64_t>({0,1,2,3}), "follower batch is maximal and ordered");
        require(worker.starts == 4 && worker.selected == 2 && worker.accepted == 2 &&
                head.seen == prior_head+1 && follower.seen == prior_follower+1,
                "follower sample times one command rather than batch");
        require(state(f).size == 2 && state(f).connections[state(f).slot(&a)].count == 2,
                "batch membership decremented per task");
        f.loop.held_admit_unit(clock_ns); f.loop.held_admit_unit(clock_ns);
        require(seen == std::vector<uint64_t>({0,1,2,3,4,5}), "follower FIFO order");
        require(state(f).counts[r7::FollowerBatches] == 2 &&
                state(f).counts[r7::FollowerBatchTasks] == 4, "follower batch counters");
        // Multiple clients keep the fixed ROB window while exceeding one batch.
        std::vector<std::unique_ptr<Client>> clients;
        const unsigned total = kExecBatch + 3;
        for (unsigned i = 0; i < total; ++i) {
            clients.push_back(std::make_unique<Client>(-1));
            f.client(*clients.back(), i + 2);
            auto t = task(f, *clients.back(), get, 100 + i);
            t.shard = ~int32_t{1}; state(f).push(t, clock_ns);
        }
        f.loop.held_admit_unit(clock_ns);
        require(state(f).size == 3, "follower run bounded by ordinary batch size");
        f.loop.held_admit_unit(clock_ns);
        require(!state(f).size, "follower run remainder drained");
        finish(f);
    }
    // These checks are about one service. Each begins with an even account, and with something owed even
    // when no time has passed: carrying over and paying back are checked in v13_reorder_turns.cc.
    static void even(F& f) {
        f.loop.long_yield_idle_ = false;
        f.loop.long_yield_account_ = {};
        f.loop.long_yield_account_.owed = clock_ns <= std::max(state(f).service_end, f.loop.long_yield_service_end_);
    }
    static void holds() {
        F f(ThreadMode::Fused, 1); init(f);
        Client a(-1), b(-1); f.client(a, 1); f.client(b, 2);
        auto long_op = *command_lookup(Slice("BITPOS"));
        auto get = *command_lookup(Slice("GET"));
        long_op.handler = long_op.handler_notify = record;
        get.handler = get.handler_notify = record;
        enqueue(f, task(f,a,long_op,1)); enqueue(f,task(f,a,long_op,2,"other")); enqueue(f,task(f,b,get,3));
        f.drain();
        require(seen == std::vector<uint64_t>{3} && state(f).size == 2,
                "inbox empty must not flush held tasks");
        require(state(f).connections[state(f).slot(&a)].count == 2, "disjoint reads held");
        require(f.loop.long_yield_park_pending(), "held queue prevents park");
        require(!f.loop.owner_quiesced() && !a.safe_to_release(), "handoff and client close wait for held tasks");
        clock_ns += 20;
        even(f), f.loop.held_owner_service([](void*) { return true; });
        require(seen == std::vector<uint64_t>({3,1}) && state(f).size == 1,
                "guaranteed service admits one long then yields to inbound work");
        finish(f);
        require(seen == std::vector<uint64_t>({3,1,2}), "read followers admitted in order");
    }
    static void budgets() {
        F f(ThreadMode::Fused,1); init(f);
        Client a(-1), b(-1), shorts(-1); f.client(a,1); f.client(b,2); f.client(shorts,3);
        auto long_op = *command_lookup(Slice("BITPOS")); auto get = *command_lookup(Slice("GET"));
        long_op.handler = long_op.handler_notify = record; get.handler = get.handler_notify = record;
        enqueue(f,task(f,a,long_op,0));
        // S3 holds protected reads only. Use the same rank with a cheap handler.
        auto cheap = *command_lookup(Slice("BITCOUNT"));
        cheap.handler = cheap.handler_notify = record;
        for(unsigned i=1;i<=3;++i) enqueue(f,independent(f,a,cheap,i));
        enqueue(f,task(f,b,long_op,4)); f.drain();
        // One long unit exhausts the zero guarantee and returns to inbound work.
        clock_ns = state(f).service_end;
        even(f), f.loop.held_owner_service([](void*) {return true;});
        require(seen == std::vector<uint64_t>{0} && state(f).size == 4,
                "one whole long unit before returning to sockets");
        enqueue(f,task(f,shorts,get,100)); f.drain();
        clock_ns = state(f).service_end + 3;
        even(f), f.loop.held_owner_service([](void*) {return true;});
        require(seen == std::vector<uint64_t>({0,100,1,2,3}) && state(f).size == 1,
                "guarantee serves three short units despite inbound, then stops before next long");
        enqueue(f,task(f,shorts,get,101)); f.drain();
        clock_ns = state(f).service_end + 3;
        even(f), f.loop.held_owner_service([](void*) {return true;});
        require(seen == std::vector<uint64_t>({0,100,1,2,3,101,4}) && !state(f).size,
                "held work progresses under continuous short arrivals");
        finish(f);
    }
    static void revision8() {
        F f(ThreadMode::Fused,1); init(f);
        Client a(-1), b(-1); f.client(a,1); f.client(b,2);
        auto long_op = *command_lookup(Slice("BITPOS"));
        auto get = *command_lookup(Slice("GET"));
        long_op.handler = long_op.handler_notify = record;
        get.handler = get.handler_notify = record;
        for (unsigned i=0;i<32;++i) enqueue(f,independent(f,a,long_op,i));
        f.drain();
        clock_ns = state(f).service_end;
        even(f), f.loop.held_owner_service([](void*) {return true;});
        require(seen.size() == 1 && state(f).counts[r7::Turns] == 1,
                "a turn of 32 held reads gives way like one of a single read");
        clock_ns = state(f).service_end + 250;
        even(f), f.loop.held_owner_service([](void*) {return true;});
        require(seen.size() == 4 && state(f).counts[r7::TurnUnits] == 4, "and is as long as the others had");
        f.loop.held_admit_all(r7::BarrierAdmissions);
        seen.clear();
        enqueue(f,task(f,a,long_op,100));
        for(unsigned i=0;i<31;++i) enqueue(f,task(f,b,get,200+i));
        f.loop.held_test_calls_ = 0;
        f.drain();
        require(seen.size() == 31 && f.loop.held_test_calls_ == 1,
                "mixed runnable tasks use one ordinary batch");
        f.loop.held_admit_all(r7::BarrierAdmissions);
        seen.clear();
        enqueue(f,task(f,b,get,400));
        enqueue(f,task(f,a,long_op,401));
        enqueue(f,task(f,b,get,402));
        f.drain();
        require(seen == std::vector<uint64_t>({400,402}) && state(f).size == 1,
                "runnable spans never include an intervening held task");
        f.loop.held_admit_all(r7::BarrierAdmissions);
        for(unsigned i=0;i<8;++i) enqueue(f,task(f,b,get,300+i));
        r7::held_candidate_calls = 0;
        f.loop.held_test_scans_ = 0;
        const auto uniform_before = state(f).counts[r7::UniformBatches];
        f.drain();
        require(r7::held_candidate_calls == 0,
                "uniform rank scan touches no Op");
        require(f.loop.held_test_scans_ == 0 && state(f).counts[r7::UniformBatches] == uniform_before + 1,
                "a gather of ordinary commands is not looked at again");
        finish(f);
    }
    // A long read never begins inside a sweep, with or without short work around it. Behind the sweep it
    // begins at once when nobody waits, and a write of its key finds it done.
    static void revision10() {
        F f(ThreadMode::Fused,1); init(f);
        Client a(-1), b(-1); f.client(a,1); f.client(b,2);
        auto long_op = *command_lookup(Slice("BITPOS"));
        auto get = *command_lookup(Slice("GET"));
        auto write = *command_lookup(Slice("SET"));
        long_op.handler = long_op.handler_notify = record;
        get.handler = get.handler_notify = record;
        write.handler = write.handler_notify = record;
        for (unsigned i=0;i<8;++i) enqueue(f,independent(f,a,long_op,i));
        f.drain();
        require(state(f).size==8 && seen.empty(), "long reads are set aside without short work too");
        unsigned looks = 0;
        while (state(f).size && ++looks < 100) f.loop.held_owner_service();
        require(seen == std::vector<uint64_t>({0,1,2,3,4,5,6,7}) && looks <= 8,
                "and begin behind the sweep, in order, when nobody waits");
        enqueue(f,task(f,b,get,8)); enqueue(f,task(f,a,long_op,9)); f.drain();
        require(state(f).size==1 && seen.back()==8,"a long read behind a short one is held");
        enqueue(f,task(f,a,write,10)); f.drain();
        require(!state(f).size && seen[seen.size()-2]==9 && seen.back()==10,
                "a write finds its held predecessor done");
        finish(f);
    }
    static void revision9(unsigned control = 0) {
        for (uint64_t since : {0u, 350u})
        for (unsigned depth : {31u, 32u, 64u, 128u}) {
            if (control == 9 && !since) continue;
            F f(ThreadMode::Fused,1); init(f);
            // A connection has only 64 ROB slots. Distinct connections also prove
            // the multi-client witness independently of the scheduling result.
            Client a(-1), b(-1), c(-1); f.client(a,1); f.client(b,2); f.client(c,3);
            auto long_op = *command_lookup(Slice("BITPOS"));
            auto get = *command_lookup(Slice("GET"));
            long_op.handler = long_op.handler_notify = record;
            get.handler = get.handler_notify = record;
            for (unsigned i=0;i<depth;++i)
                enqueue(f,independent(f,i < 48 ? a : (i < 96 ? b : c),long_op,i));
            f.drain();
            auto& stats = f.server.mode_schedule_stats(f.owner);
            require(stats.reorder_batches.load() == depth &&
                    stats.reorder_max_batch.load() == 1 &&
                    stats.reorder_permuted_runs.load() == 0,
                    "held-only batches count without fabricated permutations");
            // A later batch can pass an earlier held task from a different
            // connection: count one batch, even though two tasks pass it.
            Client shorts(-1); f.client(shorts,4);
            enqueue(f,task(f,shorts,get,1000)); enqueue(f,task(f,shorts,get,1001));
            f.drain();
            require(stats.reorder_permuted_runs.load() == 1 &&
                    state(f).counts[r7::ShortPassHeld] == 2,
                    "permutation witness counts batches across drain boundaries");
            // A batch with only one connection remains single-client even when
            // other connections have held debt.
            require(stats.reorder_multi_client_runs.load() == 0,
                    "multi-client witness counts incoming batches only");
            clock_ns = state(f).service_end + since;
            const uint64_t before = clock_ns;
            const auto units = state(f).counts[r7::TurnUnits];
            even(f), f.loop.held_owner_service([](void*) {return true;});
            // As long as everything else took, for 31 held reads as for 128.
            const unsigned expected = since ? (since + 99) / 100 : 1;
            require(clock_ns - before == expected * 100 && state(f).size == depth - expected,
                    "a turn is as long as the others had, whatever is held");
            require(state(f).counts[r7::TurnUnits] - units == expected,
                    "turn units count actual handler admissions");
            std::string info;
            append_reorder_info(info,f.server.mode_schedule_stats(),f.server.nthreads(),
                                f.server.held_owners());
            require(info.find("reorder_held_admissions:" + std::to_string(expected) + "\r\n") != std::string::npos &&
                    info.find("reorder_held_peak:" + std::to_string(depth) + "\r\n") != std::string::npos &&
                    info.find("reorder_permuted_runs:1\r\n") != std::string::npos,
                    "INFO reads held owner snapshots and honest batch evidence");
            finish(f);
        }
    }
    // Held reads wait to begin and a paused command waits to go on: both do, by equal time.
    static void sides() {
        F f(ThreadMode::Fused, 1); init(f);
        Client a(-1), b(-1); f.client(a, 1); f.client(b, 2);
        auto spec = *command_lookup(Slice("BITPOS")); spec.handler = spec.handler_notify = record;
        const auto key = f.key();
        const std::string value(1 << 20, 'x');
        enqueue(f, f.prepare(b, {Slice("SET"), slice(key), slice(value)})); f.drain();
        f.loop.held_test_clock_ = [] { return clock_ns += 10; };  // a slice takes time as well
        f.loop.long_yield_limit_ = 64;
        enqueue(f, stamped(f, f.prepare(b, {Slice("BITCOUNT"), slice(key)}))); f.drain();
        require(state(f).size == 1, "a read in slices is held first");
        for (unsigned i = 0; i < 40; ++i) enqueue(f, independent(f, a, spec, i));
        f.drain();
        const auto& held = state(f);
        for (unsigned turns = 0; turns < 100; ++turns) {
            slices::targets[slices::Bits] = {};  // one vector per slice
            even(f), f.loop.held_owner_service([](void*) { return true; });
        }
        const auto begun = held.counts[r7::BegunNs], went_on = held.counts[r7::WentOnNs];
        // Within a turn a paused command gets one slice, so its half is not exact. Beginning always first
        // would leave it nothing until the last held read has begun.
        const auto got = "a paused command goes on beside held reads that begin: " + std::to_string(begun) +
                         " ns begun, " + std::to_string(went_on) + " gone on, held " + std::to_string(held.size);
        require(held.size && begun && 2 * went_on >= begun, got.c_str());
        f.loop.held_test_clock_ = clock;
        finish(f);
    }
    // The reply of long work goes to a worker that sleeps: the message leaves with the turn. The next pass
    // of this owner would send it too, and until that one is over the reply lies there.
    static void announced(bool reorder) {
        const bool epoll = std::exchange(g_ring_epoll_mode, false);
        native_ring = true;
        F f(ThreadMode::Fused, reorder);
        native_ring = false;
        Ring sleeper;
        require(sleeper.init(8) && f.loop.ring_.wake_fd() < 0, "two real rings");
        auto& io = f.server.thread(1);
        io.set_ring(&sleeper);
        io.arm_blocked();
        Client a(-1); f.client(a, 1);
        a.set_ifid_thread(1);
        a.set_wb_slot(io.assign_wb_slot(&a));
        const auto key = f.key();
        const std::string value(1 << 20, 'x');
        Op set;
        for (auto arg : {Slice("SET"), slice(key), slice(value)}) require(set.push_arg(arg), "SET arguments");
        set.spec = command_lookup(set.arg(0));
        set.hash = FlatStore::hash_key(set.arg(1));
        set.shard = f.sid();
        set.spec->handler(f.server.shard(f.sid()), set);
        if (reorder) init(f);
        f.loop.long_yield_limit_ = 32768;
        slices::targets[slices::Bits] = {};
        auto read = f.prepare(a, {Slice("BITCOUNT"), slice(key)});
        enqueue(f, reorder ? stamped(f, read) : read); f.drain();
        const auto& op = a.rob().at(read.op_id);
        const auto received = [&] {
            unsigned wakes = 0;
            sleeper.submit_and_wait(1, 1);
            sleeper.for_each_cqe([&](io_uring_cqe* cqe) { wakes += ur_kind(cqe->user_data) == UrKind::Wake; });
            return wakes;
        };
        // The next pass of this owner sends what is left, and the sleeper takes its door and sleeps again: a
        // read that pauses with its data says so, and that notice is not the one that is meant here.
        const auto settle = [&] {
            if (f.loop.ring_.unsent()) f.loop.ring_.submit_and_reap();
            while (received()) {}
            for (uint32_t w = 0; w < std::remove_reference_t<decltype(io.ready())>::kWords; ++w) io.ready().take(w);
        };
        settle();
        require(op.state.load() != OpState::Done, "long work waits for its turn");
        for (unsigned turns = 0;; ++turns) {
            require(turns < 1000, "the command is finished");
            const auto busy = [](void*) { return true; };  // one slice per turn
            if (reorder) even(f), f.loop.held_owner_service(busy);
            else f.loop.long_yield_owner_service(busy);
            if (op.state.load() == OpState::Done) break;
            settle();
        }
        require(io.ready().any(), "the reply is ready and its door is up");
        const auto wakes = received(), sent = unsigned(f.loop.self_->sig().wakes_sent);
        const auto got = "the message to a sleeping worker leaves with the turn: reorder " + std::to_string(reorder) +
                         ", received " + std::to_string(wakes) + ", written " + std::to_string(sent);
        require(wakes == 1, got.c_str());
        io.clear_blocked();
        io.set_ring(nullptr);
        g_ring_epoll_mode = epoll;
        if (reorder) finish(f);
        else f.loop.long_yield_rotation(true);
        f.loop.long_yield_limit_ = 262144;
    }
    static void forced() {
        F f(ThreadMode::Fused, 1); init(f);
        Client a(-1); f.client(a,1);
        auto long_op = *command_lookup(Slice("BITPOS")); auto set = *command_lookup(Slice("SET"));
        long_op.handler = long_op.handler_notify = record; set.handler = set.handler_notify = record;
        // A single gather must also recognize a dependency created inside
        // that gather. Inbox-head forcing cannot cover this path.
        Task group[] = {task(f,a,long_op,1), task(f,a,set,2)};
        f.loop.held_batch(group, 2);
        require(seen == std::vector<uint64_t>({1,2}) && !state(f).size,
                "non-holdable follower must admit its held predecessors first");
        require(state(f).counts[r7::ForcedAdmissions] == 1, "forced admission evidence"); finish(f);
    }
    static void selective() {
        F f(ThreadMode::Fused,1); init(f);
        Client a(-1), b(-1); f.client(a,1); f.client(b,2);
        auto long_op = *command_lookup(Slice("BITPOS")); auto get = *command_lookup(Slice("GET"));
        auto set = *command_lookup(Slice("SET"));
        for(auto* spec : {&long_op,&get,&set}) spec->handler = spec->handler_notify = record;
        enqueue(f,task(f,a,long_op,1)); enqueue(f,task(f,b,long_op,2));
        enqueue(f,independent(f,a,long_op,3)); enqueue(f,independent(f,b,long_op,4));
        set.flags |= CmdFlags::Transaction;
        enqueue(f,task(f,a,set,5)); f.drain();
        require(seen == std::vector<uint64_t>({1,3,5}) && state(f).size == 2 &&
                !state(f).contains(&a) && state(f).contains(&b),
                "forced admission removes only its connection and preserves remaining FIFO");
        finish(f);
        require(seen == std::vector<uint64_t>({1,3,5,2,4}),"other connection FIFO survives selective removal");
    }
    static void special() {
        F f(ThreadMode::Fused, 1); init(f);
        Client a(-1), b(-1); f.client(a,1); f.client(b,2);
        auto long_op = *command_lookup(Slice("BITPOS")); auto barrier = *command_lookup(Slice("GET"));
        barrier.flags |= CmdFlags::Admin;
        long_op.handler = long_op.handler_notify = record; barrier.handler = barrier.handler_notify = record;
        Task group[] = {task(f,a,long_op,1), task(f,b,barrier,2)};
        f.loop.held_batch(group, 2);
        require(seen == std::vector<uint64_t>({1,2}) && !state(f).size,
                "special must admit all held tasks first");
        require(state(f).counts[r7::BarrierAdmissions] == 1, "barrier evidence"); finish(f);
    }
    // A command of the whole server is served although long reads arrive faster than they are finished. It
    // waits for those that were held when it came, and nothing more is held until it has run.
    static void barrier_progress() {
        F f(ThreadMode::Fused, 1); init(f);
        // The smallest allowance: a lane whose head waits begins one held read per sweep.
        f.server.fused_drain_budget(f.owner).sweep->cost.seed(1, 0);
        auto slow = *command_lookup(Slice("BITPOS")); slow.handler = slow.handler_notify = record;
        auto whole = *command_lookup(Slice("GET")); whole.flags |= CmdFlags::AllShards;
        whole.handler = whole.handler_notify = record;
        std::vector<std::unique_ptr<Client>> readers;
        for (unsigned i = 0; i < 16; ++i) f.client(*readers.emplace_back(std::make_unique<Client>(-1)), i + 2);
        uint64_t id = 0;
        const auto arrive = [&](unsigned n) {
            for (; n; --n, ++id) enqueue(f, independent(f, *readers[id % readers.size()], slow, id));
        };
        arrive(4); f.drain();
        require(state(f).size == 4, "four reads are held");
        Client b(-1); f.client(b, 1);
        b.set_ifid_thread(1);  // a lane of its own
        const auto t = task(f, b, whole, 100000);
        require(f.loop.self_->post_task_quiet(1, t, f.server.thread(1).sig()), "post to the second lane");
        const auto& op = b.rob().at(t.op_id);
        unsigned sweeps = 0;
        while (op.state.load() != OpState::Done && ++sweeps < 100) {
            arrive(4);
            f.visit();
            clock_ns = state(f).service_end + 1;
            even(f), f.loop.held_owner_service([](void*) { return true; });
        }
        const auto got = "a command of the whole server does not wait for reads that came after it: " + std::to_string(sweeps) +
                         " sweeps, " + std::to_string(state(f).size) + " held";
        require(sweeps < 16, got.c_str());
        // And holding goes on behind it.
        for (unsigned i = 0; i < 3; ++i) f.drain();
        ++f.server.fused_drain_budget(f.owner).sweep->generation;
        ++f.server.fused_drain_budget(f.owner).sweep->generation;
        const auto before = state(f).size;
        arrive(1); f.drain();
        require(state(f).size == before + 1, "holding goes on behind it");
        finish(f);
    }
    static void barrier_policy() {
        // Exercise every narrowed flag, plus real scatter/tagged carrier metadata below.
        const uint32_t flags[] = {CmdFlags::RandomShard, CmdFlags::CursorShard,
            CmdFlags::ScriptRoute, CmdFlags::Blocking, CmdFlags::Transaction,
            CmdFlags::StreamRoute, CmdFlags::SubcmdRoute, CmdFlags::ConnLocal};
        for (auto flag : flags)
        for (bool member : {false, true}) {
            F f(ThreadMode::Fused, 1); init(f);
            Client a(-1), b(-1); f.client(a, 1); f.client(b, 2);
            auto slow = *command_lookup(Slice("BITPOS"));
            auto special = *command_lookup(Slice("SET"));
            slow.handler = slow.handler_notify = record;
            special.handler = special.handler_notify = record;
            special.flags |= flag;
            enqueue(f, task(f, a, slow, 1));
            if (member) enqueue(f, task(f, b, slow, 2));
            f.drain();
            auto t = task(f, b, special, 3);
            // An explicit shard models a demotion/phase with no parser rank.
            t.shard = f.sid();
            const auto classifications = FusedExLoop::held_test_barrier_classifications_;
            // Exercise the barrier itself before S3 can resolve the dependency
            // while selecting the inbox head. Check the subsequent dispatch too.
            f.loop.held_admit_special(t);
            require(!member || seen == std::vector<uint64_t>{2},
                    "special admits its own read before write");
            require(FusedExLoop::held_test_barrier_classifications_ == classifications + 1,
                    "nonempty owner classifies the special once");
            require(state(f).counts[r7::BarrierEmptySpecials] == unsigned(!member),
                    "empty special evidence before dispatch");
            enqueue(f,t); f.drain();
            const std::vector<uint64_t> expected = member ? std::vector<uint64_t>{2,3} : std::vector<uint64_t>{3};
            require(seen == expected, "special admits its own read before write");
            require(state(f).size == 1 && state(f).contains(&a),
                    "special preserves unrelated held read");
            // Only a kind that runs alone is looked at again when it is dispatched.
            require(state(f).counts[r7::BarrierConnectionAdmissions] == unsigned(member) &&
                    state(f).counts[r7::BarrierEmptySpecials] == unsigned(cost::mandatory(special)) + unsigned(!member),
                    "connection and empty special evidence");
            finish(f);
        }
        for (uint32_t flag : {CmdFlags::Admin, CmdFlags::AllShards, CmdFlags::ConfigRoute,
                              CmdFlags::PubSub}) {
            F f(ThreadMode::Fused, 1); init(f);
            Client a(-1), b(-1); f.client(a, 1); f.client(b, 2);
            auto slow = *command_lookup(Slice("BITPOS")); slow.handler = slow.handler_notify = record;
            enqueue(f, task(f, a, slow, 1)); f.drain();
            auto spec = *command_lookup(Slice("GET")); spec.flags |= flag;
            auto t = task(f, b, spec, 2);
            f.loop.held_admit_special(t);
            require(!state(f).size && seen == std::vector<uint64_t>{1},
                    "control must empty held queue");
            require(state(f).counts[r7::BarrierAllAdmissions] == 1, "all admission evidence");
            finish(f);
        }
        for (bool sentinel : {false, true}) {
            F f(ThreadMode::Fused, 1); init(f);
            Client a(-1); f.client(a, 1);
            auto slow = *command_lookup(Slice("BITPOS")); slow.handler = slow.handler_notify = record;
            enqueue(f, task(f, a, slow, 1)); f.drain();
            Task control{sentinel ? &a : nullptr, UINT64_MAX, f.sid(), nullptr};
            f.loop.held_admit_special(control);
            require(!state(f).size, "ownerless and sentinel controls empty held queue"); finish(f);
        }
    }
    static void barrier_empty() {
        F f(ThreadMode::Fused,1); init(f);
        Client b(-1); f.client(b,2);
        auto spec = *command_lookup(Slice("SET")); spec.flags |= CmdFlags::Transaction;
        spec.handler = spec.handler_notify = record;
        const auto before = FusedExLoop::held_test_barrier_classifications_;
        enqueue(f,task(f,b,spec,3)); f.drain();
        require(seen == std::vector<uint64_t>{3} &&
                FusedExLoop::held_test_barrier_classifications_ == before &&
                state(f).counts[r7::BarrierEmptySpecials] == 0,
                "empty owner executes special without classification or count");
        finish(f);
    }
    static void barrier_write() {
        F f(ThreadMode::Fused, 1); init(f);
        Client a(-1), b(-1); f.client(a,1); f.client(b,2);
        const auto key = f.key();
        enqueue(f, f.prepare(b,{Slice("SET"),slice(key),Slice("\0",1)})); f.drain();
        auto slow = *command_lookup(Slice("BITPOS")); slow.handler = slow.handler_notify = record;
        enqueue(f,task(f,a,slow,99));
        auto read = f.prepare(b,{Slice("BITPOS"),slice(key),Slice("1")});
        enqueue(f,stamped(f,read)); f.drain();
        auto write = f.prepare(b,{Slice("SET"),slice(key),Slice("\x80",1)});
        auto special = *b.rob().at(write.op_id).spec;
        special.flags |= CmdFlags::Transaction;
        b.rob().at(write.op_id).spec = &special;
        enqueue(f,write); f.drain();
        require(result(b,read) == ":-1\r\n" && result(b,write) == "+OK\r\n" &&
                state(f).size == 1 && state(f).contains(&a),
                "special write observes own held BITPOS before mutation");
        finish(f);
    }
    // A command over several keys comes to a worker as one task for all of its shards there. It waits for the
    // held reads of its connection on any of its keys, whichever shard they lie in, and for no others.
    static void whole_unit() {
        for (unsigned at : {0, 1}) for (bool same : {true, false}) {
            F f(ThreadMode::Fused, 1); init(f);
            const auto& shards = f.loop.self_->shards();
            require(shards.size() == 2, "two shards at this owner");
            const auto named = [&](unsigned nth, const char* tag) {
                for (unsigned i = 0;; ++i) {
                    auto k = tag + std::to_string(i);
                    if (f.server.router().shard_of(FlatStore::hash_key(slice(k))) == shards[nth]->id()) return k;
                }
            };
            const std::string keys[] = {named(0, "one-"), named(1, "two-")}, other = named(at, "other-");
            Client b(-1); f.client(b, 9);
            auto slow = *command_lookup(Slice("BITPOS")); slow.handler = slow.handler_notify = record;
            const std::string& name = same ? keys[at] : other;
            auto read = task(f, b, slow, 10, name.c_str());
            auto& before = b.rob().at(read.op_id);
            before.shard = shards[at]->id(); before.hash = FlatStore::hash_key(slice(name));
            state(f).push(read, clock_ns);
            ScatterArenaPool pool;
            auto carrier = f.prepare(b, {Slice("MSET"), slice(keys[0]), Slice("x"), slice(keys[1]), Slice("y")});
            auto& op = b.rob().at(carrier.op_id);
            ScatterDispatch dispatch; dispatch.by_worker = true;
            require(xshard_prepare(f.server, op, pool, 0, b.id(), dispatch, false, &b) == ScatterPrepare::Ready,
                    "an MSET over two shards of one owner");
            require(dispatch.nshards == 1, "one task for both");
            op.attach_scatter_state(dispatch.state);
            b.atomic_group_started();
            Task unit{&b, carrier.op_id, xshard_dispatch_shard(dispatch, 0), dispatch.state};
            f.loop.held_batch(&unit, 1);
            require(state(f).contains(&b) != same, same ? "the read of one of its keys goes first"
                                                        : "a read of another key is no reason to wait");
            for (unsigned pass = 0; pass < 16 && op.state.load() != OpState::Done; ++pass) {
                f.loop.service_atomic_deferred(); f.loop.r7_drain_tasks<>(true); f.loop.flush_xshard_commits();
            }
            require(op.state.load() == OpState::Done, "the MSET completes");
            finish(f);
            xshard_retire(f.server, f.server.thread(0), f.loop.ring_, b, op, pool, 0, nullptr, nullptr, nullptr);
            f.loop.atomic_cleanup_cycle(256); pool.reap_deferred();
        }
    }
    static void barrier_participants() {
        // Two owners of one server, real prepared scatter and EXEC metadata.
        // Admission is tested before executing/abandoning each prepared activation.
        for (bool atomic : {false,true}) {
            F f(ThreadMode::Fused,1); init(f); f.server.set_atomic_enabled(atomic);
            FusedExLoop other;
            other.srv_ = &f.server; other.self_ = &f.server.thread(1);
            const bool epoll = g_ring_epoll_mode; g_ring_epoll_mode = true;
            require(other.ring_.init(8), "second participant mailbox"); g_ring_epoll_mode = epoll;
            require(other.self_->init_task_inbox_local_fused(), "second participant inbox");
            other.cached_now_ms_ = 1000; other.refresh_live_config();
            other.slowlog_armed_ = false;
            other.bind_fused_completion(nullptr, [](void*,Client*) {});
            other.held_test_clock_ = clock;
            auto& second = *f.server.held_owner(1);
            Client a(-1), b(-1); f.client(a,1); f.client(b,2);
            const auto key = f.key();
            const int32_t sid2 = other.self_->shards().front()->id();
            std::string key2;
            for(unsigned i=0;key2.empty() && i<10000;++i) {
                auto k = "barrier-other-" + std::to_string(i);
                if(f.server.router().shard_of(FlatStore::hash_key(slice(k))) == sid2) key2=k;
            }
            require(!key2.empty(), "second participant key");
            auto slow = *command_lookup(Slice("BITPOS")); slow.handler = slow.handler_notify = record;
            for (auto* loop : {&f.loop, &other}) {
                auto& held = *f.server.held_owner(loop->self_->id());
                const int32_t sid = loop->self_->shards().front()->id();
                // Reads of the key that the MSET writes at this owner, from its own connection and from another.
                const auto& name = loop == &f.loop ? key : key2;
                auto push = [&](Client& c,uint64_t id) {
                    auto t = task(f,c,slow,id,name.c_str());
                    auto& op = c.rob().at(t.op_id);
                    op.shard = sid; op.hash = FlatStore::hash_key(slice(name));
                    held.push(t,clock_ns);
                };
                push(a,10+sid); push(b,20+sid);
            }
            ScatterArenaPool pool;
            auto carrier = f.prepare(b,{Slice("MSET"),slice(key),Slice("x"),slice(key2),Slice("y")});
            auto& op = b.rob().at(carrier.op_id);
            ScatterDispatch dispatch;
            require(xshard_prepare(f.server,op,pool,0,b.id(),dispatch,false,&b) == ScatterPrepare::Ready,
                    "real two-owner scatter preparation");
            require(dispatch.nshards == 2, "two scatter participants");
            op.attach_scatter_state(dispatch.state);
            if (dispatch.atomic_write) b.atomic_group_started();
            for (auto* loop : {&f.loop, &other}) {
                auto& held = *f.server.held_owner(loop->self_->id());
                const int32_t sid = loop->self_->shards().front()->id();
                Task fragment{&b,carrier.op_id,sid,dispatch.state};
                // First admission is through the actual armed batch. Subsequent phases
                // use the production retry queues and inboxes below.
                loop->held_batch(&fragment,1);
                require(!held.contains(&b) && held.contains(&a),
                        "every participant admits own predecessors on phase reentry");
            }
            for(unsigned pass=0;pass<16 && op.state.load()!=OpState::Done;++pass) {
                for(auto* loop : {&f.loop,&other}) {
                    loop->service_xshard_retries();
                    loop->service_atomic_deferred();
                    loop->service_ordered_deferred();
                    loop->r7_drain_tasks<>(true);
                    loop->flush_xshard_commits();
                }
            }
            require(op.state.load()==OpState::Done, "two-owner special completes through phase retries");
            require(state(f).contains(&a) && second.contains(&a),
                    "phase retries preserve unrelated held reads on every owner");
            xshard_retire(f.server,f.server.thread(0),f.loop.ring_,b,op,pool,0,nullptr,nullptr,nullptr);
            f.loop.atomic_cleanup_cycle(256); other.atomic_cleanup_cycle(256); pool.reap_deferred();
            // Tagged WATCH/EXEC metadata uses the same policy; prepare through public IO API.
            std::string error; Config cfg;
            require(acl_initialize(f.server,cfg,error), "barrier EXEC ACL");
            MultiExecState* exec = nullptr;
            auto issue = [&](std::initializer_list<Slice> args) {
                Op cmd; for(auto arg:args) require(cmd.push_arg(arg),"barrier EXEC argv");
                cmd.spec = command_lookup(cmd.arg(0));
                return multi_handle_io(f.server,b,cmd,0,exec);
            };
            require(issue({Slice("MULTI")}) == MultiIoAction::LocalDone, "barrier MULTI");
            require(issue({Slice("SET"),slice(key),Slice("v")}) == MultiIoAction::LocalDone,
                    "barrier queued SET");
            require(issue({Slice("EXEC")}) == MultiIoAction::Dispatch && exec, "barrier EXEC prepare");
            auto tagged = multi_make_task(&b,carrier.op_id,f.sid(),exec);
            require(multi_task_connection_barrier(tagged), "keyed EXEC has connection scope");
            if (!state(f).contains(&a)) state(f).push(task(f,a,slow,49),clock_ns);
            auto t = task(f,b,slow,50); state(f).push(t,clock_ns);
            f.loop.held_admit_special(tagged);
            require(!state(f).contains(&b) && state(f).contains(&a),
                    "tagged EXEC admits own predecessors");
            require(multi_prepare_close(f.server,b,0) == nullptr,
                    "unpublished EXEC teardown clears its session pointer");
            require(issue({Slice("WATCH"),slice(key)}) == MultiIoAction::Dispatch && exec,
                    "barrier WATCH prepare");
            tagged = multi_make_task(&b,carrier.op_id,f.sid(),exec);
            require(multi_task_connection_barrier(tagged), "WATCH has connection scope");
            if (!state(f).contains(&a)) state(f).push(task(f,a,slow,51),clock_ns);
            state(f).push(task(f,b,slow,52),clock_ns);
            f.loop.held_admit_special(tagged);
            require(!state(f).contains(&b) && state(f).contains(&a),
                    "WATCH admits own held predecessors");
            auto* close = multi_prepare_close(f.server,b,0);
            require(close != nullptr, "WATCH close retains owner teardown metadata");
            if (!state(f).contains(&a)) state(f).push(task(f,a,slow,55),clock_ns);
            auto cleanup = multi_make_task(nullptr,UINT64_MAX,f.sid(),close);
            f.loop.held_admit_special(cleanup);
            require(!state(f).size, "tagged close control empties held queue");
            multi_abandon_unpublished(close);
            require(issue({Slice("MULTI")}) == MultiIoAction::LocalDone, "broad MULTI");
            require(issue({Slice("SET"),slice(key),Slice("v")}) == MultiIoAction::LocalDone,
                    "broad queued SET");
            require(issue({Slice("CONFIG"),Slice("GET"),Slice("maxmemory")}) == MultiIoAction::LocalDone, "broad queued child");
            require(issue({Slice("EXEC")}) == MultiIoAction::Dispatch && exec, "broad EXEC prepare");
            tagged = multi_make_task(&b,carrier.op_id,f.sid(),exec);
            require(!multi_task_connection_barrier(tagged), "broad EXEC child retains global scope");
            if (!state(f).contains(&a)) state(f).push(task(f,a,slow,53),clock_ns);
            state(f).push(task(f,b,slow,54),clock_ns);
            f.loop.held_admit_special(tagged);
            require(!state(f).size, "tagged broad control empties held queue");
            require(multi_prepare_close(f.server,b,0) == nullptr, "unpublished broad EXEC teardown");
            other.held_admit_all(r7::BarrierAdmissions);
            other.held_test_clock_ = nullptr;
            acl_shutdown();
            finish(f);
        }
    }
    static void learning_boot() {
        {
            F f(ThreadMode::Fused, 0);
            require(f.server.reorder_learning() && !f.server.held_owner(f.owner),
                    "FIFO shares S2 history without held storage");
            require(f.server.reorder_learning_debug(false).find("reference") != std::string::npos,
                    "FIFO reports cost history");
        }
        F f(ThreadMode::Fused, 1); init(f);
        require(f.server.reorder_learning(), "reorder on has learner before first rotation");
        Client c(-1); f.client(c, 1);
        auto debug = [&](const char* argument) {
            Task t = f.prepare(c, {Slice("DEBUG"), Slice("REORDER-LEARN"), Slice(argument)});
            auto& op = c.rob().at(t.op_id);
            op.spec->handler(*f.loop.self_->shards().front(), op);
            return std::string(op.reply.data(), op.reply.size());
        };
        require(debug("0").find("ERR REORDER-LEARN expects TABLE|STATS") != std::string::npos,
                "learning disable switch is rejected");
        require(debug("1").find("ERR REORDER-LEARN expects TABLE|STATS") != std::string::npos,
                "learning enable switch is rejected");
        require(debug("STATS").find("reference") != std::string::npos,
                "learner stats available immediately at boot");
        require(debug("TABLE").front() == '$', "learner table remains a bulk diagnostic");
        finish(f);
    }
    static void capacity(bool fail = false) {
        F f(ThreadMode::Fused, 1); init(f);
        state(f).growth_control = FusedExLoop::held_test_control_;
        auto long_op = *command_lookup(Slice("BITPOS")); long_op.handler = long_op.handler_notify = record;
        std::vector<std::unique_ptr<Client>> clients;
        // Four full ROBs prove the parser window bounds each follower chain.
        for (unsigned c=0;c<5;++c) {
            clients.push_back(std::make_unique<Client>(-1)); f.client(*clients.back(),c+1);
            if (c == 4) state(f).fail_growth = fail;  // fault the 256 -> 512 growth
            const unsigned n = c==4 ? 1 : 64;
            for(unsigned i=0;i<n;++i) {
                enqueue(f,independent(f,*clients.back(),long_op,c*64+i)); f.drain();
            }
            if(n==64) require(!clients.back()->rob().acquire<false>(), "held ROB stops at 64");
        }
        if (fail) require(state(f).size==256 && seen==std::vector<uint64_t>{256} &&
                state(f).counts[r7::HeldGrowFailures]==1, "allocation failure runs only the unfunded task");
        else require(state(f).size == 257 && seen.empty() && state(f).capacity==512 &&
                state(f).counts[r7::HeldGrows]==std::countr_zero(512u/r7::kHeldCap) && !state(f).counts[r7::HeldFull],
                "257th hold grows without inline admission");
        enqueue(f,independent(f,*clients.back(),long_op,257)); f.drain();
        require(state(f).size==(fail ? 256u : 258u) && state(f).contains(clients.back().get()) == !fail, "follower survives growth");
        finish(f);
        require(seen.size() == 258, "all tasks admitted once");
        if (fail) require(seen[0] == 256 && seen[1] == 257 &&
                          state(f).counts[r7::HeldGrowFailures] == 2, "no eviction on repeated failure");
        for(unsigned i=0;i<(fail ? 256u : 258u);++i)
            require(seen[i + (fail ? 2 : 0)]==i,"grown queue executes FIFO");
        even(f), f.loop.held_owner_service();
        require(state(f).capacity==r7::kHeldCap && state(f).counts[r7::HeldShrinks]==1,
                "empty owner service releases grown storage");
        for(const auto& connection:state(f).connections)
            require(!connection.client && !connection.count,"empty membership retains no pointer");
    }
    static void full_follower() {
        F f(ThreadMode::Fused,1); init(f);
        auto spec=*command_lookup(Slice("BITPOS")); spec.handler=spec.handler_notify=record;
        std::array<std::unique_ptr<Client>,5> clients;
        for(auto& c:clients) c=std::make_unique<Client>(-1);
        unsigned id=0;
        for(unsigned c=0;c<5;++c) {
            f.client(*clients[c],c+1);
            for(unsigned j=0;j<(c==4 ? 4u : 63u);++j) {
                enqueue(f,independent(f,*clients[c],spec,id++)); f.drain();
            }
        }
        enqueue(f,independent(f,*clients[4],spec,id++)); f.drain();
        require(state(f).size==257 && seen.empty() && state(f).capacity==512,
                "full ring follower grows behind predecessors");
        finish(f);
        for(unsigned i=0;i<id;++i) require(seen[i]==i,"full follower keeps connection FIFO");
    }
    static void wrapped_growth() {
        r7::HeldOwner held;
        held.growth_control = FusedExLoop::held_test_control_;
        std::array<std::unique_ptr<Client>, 20> clients;
        for(auto& c:clients) c=std::make_unique<Client>(-1);
        auto push = [&](unsigned id) {
            Task t{}; t.client=clients[id%clients.size()].get(); t.op_id=id;
            require(held.make_room(),"wrapped fixture growth succeeds"); held.push(t,id);
        };
        for(unsigned i=0;i<200;++i) push(i);
        for(unsigned i=0;i<150;++i) require(held.take(0).task.op_id==i,"initial prefix FIFO");
        for(unsigned i=200;i<750;++i) push(i);
        require(held.capacity==1024 && held.counts[r7::HeldGrows]==std::countr_zero(1024u/r7::kHeldCap),
                "all growths including two wrapped growths");
        for(unsigned i=150;i<750;++i) {
            require(held.entry(0).task.op_id==i && held.entry(0).since==i,
                    "wrapped growth preserves FIFO and timestamps");
            unsigned count=0;
            for(unsigned j=i;j<750;++j) count += j%clients.size()==i%clients.size();
            require(held.connections[held.slot(clients[i%clients.size()].get())].count==count,
                    "growth preserves membership counts");
            held.take(0);
        }
        held.release_empty();
        require(held.capacity==r7::kHeldCap,"wrapped empty release");
        for(unsigned i=0;i<256;++i) push(i);
        held.fail_growth=true;
        require(!held.make_room() && held.counts[r7::HeldGrowFailures]==1 && held.size==256,
                "failed allocation leaves queue intact");
        require(held.take(0).task.op_id==0,"failed growth last resort admits oldest");
        push(256);
        for(unsigned i=1;i<=256;++i) require(held.take(0).task.op_id==i,"failure preserves FIFO");
        held.fail_growth=false;
        for(unsigned i=0;i<=65536;++i) push(i);
        require(held.size==65537 && !held.counts[r7::HeldFull], "past the retired 64K cap");
        held.sequence = UINT64_MAX;
        require(!held.make_room() && held.counts[r7::HeldFull]==1 && held.size==65537,
                "sequence exhaustion counted without changing membership");
        for(unsigned i=0;i<=65536;++i) require(held.take(0).task.op_id==i,"large FIFO intact");
        require(held.make_room() && !held.sequence, "empty queue safely resets its sequence");
    }
    static std::string result(Client& c, Task t) {
        Op& op = c.rob().at(t.op_id); return {op.reply.data(), op.reply.size()};
    }
    static void results() {
        F f(ThreadMode::Fused,1); init(f);
        const auto key = f.key();
        Client a(-1); f.client(a,1);
        Task seed = f.prepare(a,{Slice("SET"),slice(key),Slice("\0",1)});
        enqueue(f,seed); f.drain();
        Task read = f.prepare(a,{Slice("BITPOS"),slice(key),Slice("1")});
        enqueue(f,stamped(f,read)); f.drain();
        require(state(f).size == 1,"BITPOS waits");
        Task set = f.prepare(a,{Slice("SET"),slice(key),Slice("v")});
        enqueue(f,set); f.drain();
        Task get = f.prepare(a,{Slice("GET"),slice(key)}); enqueue(f,get); f.drain();
        require(result(a,read) == ":-1\r\n" && result(a,set) == "+OK\r\n" &&
                result(a,get) == "$1\r\nv\r\n", "BITPOS SET GET arrival-order results");
        finish(f);
    }
    static void yields() {
        F f(ThreadMode::Fused,1); init(f);
        const auto key = f.key(); const std::string value(524289,char(255));
        Client a(-1), b(-1); f.client(a,1); f.client(b,2);
        enqueue(f,f.prepare(a,{Slice("SET"),slice(key),slice(value)})); f.drain();
        const auto other = f.key();
        enqueue(f,f.prepare(a,{Slice("SET"),slice(other),slice(value)})); f.drain();
        f.loop.long_yield_limit_ = 32768;
        f.loop.held_test_clock_ = [] { return clock_ns += 10; };  // time passes: who had more waits
        f.server.set_latency_tracking(true);
        f.loop.refresh_live_config();
        slices::targets[slices::Bits] = {};
        latency_tracking_bind(true); latency_tracking_reset();
        f.loop.slowlog_arm_ = SlowlogArm{0,0,true};
        f.loop.slowlog_armed_ = true;
        slowlog_set_threshold(0);  // the recorder asks for the setting of this moment, too
        const auto logged = slowlog_entries_recorded();
        Task read = f.prepare(a,{Slice("BITCOUNT"),slice(key)});
        enqueue(f,stamped(f,read)); f.drain();
        require(!f.loop.long_yield_pending_ && slowlog_entries_recorded() == logged,
                "held BITCOUNT not started or timed");
        // S3 may bypass an unrelated short read. Make the second key a
        // protected GET with a measured late rank, retaining the borrowed reply.
        Task follower = f.prepare(a,{Slice("GET"),slice(other)});
        auto& costs = *f.server.reorder_learning();
        auto& worker = costs.workers[f.owner];
        const auto cell = cost::shape(a.rob().at(follower.op_id));
        for (int i=0;i<4;++i) worker.table.cells[cell].observe(32*cost::recovery,32);
        worker.hints.publish(f.owner, cell, costs.generation(), false);
        worker.hints.collect(costs.generation());
        enqueue(f,stamped(f,follower)); f.drain();
        require(state(f).size == 2, "both disjoint protected reads held");
        clock_ns = state(f).service_end;
        even(f), f.loop.held_owner_service([](void*) {return true;});
        require(state(f).size == 1 && f.loop.long_yield_pending_ &&
                f.loop.long_yield_pending_->size() == 1 &&
                f.server.long_yield_stats(f.owner).commands.load() == 1,
                "held BITCOUNT suspends through ordinary path exactly once");
        clock_ns = state(f).service_end;
        even(f), f.loop.held_owner_service([](void*) {return true;});
        require(state(f).size == 1 && a.rob().at(read.op_id).state.load() != OpState::Done,
                "one shared budget services a continuation without flushing held followers");
        // Beginning and going on take equal time: it is the follower's turn when they are even.
        for (unsigned turns = 0; turns < 8 && a.rob().at(follower.op_id).state.load() != OpState::Done; ++turns) {
            clock_ns = state(f).service_end;
            even(f), f.loop.held_owner_service([](void*) {return true;});
        }
        require(a.rob().at(read.op_id).state.load() != OpState::Done &&
                a.rob().at(follower.op_id).state.load() == OpState::Done,
                "suspended continuation releases read follower");
        for(unsigned i=0;i<32;++i) f.loop.long_yield_rotation(false,true);
        require(result(a,read) == ":4194312\r\n","continuation result");
        require(slowlog_entries_recorded() == logged + 2,
                "BITCOUNT and follower each slowlogged exactly once");
        slowlog_set_threshold(-1);
        Op histogram;
        for (auto* arg : {"LATENCY","HISTOGRAM","BITCOUNT"}) histogram.push_arg(Slice(arg));
        latency_tracking_histogram(histogram);
        const std::string bytes(histogram.reply.data(),histogram.reply.size());
        require(bytes.find("$5\r\ncalls\r\n:1\r\n") != std::string::npos,
                "BITCOUNT latency histogram records exactly one completion");
        auto& borrowed = a.rob().at(follower.op_id);
        require(borrowed.zc_ptr && borrowed.zc_len == value.size(), "admitted GET completes with borrowed reply");
        f.server.shard(f.sid()).store().unborrow(borrowed.zc_ptr);
        borrowed.zc_ptr = nullptr; borrowed.zc_len = 0; borrowed.zc_shard = -1;
        latency_tracking_bind(false);
        finish(f);
    }
    static void prepare() {
        F f(ThreadMode::Fused,1); init(f);
        Client a(-1); f.client(a,1);
        auto long_op = *command_lookup(Slice("BITPOS")); long_op.handler = long_op.handler_notify = record;
        enqueue(f,task(f,a,long_op,1)); f.drain();
        SnapshotManager manager;
        manager.epoch_.store(1);
        manager.phase_.store(SnapshotManager::Phase::Preparing);
        // Preparing is entered out of band, as for a snapshot-start CQE. No writer
        // or ring is needed to prove admission precedes prepare's first store step.
        f.loop.begin_snapshot(&manager);
        f.loop.snapshot_control_pass();
        require(state(f).size == 0 && state(f).counts[r7::PrepareAdmissions] == 1 &&
                seen == std::vector<uint64_t>{1},"snapshot prepare drains before acknowledgement");
        for (unsigned i = 0; i <= f.loop.self_->shards().size(); ++i)
            f.loop.snapshot_control_pass();
        require(f.loop.snapshot_owner_state_ == FusedExLoop::SnapshotOwnerState::Prepared &&
                !state(f).size && manager.ready_owners_.load() == 1,
                "snapshot ready acknowledgement follows empty held queue");
        manager.phase_.store(SnapshotManager::Phase::Freeze);
        f.loop.snapshot_control_pass();
        require(manager.frozen_owners_.load() == 1 && !state(f).size,
                "snapshot freeze acknowledgement follows empty held queue");
        manager.phase_.store(SnapshotManager::Phase::Idle);
        for (auto* shard : f.loop.self_->shards()) shard->store().snapshot_cancel();
        f.loop.snapshot_owner_state_ = FusedExLoop::SnapshotOwnerState::None;
        f.loop.snapshot_manager_ = nullptr;
        finish(f);
    }
    static void watched_writer() {
        F f(ThreadMode::Fused,1); init(f);
        const auto key = f.key();
        Client a(-1), b(-1); f.client(a,1); f.client(b,2);
        std::atomic<uint64_t> epoch{0}; std::atomic<bool> aborted{false};
        std::atomic<uint32_t> refs{0};
        auto& shard = f.server.shard(f.sid());
        require(shard.watch_append_reservation(TxnKeyName::borrowed(slice(key), FlatStore::hash_key(slice(key))),
            Shard::WatchReservation{&epoch,&epoch,&aborted,&refs,&b,0,false,true}),
            "WATCH reservation installed");
        Task read = f.prepare(a,{Slice("BITPOS"),slice(key),Slice("1")});
        enqueue(f,stamped(f,read)); f.drain();
        Task write = f.prepare(a,{Slice("SET"),slice(key),Slice("v")});
        enqueue(f,write); f.drain();
        require(!state(f).size && f.loop.xshard_retries_.size() == 1 &&
                a.rob().at(read.op_id).state.load() == OpState::Done &&
                a.rob().at(write.op_id).atomic_hazard(),
                "WATCH-blocked SET stays in ordinary retry queue, never held");
        auto barrier = *command_lookup(Slice("GET")); barrier.flags |= CmdFlags::Admin;
        barrier.handler = barrier.handler_notify = record;
        enqueue(f,task(f,b,barrier,3)); f.drain();
        require(!state(f).size && f.loop.ordered_deferred_.empty() && seen.empty() &&
                f.loop.self_->notified_task_depth_capped(UINT32_MAX)==1,
                "fresh special stays in inbox until retry opens it");
        aborted.store(true);
        f.loop.service_xshard_retries(); f.loop.service_ordered_deferred();
        require(f.drain()==1, "fresh special admitted exactly once");
        require(a.rob().at(write.op_id).state.load() == OpState::Done &&
                f.loop.xshard_retries_.empty() && seen == std::vector<uint64_t>{3},
                "ordinary retry and special resume after WATCH release");
        xshard_cleanup_shard_at(shard,UINT64_MAX,UINT64_MAX,256);
        finish(f);
    }
    // S1 closes the inbox while debt remains. Reach the admission guard
    // directly with an older write and a held read from the same client.
    static void deferred_admission() {
        F f(ThreadMode::Fused,1); init(f);
        Client a(-1); f.client(a,1);
        auto set = *command_lookup(Slice("SET")), slow = *command_lookup(Slice("BITPOS"));
        set.handler = set.handler_notify = slow.handler = slow.handler_notify = record;
        f.loop.ordered_deferred_.push_back(task(f,a,set,1));
        state(f).push(task(f,a,slow,2),clock_ns);
        f.loop.held_admit_one(0,r7::HeldAdmissions);
        require(!state(f).size && seen.empty() && f.loop.ordered_deferred_.size() == 2,
                "held read must wait behind older deferred write");
        require(f.loop.service_ordered_deferred() == 2 && seen == std::vector<uint64_t>({1,2}),
                "deferred admission preserves connection order");
        finish(f);
    }
    // Real refused writer followed by more than one deferred service quantum.
    static void deferred_order(bool snapshot = false) {
        F f(ThreadMode::Fused,1); init(f);
        Client a(-1), b(-1); f.client(a,1); f.client(b,2);
        const auto key = f.key();
        std::atomic<uint64_t> epoch{0}; std::atomic<bool> aborted{false};
        std::atomic<uint32_t> refs{0};
        auto& shard = f.server.shard(f.sid());
        require(shard.watch_append_reservation(TxnKeyName::borrowed(slice(key), FlatStore::hash_key(slice(key))),
            Shard::WatchReservation{&epoch,&epoch,&aborted,&refs,&a,0,false,true}), "reservation");
        auto get = *command_lookup(Slice("GET")); get.handler = get.handler_notify = record;
        auto set = *command_lookup(Slice("SET")); set.handler = set.handler_notify = record;
        auto slow = *command_lookup(Slice("BITPOS")); slow.handler = slow.handler_notify = record;
        enqueue(f, f.prepare(b,{Slice("SET"),slice(key),Slice("v")}));
        for (unsigned i=0;i<40;++i) enqueue(f,task(f,b,get,100+i));
        enqueue(f,task(f,a,set,1)); enqueue(f,task(f,a,slow,2));
        require(f.visit() == kGenthreadExBatchOps && f.loop.xshard_retries_.size()==1 &&
                !state(f).size && f.loop.ordered_deferred_.size()==kGenthreadExBatchOps-1,
                "refusal closes inbox after the gathered suffix");
        const auto pending = f.loop.self_->notified_task_depth_capped(UINT32_MAX);
        require(pending == 43-kGenthreadExBatchOps && !f.visit() && !state(f).size,
                "retry must precede the untouched write and held candidate");
        aborted.store(true);
        f.loop.service_xshard_retries();
        f.loop.service_ordered_deferred<kGenthreadExBatchOps/2>();
        require(f.loop.xshard_retries_.empty() && !f.loop.ordered_deferred_.empty() &&
                !f.visit() && !state(f).size, "partial service keeps the inbox closed");
        while (!f.loop.ordered_deferred_.empty()) f.loop.service_ordered_deferred();
        require(f.drain()==pending && state(f).size==1 && seen.size()==41 && seen.back()==1,
                "deferred suffix then fresh write, before holding own read");
        if (snapshot) {
            f.loop.snapshot_backlogs_.resize(f.server.nshards());
            f.loop.snapshot_owner_state_ = FusedExLoop::SnapshotOwnerState::Preparing;
        }
        f.loop.held_admit_one(0,r7::HeldAdmissions);
        f.loop.snapshot_owner_state_ = FusedExLoop::SnapshotOwnerState::None;
        while (!f.loop.ordered_deferred_.empty()) f.loop.service_ordered_deferred();
        require(seen.size()==42 && seen[40]==1 && seen[41]==2,
                "write executes before own held read");
        xshard_cleanup_shard_at(shard,UINT64_MAX,UINT64_MAX,256); finish(f);
    }
    static void progress_order() {
        F f(ThreadMode::Fused,1); init(f);
        Client a(-1); f.client(a,1);
        auto slow = *command_lookup(Slice("BITPOS")); slow.handler = slow.handler_notify = record;
        auto set = *command_lookup(Slice("SET")); set.handler = set.handler_notify = record;
        enqueue(f,task(f,a,slow,1)); f.drain();
        require(state(f).size==1,"read held before snapshot progress wait");
        f.loop.self_->bind_fused_executor_hooks(&f.loop,
            [](void* p) {
                auto* loop = static_cast<FusedExLoop*>(p);
                if (FusedExLoop::held_test_control_ != 31)
                    return loop->r7_fused_baseline_pass();
                // Both production passes now check S3 dependencies. The FIFO
                // control must bypass the head check as well as held_batch.
                return loop->self_->drain_tasks_unmasked([&](const Task& task) {
                    loop->learn_exec_batch_prefetched(&task,1);
                });
            }, nullptr);
        enqueue(f,task(f,a,set,2));
        // Unlike direct unmasked fixture drains, the boot progress hook consumes
        // the production notification mask. Finish the producer's parse-pass flush.
        f.loop.self_->flush_task_notify(0,f.loop.ring_,f.loop.self_->sig());
        f.loop.self_->progress_fused_executor();
        if (FusedExLoop::held_test_control_ == 31)
            require(seen==std::vector<uint64_t>({2}) && state(f).size==1 &&
                    state(f).counts[r7::ForcedAdmissions]==0,
                    "FIFO progress reproduction executes later write with earlier read still held");
        require(seen==std::vector<uint64_t>({1,2}),
                "snapshot progress hook must admit held read before own write");
        finish(f);
    }
    static void admission_cost() {
        F f(ThreadMode::Fused,1); init(f);
        auto slow = *command_lookup(Slice("BITPOS")); slow.handler = slow.handler_notify = record;
        std::vector<std::unique_ptr<Client>> clients;
        for (unsigned i=0;i<1024;++i) {
            clients.push_back(std::make_unique<Client>(-1)); f.client(*clients.back(),i+1);
        }
        const unsigned live_slots = clients.size() * kRobWindow;
        for (unsigned i=0;i<live_slots;++i) {
            require(state(f).make_room(),"grow held queue to cap");
            state(f).push(task(f,*clients[i%1024],slow,i),clock_ns);
        }
        require(state(f).size==live_slots,"cost witness at cap");
        const auto before=state(f).counts[r7::AdmissionTouches];
        f.loop.held_admit_all(r7::ForcedAdmissions,clients[1023].get());
        require(seen.size()==64,"connection admission removes exactly its entries");
        for(unsigned i=0;i<64;++i) require(seen[i]==1023+i*1024,"connection arrival order");
        require(state(f).counts[r7::AdmissionTouches]-before<=5*64,
                "connection admission touches only admitted entries and neighbours");
        std::printf("PASS heldorder cap=%u admitted=64 entry_touches=%llu\n", live_slots,
            static_cast<unsigned long long>(state(f).counts[r7::AdmissionTouches]-before));
        seen.clear(); f.loop.held_admit_all(r7::BarrierAdmissions);
        unsigned expected=0;
        for(auto id:seen) {
            if(expected%1024==1023) ++expected;
            require(id==expected++,"remaining global arrival order survives selective removal");
        }
        require(!state(f).size,"global barrier removes remainder");
        finish(f);
    }
    static void ownerless_runtime() {
        F f(ThreadMode::Fused,1); init(f);
        auto owners = std::move(f.server.held_owners_);
        Task task{nullptr,UINT64_MAX,f.sid(),nullptr};
        auto& worker=f.server.reorder_learning()->workers[f.owner];
        select_at(worker,0);
        f.loop.learn_exec_batch_prefetched(&task,1);
        require(!worker.starts && !worker.selected && !worker.accepted &&
                cost::Sampler(worker.sampler).select(), "ownerless cleanup preserves the draw");
        f.loop.ordered_deferred_.push_back(task);
        f.loop.learn_exec_batch_prefetched(&task,1);
        require(f.loop.ordered_deferred_.size()==2,
                "ownerless admission preserves deferred debt");
        f.loop.r7_fused_baseline_pass();
        require(f.loop.ordered_deferred_.empty(),"ownerless progress drains deferred debt");
        f.server.held_owners_=std::move(owners);
        finish(f);
    }
    static void unsampled_batches() {
        F f(ThreadMode::Fused,1); init(f);
        Task tasks[kExecBatch];
        for(auto& t:tasks) t={nullptr,UINT64_MAX,f.sid(),nullptr};
        auto& worker=f.server.reorder_learning()->workers[f.owner];
        select_at(worker,0); FusedExLoop::held_test_exec_spans_=0;
        for (unsigned i=0; i<4; ++i) {
            // Controls model charging a cleanup start and splitting the
            // execution span around a draw, both removed with the old sampler.
            if (FusedExLoop::held_test_control_ == 33 && !i) worker.select();
            if (FusedExLoop::held_test_control_ == 36) {
                f.loop.learn_exec_batch_prefetched(tasks,1);
                f.loop.learn_exec_batch_prefetched(tasks+1,kExecBatch-1);
            } else f.loop.learn_exec_batch_prefetched(tasks,kExecBatch);
        }
        require(cost::Sampler(worker.sampler).select(),"cleanup preserves the next draw");
        require(FusedExLoop::held_test_exec_spans_==4,
                "unsampleable batches retain one dispatch span");
        require(!worker.starts && !worker.selected && !worker.accepted,
                "cleanup contributes no starts or samples");
        finish(f);
    }
    static void shutdown() {
        F f(ThreadMode::Fused,1); init(f);
        Client a(-1); f.client(a,1);
        auto t = f.prepare(a,{Slice("BITPOS"),Slice("missing"),Slice("1")});
        enqueue(f,stamped(f,t)); f.drain();
        require(state(f).size == 1,"shutdown has held task");
        f.loop.self_->stop_flag().store(true);
        f.loop.long_yield_rotation(true);
        require(!state(f).size && a.rob().at(t.op_id).state.load() == OpState::Done &&
                result(a,t)==":-1\r\n","shutdown admits held task through ordinary path");
        finish(f);
    }
    // Advance the fixture clock without sleeping. A blocked move must give
    // dispatch back before even one slow unit.
    static void record_lpos(Shard& shard, Op& op) {
        require(shard.id() == op.shard, "held command executes on its original shard");
        seen.push_back(op.hash);
        clock_ns += slow_probe(op) ? 500000 : 1000;
        reply_ok(op.sink());
    }

    static void held_move(shard_seal::Stage arrival) {
        bool destination_pending = false;
        F f(ThreadMode::Fused, 1);
        init(f);
        auto& s = f.server;
        s.bind_owner_notify_pending(1, &destination_pending);
        f.loop.lb_controller_armed_ = true;
        const int32_t moving = f.sid(), staying = f.loop.self_->shards().back()->id();
        require(moving != staying, "moving and stationary shards share an owner");
        using shard_seal::Stage;
        auto request = [&] {
            std::string error;
            require(s.handoff_install(moving, 1, error) &&
                        s.handoff_word().stage() == Stage::Round && !s.lb_dispatch_paused(),
                    "C1p starts a round without a global dispatch fence");
        };
        auto answer = [&] {
            auto word = s.handoff_word();
            for (uint32_t tid = 0; tid < s.nthreads(); ++tid)
                if (tid != f.owner) s.handoff_answer(tid, word, now_ns());
            require(s.handoff_board().all_arrived(word, s.nthreads()), "all peers answered");
            if (word.stage() == Stage::Round)
                require(s.handoff_seal(word, 1, now_ns()), "the giver seals a full round");
        };

        auto slow = *command_lookup(Slice("LPOS")), get = *command_lookup(Slice("GET"));
        slow.handler = slow.handler_notify = get.handler = get.handler_notify = record_lpos;
        std::array<std::unique_ptr<Client>, 4> clients;
        for (unsigned i = 0; i < clients.size(); ++i) {
            clients[i] = std::make_unique<Client>(-1);
            f.client(*clients[i], i + 1);
        }
        // Two opposite cross-shard chains plus one confined to each shard.
        // S3 admits a same-key predecessor immediately. Use distinct stable
        // keys and protected reads to retain all four full ROBs.
        std::array<std::string,256> names;
        for (unsigned i = 0; i < 256; ++i) {
            auto& c = *clients[i / 64];
            names[i] = "probe" + std::to_string(i);
            auto t = task(f, c, slow, i, names[i].c_str());
            const bool move = i < 128 ? ((i / 64) != (i % 2)) : i < 192;
            c.rob().at(t.op_id).shard = move ? moving : staying;
            enqueue(f, t);
        }
        // Admit the backlog before the request, during the round, or after sealing.
        if (arrival != Stage::Idle) request();
        if (arrival == Stage::Seal) answer();
        require(f.drain() == 256 && state(f).size == 256 && seen.empty() &&
                    state(f).snapshot[r7::HeldNow] == 256 && !f.loop.owner_quiesced(),
                "arm the published LPOS and follower backlog");
        if (arrival == Stage::Idle) request();
        if (arrival != Stage::Seal) answer();
        const auto old = s.handoff_word();
        require(old.stage() == Stage::Seal && !s.lb_dispatch_paused() &&
                    f.loop.handoff_residue(moving) && f.loop.handoff_residue(staying),
                "both held chains prevent surrender while unrelated dispatch stays open");
        require(s.handoff_lift(old, shard_seal::Lift::Deadline, now_ns()) &&
                    !s.handoff_word().live() && s.lb_stage() == LbStage::Idle &&
                    s.worker_of_shard(moving) == f.owner && s.worker_of_shard(staying) == f.owner &&
                    state(f).size == 256 && seen.empty(),
                "a peer can lift the seal with the owners and entire queue intact");

        Client independent(-1);
        f.client(independent, 9);
        enqueue(f, task(f, independent, get, 999));
        f.drain();
        require(seen == std::vector<uint64_t>{999}, "unrelated GET passes the undrained backlog");
        for (unsigned i = 0; i < 256 && state(f).size; ++i)
            even(f), f.loop.held_owner_service([](void*) { return true; });
        require(seen.size() == 257 && !state(f).size, "every held task completes once");
        for (unsigned i = 0; i < 256; ++i)
            require(seen[i + 1] == i, "moving and stationary followers retain FIFO order");
        for (auto& c : clients) require(c->rob().drain([](Op&) {}) == 64, "retire full ordered ROB");
        require(f.loop.owner_quiesced() && !f.loop.handoff_residue(moving) &&
                    !f.loop.handoff_residue(staying), "empty owner can retry the move");
        request();
        answer();
        const auto fresh = s.handoff_word();
        s.handoff_answer(1, old, now_ns());
        require(fresh.epoch() != old.epoch() && !s.handoff_lift(old, shard_seal::Lift::Deadline, now_ns()) &&
                    !s.handoff_board().all_arrived(fresh, s.nthreads()),
                "a late peer cannot cancel or acknowledge the replacement seal");
        answer();
        require(s.handoff_surrender(fresh, now_ns()), "quiescent giver surrenders the shard");
        s.handoff_adopt(s.handoff_word());
        require(!s.handoff_word().live() && s.worker_of_shard(moving) == 1 &&
                    s.worker_of_shard(staying) == f.owner && destination_pending &&
                    !s.lb_dispatch_paused(), "only the selected shard moves");
        finish(f);
    }

    static void held_spare() {
        F f(ThreadMode::Fused, 1);
        init(f);
        // Binding the command table publishes live config after the fixture's
        // first refresh. Complete that control turn before testing idle time.
        f.loop.refresh_live_config();
        require(!f.server.drain_control_pending(f.loop.live_config_version_),
                "quiet spare-service turn has no pending control");
        Client a(-1), b(-1), shorts(-1);
        f.client(a, 1); f.client(b, 2); f.client(shorts, 3);
        auto slow = *command_lookup(Slice("LPOS")), get = *command_lookup(Slice("GET"));
        slow.handler = slow.handler_notify = get.handler = get.handler_notify = record_lpos;
        IoLoop io;
        io.self_ = f.loop.self_;
        io.srv_ = &f.server;
        const bool epoll = g_ring_epoll_mode; g_ring_epoll_mode = true;
        require(io.ring_.init(8), "the socket side has a mailbox"); g_ring_epoll_mode = epoll;
        auto ready = [](void* context) {
            auto& io = *static_cast<IoLoop*>(context);
            return io.self_->long_yield_inbound_ready(true) || io.ring_.long_yield_completion_ready();
        };
        for (unsigned pass = 0; pass < 16; ++pass) {
            enqueue(f, task(f, shorts, get, 1000 + pass));
            enqueue(f, task(f, a, slow, 2 * pass));
            enqueue(f, task(f, b, slow, 2 * pass + 1));
            f.drain();
            require(state(f).size == 2 && !seen.empty() && seen.back() == 1000 + pass,
                    "two real holds after a short");
            const auto start = clock_ns;
            // A unit is longer than the time after which a quiet owner looks at its sockets again: it runs
            // one, looks, and with nothing there runs the next.
            for (unsigned look = 0; look < 2; ++look) even(f), f.loop.held_owner_service(ready, &io);
            require(clock_ns - start == 1000000 && !state(f).size && seen.back() == 2 * pass + 1,
                    "quiet service keeps pace with two half-millisecond arrivals, one per look");
        }
        // While nothing waits, long work goes on for as long as the last passes took together, and stops at
        // the very next unit when something comes: input, a reply to send, short work.
        seen.clear();
        for (unsigned i = 0; i < 40; ++i) enqueue(f, independent(f, a, slow, i));
        f.drain();
        require(state(f).size == 40 && seen.empty(), "arm a long queue");
        const auto wide = [&] { f.loop.long_yield_quiet_.looks = 100000000; };
        io.receive_work_pending_ = true;
        wide(); even(f), f.loop.held_owner_service(ready, &io);
        require(seen.size() == 1, "buffered input stops a quiet turn");
        io.receive_work_pending_ = false;
        io.pending_serve_.push_back(&shorts);
        wide(); even(f), f.loop.held_owner_service(ready, &io);
        require(seen.size() == 2, "a reply to send stops a quiet turn");
        io.pending_serve_.clear();
        slow.handler = slow.handler_notify = record19;
        wide(); even(f), f.loop.held_owner_service([](void*) { return seen.size() >= 12; });
        require(seen.size() == 12 && state(f).size == 28,
                "new short work stops a quiet turn at the very next unit");
        enqueue(f, task(f, shorts, get, 999));
        f.drain();
        require(seen.back() == 999 && state(f).size == 28, "new GET runs before any more held work");
        finish(f);
    }

    static void reorderfix121() {
        for (auto arrival : {shard_seal::Stage::Idle, shard_seal::Stage::Round, shard_seal::Stage::Seal})
            held_move(arrival);
        held_spare();
        std::puts("PASS held moves, peer timeout, ordered retry and interruptible spare service");
    }
#ifdef TOMO_HELD_INFO_TEST
#include "held_info_checks.inc"
#endif
};
}
#include "reorder_wb_checks.inc"
int main(int argc,char** argv) {
    using T=tomo::CoreConcurrencyTest;
    T::require(tomo::command_registry_init(false),"registry");
#ifdef TOMO_HELD_INFO_TEST
    const bool no_hold = argc == 2 && std::strcmp(argv[1], "--held-info-no-hold") == 0;
    if (no_hold) tomo::FusedExLoop::held_test_control_ = 1;
    T::held_info_checks();
    if (no_hold) T::require(false, "held INFO negative control survived");
#endif
    if (argc == 2 && std::strcmp(argv[1], "--reorderfix121") == 0) {
        T::reorderfix121();
        return 0;
    }
    const unsigned control=argc==2 ? std::strtoul(argv[1],nullptr,10) : 0;
    tomo::FusedExLoop::held_test_control_=control;
#if defined(TOMO_HELD_REMOVE_CONNECTION_BARRIER) || defined(TOMO_HELD_REMOVE_ALL_BARRIER)
    T::barrier_policy();
    return 0;
#endif
    if(control==37) { T::ownerless_runtime(); return 0; }
    if(control==30) { T::deferred_admission(); return 0; }
    if(control==31) { T::progress_order(); return 0; }
    if(control==34) { T::deferred_order(); T::deferred_order(true); T::progress_order(); T::admission_cost(); T::unsampled_batches(); return 0; }
    if(control==32) { T::admission_cost(); return 0; }
    if(control==33 || control==36) { T::unsampled_batches(); return 0; }
    if(control==23 || control==24) T::require(false,"controls 23/24 require compiled removal");
    else if(control==18 || control==19) T::revision19();
    else if(control==17) { tomo::held_wb_remove = true; tomo::held_wb_checks(); }
    else if(control==16) T::revision8();
    else if(control==14) T::capacity();
    else if(control==15) T::wrapped_growth();
    else if(control==13) T::learning_boot();
    else if(control==10) T::sides();
    else if(control==20) T::announced(true);
    else if(control==21) T::barrier_progress();
    else if(control>=9) T::revision9(control);
    else if(control>=6) T::revision8();
    else if(control==2) T::forced();
    else if(control==3) T::special();
    else T::holds();
    if(control) { std::fprintf(stderr,"FAIL control did not falsify assertion\n"); return 2; }
    T::reorderfix121();
    T::ownerless_runtime();
    T::deferred_admission(); T::deferred_order(); T::deferred_order(true); T::progress_order(); T::admission_cost(); T::unsampled_batches();
    tomo::held_wb_checks();
    T::barrier_empty(); T::barrier_progress(); T::barrier_policy(); T::barrier_write(); T::barrier_participants(); T::whole_unit();
    T::announced(true); T::announced(false); T::sides(); T::revision19(); T::learning_boot(); T::revision10(); T::revision9(); T::revision8(); T::budgets(); T::forced(); T::selective(); T::special(); T::capacity(); T::capacity(true); T::full_follower(); T::wrapped_growth(); T::results(); T::yields(); T::prepare(); T::watched_writer(); T::shutdown();
    std::printf("PASS held inbox: order, followers, barrier, cap, yield, budget, prepare, lifecycle; entry=%zu owner=%zu\n",
        sizeof(tomo::r7::HeldEntry),sizeof(tomo::r7::HeldOwner));
    return 0;
}
