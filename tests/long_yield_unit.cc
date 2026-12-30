#define TOMO_LONG_YIELD_TEST_BUDGETS
// Production fused inbox/ROB/handler continuations, without sockets or worker threads.
#include "src/core/ex_loop.h"
#include "src/core/scan_spread.h"
#include <sched.h>
#include <memory>
#include <vector>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <map>
#include <set>

namespace tomo {
struct CoreConcurrencyTest {
    static void require(bool value, const char* message) {
        if (!value) { std::fprintf(stderr, "FAIL longyield: %s\n", message); std::exit(1); }
    }
    static Slice slice(const std::string& value) { return {value.data(), uint32_t(value.size())}; }
    struct Request {
        Client client{-1};
        std::vector<std::string> args;
        Task task{};
        Op& op() { return client.rob().at(task.op_id); }
        std::string reply() { return {op().reply.data(), op().reply.size()}; }
    };
    template<class Loop = FusedExLoop>
    struct Fixture {
        Server server;
        Loop loop;
        int shard = 0;
        uint32_t owner = 0;
        uint64_t serial = 0;
        Fixture(bool reorder, bool local, ThreadMode mode = ThreadMode::Fused, int selected_shard = 0) {
            shard = selected_shard;
            cpu_set_t cpus; CPU_ZERO(&cpus);
            require(sched_getaffinity(0, sizeof(cpus), &cpus) == 0, "affinity");
            std::string domain; unsigned count = 0;
            for (int cpu = 0; cpu < CPU_SETSIZE && count < 8; ++cpu) {
                if (!CPU_ISSET(cpu, &cpus)) continue;
                if (count++) domain += '+';
                domain += std::to_string(cpu);
            }
            require(count == 8, "eight allowed CPUs");
            require(server.topo_.declare(domain.c_str()), "topology");
            require(server.placement_.build_fused(server.topo_, nullptr), "placement");
            require(server.placement_.total_threads() == 8, "roles");
            Config cfg; cfg.databases = 1; cfg.shards = 16;
            cfg.enable_debug_command = DebugCommandMode::Yes;
            cfg.thread_mode = mode; cfg.reorder = reorder; cfg.read_local = local;
#if TOMO_STRICT_BUILD
            cfg.strict_order = 1;
#endif
            cfg.key_lb = cfg.client_lb = 0;
            cfg.slowlog_log_slower_than = -1; cfg.save.clear();
            cfg.net_io = NetIoEngine::Epoll;
            require(server.init(cfg), "in-memory server");
            command_bind_server(&server);
            owner = server.worker_of_shard(shard);
            loop.srv_ = &server; loop.self_ = &server.thread(owner);
            require(loop.ring_.init(1024), "serverless eventfd ring");
            loop.cached_now_ms_ = 1000;
            require(loop.self_->init_task_inbox_local_fused(), "inbox");
            if constexpr (std::is_same_v<Loop, FusedExLoop>)
                loop.bind_fused_completion(nullptr, [](void*, Client*) {});
            if constexpr (std::is_same_v<Loop, FusedExLoop>) if (local) {
                loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
                require(loop.read_local_impl().deferred.init(&server, loop.self_), "QSBR queue");
                for (Shard* sh : loop.self_->shards())
                    sh->store().configure_read_local(true, *loop.read_local_impl().deferred.sink());
            }
            loop.long_yield_limit_ = 262144;
            loop.long_yield_scan_limit_ = 128;
            loop.refresh_live_config();
        }
        ~Fixture() {
            loop.long_yield_rotation(true);
            if constexpr (std::is_same_v<Loop, FusedExLoop>) if (loop.read_local_enabled()) {
                loop.read_local_impl().deferred.drain_shutdown();
                for (Shard* sh : loop.self_->shards()) sh->store().configure_read_local(false, {});
            }
            command_bind_server(nullptr);
        }
        void reclaim() {
            if constexpr (std::is_same_v<Loop, FusedExLoop>)
                if (loop.read_local_enabled()) {
                    loop.read_local_impl().deferred.drain_shutdown();
                    require(loop.read_local_impl().deferred.empty(), "prior QSBR debt drained");
                }
        }
        std::string key() {
            for (unsigned i = 0; i < 100000; ++i) {
                std::string key = "longyield-" + std::to_string(serial++);
                if (server.router().shard_of(FlatStore::hash_key(slice(key))) == shard) return key;
            }
            require(false, "owner key"); return {};
        }
        std::unique_ptr<Request> request(std::vector<std::string> args) {
            auto r = std::make_unique<Request>(); r->args = std::move(args);
            r->client.set_id(++serial); r->client.set_ifid_thread(server.thread_mode() == ThreadMode::Fused ? owner : 0);
            r->client.set_wb_slot(0);
            Op* op = r->client.rob().template acquire<false>(); require(op, "ROB");
            for (auto& arg : r->args) require(op->push_arg(slice(arg)), "argv");
            op->spec = command_lookup(op->arg(0)); require(op->spec, "command");
            op->hash = op->argc() > 1 ? FlatStore::hash_key(op->arg(1)) : 0;
            op->shard = shard;
            if (op->cmd_name().eq_icase("scan")) {
                // Fresh fused walks now spread at boot. Pick a real connection ID
                // whose assigned start belongs to this single-owner fixture.
                if (server.thread_mode() == ThreadMode::Fused && op->arg(1) == Slice("0"))
                    r->client.set_id(serial * server.nshards() + shard + 1);
                require(command_prepare_scan_route(server, *op, owner, r->client.id()), "SCAN route");
                require(op->shard == shard, "SCAN fixture owner");
            }
            op->state.store(OpState::Issued);
            r->task = {&r->client, r->client.rob().dispatch_id(), shard, nullptr};
            r->client.rob().publish(); return r;
        }
        void enqueue(const Task& task) {
            require(loop.self_->post_task(server.thread_mode() == ThreadMode::Fused ? owner : 0, task, loop.ring_, loop.self_->sig()), "post");
        }
        uint32_t drain() {
            if constexpr (std::is_same_v<Loop, FusedExLoop>) {
                if (server.cfg().reorder) {
                    // A visit may end behind a held read that the next task waited for (S4).
                    uint32_t n = 0;
                    do n += loop.template r7_drain_tasks<>(true);
                    while (loop.self_->task_in_->depth(owner));
                    // These legacy witnesses begin at handler admission. Held-inbox
                    // scheduling and service are covered by reorder_held_unit.cc.
                    loop.held_admit_all(r7::BarrierAdmissions);
                    return n;
                }
            }
            return loop.template drain_tasks<>(true);
        }
        void run(Request& r) { enqueue(r.task); drain(); }
        std::string sync(std::vector<std::string> args) {
            auto r = request(std::move(args)); run(*r);
            require(r->op().state.load() == OpState::Done, "synchronous completion");
            return r->reply();
        }
        void limit(unsigned n) {
            loop.long_yield_limit_ = n;
        }
        void finish(Request& r, unsigned rotations) {
            for (unsigned i = 0; i < rotations; ++i) {
                loop.long_yield_begin_rotation();
                loop.long_yield_rotation();
            }
            require(r.op().state.load() == OpState::Done, "bounded progress every rotation");
            require(server.shard(shard).store().outstanding_borrows() == 0, "pin released");
            require(server.long_yield_stats(owner).pins.load() == 0, "pin gauge released");
        }
    };
    static void arming_dispatch(auto& f) {
        f.limit(8);
        scan_limit(f, 1);
        f.loop.refresh_live_config();
        long_yield_diagnostics.yielding_entries = 0;
        const auto key = f.key();
        std::vector<std::unique_ptr<Request>> work;
        for (unsigned i = 0; i < 129; ++i) {
            work.push_back(f.request(i & 1 ? std::vector<std::string>{"GET", key}
                                          : std::vector<std::string>{"SET", key, "value"}));
            f.enqueue(work.back()->task);
        }
        auto* budget = &f.server.fused_drain_budget(f.owner);
        size_t done = 0;
        for (size_t pass = 0; done < work.size(); ++pass) {
            require(pass <= work.size(), "bounded ordinary drain progress");
            const auto hits = budget->hits.load();
            done += f.drain();  // No new producer post or notification.
            require(done <= work.size(), "ordinary drain accounts for each task once");
            if (done < work.size())
                require(!done && budget->hits.load() == hits + 1, "only setup can defer this fast FIFO");
            for (size_t i = 0; i < work.size(); ++i)
                require((work[i]->op().state.load() == OpState::Done) == (i < done),
                        "ordinary drain completes exactly the reported FIFO prefix");
        }
        require(long_yield_diagnostics.yielding_entries == 0,
                "armed GET/SET batch never enters yielding executor");
        require(!f.loop.slowlog_armed_, "arming preserves ordinary untimed batch selection");
        f.sync({"SET", key, std::string(128, char(255))});
        auto bit = f.request({"BITCOUNT", key}); f.run(*bit);
        require(bit->op().state.load() != OpState::Done, "eligible BITCOUNT still yields");
        f.finish(*bit, 15);
        // Fill enough entries for the first SCAN sub-step to suspend.
        for (unsigned i = 0; i < 32; ++i) f.sync({"SET", f.key(), "v"});
        auto scan = f.request({"SCAN", std::to_string(uint64_t(f.shard) << 56), "COUNT", "1000"});
        f.run(*scan);
        require((scan->op().state.load() != OpState::Done) == true, "SCAN slices in fused mode");
        require(long_yield_diagnostics.yielding_entries == 2,
                "only eligible commands enter yielding executor");
        // A call ends at COUNT keys or at the end of its shard's table: with fewer keys than
        // COUNT that is one home a rotation through the whole table.
        f.finish(*scan, f.server.shard(f.shard).store().rehash_progress().current_capacity);
        std::puts("PASS longyield armed ordinary dispatch and mode-specific drain bound");
    }
    // Diagnostic reproduction: production service entry, multiple pending commands,
    // zero floor to keep work suspended over several empty-inbox rotations.
    static void rotation_diagnostics(auto& f, bool scan = false) {
        long_yield_diagnostics = {};
        f.limit(8);
        const auto key = f.key();
        f.sync({"SET", key, std::string(256, char(255))});
        if (scan) {
            for (unsigned i = 0; i < 128; ++i) f.sync({"SET", f.key(), "value"});
            scan_limit(f, 1);
            f.loop.refresh_live_config();
        }
        auto request = [&] {
            return f.request(scan ? std::vector<std::string>{"SCAN", "0", "COUNT", "32"}
                                  : std::vector<std::string>{"BITCOUNT", key});
        };
        auto slices = [&] {
            return scan ? f.server.long_yield_scan_stats(f.owner).slices.load()
                        : f.server.long_yield_service_stats(f.owner).slices.load();
        };
        std::vector<std::unique_ptr<Request>> reads;
        for (unsigned i = 0; i < 4; ++i) {
            reads.push_back(request());
            f.enqueue(reads.back()->task);
        }
        f.drain();
        require(f.loop.long_yield_pending_ && f.loop.long_yield_pending_->size() == 4,
                "all commands admitted beside older continuations");
        require(f.loop.long_yield_park_pending() && long_yield_diagnostics.park_pending == 1,
                "pending list vetoes park and records attempt");
        // Model an arrival just after the ordinary owner drain. Once the guarantee is used up,
        // rule C yields after the in-progress slice to this real lane entry. Rule C guarantees S,
        // the time since paused work was last served, whatever the quantum is: a tick longer than
        // any S lets the first slice use the guarantee up, which is the boundary of this probe.
        // Without a measured slice every turn is served, and each turn begins with an even account.
        const auto spent = [&] {
            slices::tick = UINT64_MAX / 4;
            slices::threshold = slices::piece = 0;
            f.loop.long_yield_account_ = {};
        };
        auto short_read = f.request({"GET", key}); f.enqueue(short_read->task);
        const auto arrival_slices = slices();
        spent();
        f.loop.long_yield_owner_service();
        require(slices() == arrival_slices + 1 && long_yield_diagnostics.gave_way == 1,
                "queued short task interrupts runtime floor and moves counter");
        f.drain();
        require(short_read->op().state.load() == OpState::Done, "short arrival served");
        // Four of one size: the one that came first has the turns until it is complete, then the next.
        std::deque<unsigned> order{0,1,2,3};
        unsigned rotations = 0;
        uint64_t last[4]{}, max_gap = 0;
        bool resumed[4]{true,false,false,false};
        // A scan of one home a slice goes on until it has examined COUNT keys: at most the
        // homes of its table, for each of the four.
        const unsigned most = scan ? 4*f.server.shard(f.shard).store().rehash_progress().current_capacity : 128;
        for (; f.loop.long_yield_pending_ && rotations < most; ++rotations) {
            require(!order.empty() && order.size()==f.loop.long_yield_pending_->size(),
                    "exact remaining continuations");
            const unsigned i = order.front();
            const auto& head = f.loop.long_yield_pending_->front().task;
            require(head.client==&reads[i]->client && head.op_id==reads[i]->task.op_id,
                    "next captured identity resumes in order");
            f.loop.long_yield_begin_rotation();
            const auto before = slices();
            // Keep readiness asserted. With no competition Rule C may use
            // spare time even with a zero guaranteed budget.
            spent();
            f.loop.long_yield_owner_service([](void*) { return true; });
            require(slices() == before + 1, "one slice per zero-budget turn");
            if (resumed[i]) max_gap = std::max(max_gap, rotations+1-last[i]);
            last[i] = rotations+1;
            resumed[i] = true;
            if (reads[i]->op().state.load()==OpState::Done) order.pop_front();
            require(long_yield_diagnostics.gap_max_rotations == max_gap,
                    "exact per-request rotation gap");
        }
        require(long_yield_diagnostics.rotations == rotations &&
                long_yield_diagnostics.serviced == rotations && !long_yield_diagnostics.missed &&
                !long_yield_diagnostics.frozen && !long_yield_diagnostics.refused,
                "production service diagnostic classification");
        require(!f.loop.long_yield_pending_ && order.empty() && max_gap == 1,
                "all four commands resume and complete in order");
        const auto report = f.sync({"DEBUG", "LONG-YIELD-DIAGNOSTICS"});
        require(report.find("rotations_pending:" + std::to_string(rotations) + "\r\n") != std::string::npos &&
                report.find("service_ran:" + std::to_string(rotations + 1) + "\r\n") != std::string::npos,
                "DEBUG reads owner-private evidence");
        // Instrumentation negative control: omit service for one rotation.
        auto omitted = request(); f.run(*omitted);
        f.loop.long_yield_begin_rotation();
        f.loop.long_yield_begin_rotation();
        require(long_yield_diagnostics.missed == 1, "omitted service is detected");
        f.loop.long_yield_rotation(true);
        std::puts("PASS revision 7 diagnostic reproduction: no skipped service in driver");
    }
    // Revision 4 runtime wiring, alongside the unchanged revision 1--3 cases.
    static void budget_runtime(auto& f, unsigned selected_rule = kLongYieldRule) {
        const auto key = f.key();
        f.limit(8);
        require(f.sync({"SET", key, std::string(64, char(255))}) == "+OK\r\n", "budget value");
        std::vector<std::unique_ptr<Request>> reads;
        for (unsigned i = 0; i < 16; ++i) {
            reads.push_back(f.request({"BITCOUNT", key}));
            f.enqueue(reads.back()->task);
        }
        f.drain();
        unsigned completed = 0;
        auto inspect = [&] {
            unsigned done = 0;
            for (auto& read : reads) {
                if (read->op().state.load() != OpState::Done) break;
                ++done;
            }
            for (unsigned i = done; i < reads.size(); ++i)
                require(reads[i]->op().state.load() != OpState::Done, "runtime oldest finishes first");
            completed = done;
            return false;
        };
        const auto before = f.server.long_yield_service_stats(f.owner).slices.load();
        require(kLongYieldRule == 2, "built-in service policy");
        f.loop.long_yield_account_.owed = 1000000000;  // a turn of a second
        f.loop.long_yield_owner_service();
        require(f.server.long_yield_service_stats(f.owner).rule_slices[selected_rule].load() == 16 * 7,
                "selected rule actual BITCOUNT slices counted");
        inspect();
        require(completed == 16, "runtime idle backlog drains in one rotation");
        require(f.server.long_yield_service_stats(f.owner).slices.load() == before + 16 * 7,
                "runtime empty-inbox slice evidence");
        for (auto& read : reads) require(read->reply() == ":512\r\n", "budget BITCOUNT result");
        require(f.server.shard(f.shard).store().outstanding_borrows() == 0, "budget borrows released");
    }
    struct ScanReply { uint64_t cursor; std::vector<std::string> keys; };
    static ScanReply scan_reply(const std::string& reply) {
        size_t pos = 0;
        auto number = [&](char prefix) {
            require(pos < reply.size() && reply[pos++] == prefix, "SCAN RESP prefix");
            const auto end = reply.find("\r\n", pos);
            require(end != std::string::npos, "SCAN RESP number");
            uint64_t n = std::stoull(reply.substr(pos, end-pos)); pos = end+2; return n;
        };
        auto bulk = [&]() {
            const auto n = number('$');
            require(pos+n+2 <= reply.size(), "SCAN RESP bulk");
            auto value = reply.substr(pos,n); pos += n+2; return value;
        };
        require(number('*') == 2, "SCAN pair");
        ScanReply result{std::stoull(bulk()), {}};
        const auto count = number('*');
        for (uint64_t i=0; i<count; ++i) result.keys.push_back(bulk());
        require(pos == reply.size(), "SCAN RESP complete"); return result;
    }
    static void scan_limit(auto& f, unsigned n) {
        f.loop.long_yield_scan_limit_ = n;
    }
    static auto scan_args(uint64_t cursor, unsigned count, const std::vector<std::string>& options) {
        std::vector<std::string> args{"SCAN",std::to_string(cursor),"COUNT",std::to_string(count)};
        args.insert(args.end(), options.begin(), options.end()); return args;
    }
    static void scans(auto& f) {
        f.limit(0); scan_limit(f,0);
        std::vector<std::string> stable;
        for (unsigned i=0; i<80; ++i) {
            stable.push_back(f.key());
            require(f.sync({"SET",stable.back(),"v"}) == "+OK\r\n", "SCAN seed");
        }
        const auto hash = f.key();
        require(f.sync({"HSET",hash,"f","v"}) == ":1\r\n", "SCAN hash seed");
        // SCAN alone must never arm the byte slicer (or give it a zero quantum).
        scan_limit(f,1);
        require(f.sync({"SET",stable.front(),std::string(64,char(255))})=="+OK\r\n","SCAN-only BITCOUNT seed");
        require(f.sync({"BITCOUNT",stable.front()})==":512\r\n","SCAN primitive independent of BITCOUNT");
        f.limit(8);
        auto bits=f.request({"BITCOUNT",stable.front()}); f.run(*bits); f.finish(*bits,7);
        require(bits->reply()==":512\r\n","both slice primitives independent");
        f.limit(0);
        const uint64_t initial = ScanCursor{unsigned(f.shard),unsigned(f.shard),0,true}.encode();
        // COUNT is a number of keys. A call that works in slices walks until it has examined
        // them or its shard ends, however many homes that takes; a call that is one step (the
        // direct handler: EXEC, the strict engine) stops after ten homes per key asked for. The
        // slices only cut the walk: every quantum must give the bytes of the same walk.
        std::map<std::pair<unsigned,size_t>,std::string> sliced;
        for (unsigned count : {7u,31u,10000u}) for (unsigned quantum : {1u,3u,8u}) {
            size_t option = 0;
            for (const auto& options : {std::vector<std::string>{},
                    std::vector<std::string>{"MATCH","longyield-*1*"},
                    std::vector<std::string>{"TYPE","string"},
                    std::vector<std::string>{"MATCH","longyield-*","TYPE","hash"}}) {
                scan_limit(f,0);
                auto direct = f.sync(scan_args(initial,count,options));
                unsigned steps = 0;
                ScanYieldState probe;
                probe.cursor=initial; probe.remaining=count; probe.limit=quantum;
                probe.key_limit=f.server.shard(f.shard).store().size();
                probe.match="*";
                Op probe_op;
                do { ++steps; } while (!long_yield_scan_step(f.server.shard(f.shard),probe_op,probe));
                require(probe.examined >= count || !probe.cursor ||
                        ScanCursor::decode(probe.cursor).shard != unsigned(f.shard),
                        "SCAN ends at COUNT keys or at the end of its shard");
                require(probe.keys.size() == probe.examined, "SCAN examines the keys it lists without MATCH");
                scan_limit(f,quantum);
                auto& stats = f.server.long_yield_scan_stats(f.owner);
                const auto slices=stats.slices.load(), resumes=stats.resumptions.load(), commands=stats.commands.load();
                auto read = f.request(scan_args(initial,count,options)); f.run(*read);
                if (count > quantum) {
                    f.finish(*read,steps-1);
                    require(stats.slices.load()-slices == steps, "SCAN exact substeps");
                    require(stats.resumptions.load()-resumes == steps-1, "SCAN exact resumptions");
                    require(stats.commands.load()-commands == (steps>1), "SCAN yielded counter");
                    const auto first = sliced.try_emplace({count,option},read->reply()).first;
                    require(read->reply() == first->second, "SCAN bytes do not depend on the quantum");
                    require(scan_reply(read->reply()).cursor == probe.cursor, "SCAN cursor of the probed walk");
                    // Where the walk needs no more homes than one step may take, both give the same.
                    if (probe.progress[0] <= uint64_t(count)*10)
                        require(read->reply() == direct, "SCAN exact unsliced RESP bytes");
                } else {
                    require(read->op().state.load() == OpState::Done, "SCAN below quantum synchronous");
                    require(read->reply() == direct, "SCAN exact unsliced RESP bytes");
                }
                // One step never walks more than ten homes per key: its cursor is not past the
                // sliced walk's, and it lists nothing that the sliced walk does not.
                auto one = scan_reply(direct), whole = scan_reply(sliced.count({count,option}) ? sliced[{count,option}] : direct);
                require(one.keys.size() <= whole.keys.size() &&
                        std::equal(one.keys.begin(),one.keys.end(),whole.keys.begin()),
                        "SCAN one step is a prefix of the sliced walk");
                ++option;
            }
        }
        // A later command on the SAME connection executes between steps, while
        // ROB retirement keeps the complete SCAN reply ahead of its reply.
        scan_limit(f,1);
        auto read = f.request(scan_args(initial,10000,{}));
        std::vector<std::string> shortargs{"GET",stable.front()};
        Op* shortop = read->client.rob().template acquire<false>(); require(shortop,"SCAN short ROB");
        for (auto& arg : shortargs) require(shortop->push_arg(slice(arg)),"SCAN short argv");
        shortop->spec = command_lookup(shortop->arg(0)); shortop->hash=FlatStore::hash_key(shortop->arg(1));
        shortop->shard=f.shard; shortop->state.store(OpState::Issued);
        Task shorttask{&read->client,read->client.rob().dispatch_id(),f.shard,nullptr}; read->client.rob().publish();
        f.enqueue(read->task); f.enqueue(shorttask); f.drain();
        require(read->op().state.load()!=OpState::Done && shortop->state.load()==OpState::Done,
                "SCAN short task between substeps");
        unsigned retired=0; read->client.rob().drain([&](Op&) { ++retired; });
        require(!retired,"SCAN ROB holds younger reply");
        // Each substep runs while other keys are inserted/deleted. Grow the
        // table deterministically through its normal admission threshold.
        std::set<std::string> seen;
        std::vector<std::string> transient;
        const auto capacity = f.server.shard(f.shard).store().rehash_progress().current_capacity;
        const auto bounded = f.server.long_yield_scan_stats(f.owner).bounded.load();
        bool grew=false;
        for (unsigned turn=0; read->op().state.load()!=OpState::Done && turn<4096; ++turn) {
            if (turn==0) for (unsigned j=0;j<capacity;++j) {
                transient.push_back(f.key()); f.sync({"SET",transient.back(),"new"});
            }
            if (turn>0 && turn<33 && !transient.empty()) {
                f.sync({"DEL",transient.back()}); transient.pop_back();
            }
            grew |= f.server.shard(f.shard).store().rehash_progress().current_capacity > capacity;
            f.loop.long_yield_begin_rotation();
            f.loop.long_yield_rotation();
        }
        require(read->op().state.load()==OpState::Done,"SCAN bounded progress under churn");
        require(grew,"SCAN forced growth rehash ran");
        require(f.server.long_yield_scan_stats(f.owner).bounded.load()>bounded,"SCAN accumulated output bound fired");
        auto result=scan_reply(read->reply()); seen.insert(result.keys.begin(),result.keys.end());
        // A population-bound stop under churn returns a valid sub-step cursor.
        // Continue the client-visible full scan until this shard is exhausted.
        for (unsigned calls=0; result.cursor && result.cursor>>56==unsigned(f.shard) && calls<4096; ++calls) {
            auto more=f.request(scan_args(result.cursor,10000,{})); f.run(*more); f.finish(*more,4096);
            result=scan_reply(more->reply()); seen.insert(result.keys.begin(),result.keys.end());
        }
        for (const auto& key: stable) require(seen.count(key),"SCAN stable key survives rehash");
        require(result.cursor==0 || ScanCursor::decode(result.cursor).shard==
                (unsigned(f.shard)+1)%f.server.nshards(),"SCAN ends at rotated boundary");
        read->client.rob().drain([&](Op&) { ++retired; });
        require(retired==2,"SCAN ordered replies retire together");
        // Finish versus abandonment follows the existing BITCOUNT lifecycle:
        // disconnect retains ROB; FLUSH resumes from cursor; handoff/FLIP drain.
        for (unsigned path=0;path<6;++path) {
            scan_limit(f,1);
            for (unsigned i=0;i<12;++i) f.sync({"SET",f.key(),"v"});
            auto pending=f.request(scan_args(initial,10000,{})); f.run(*pending);
            require(pending->op().state.load()!=OpState::Done,"SCAN lifecycle suspended");
            if (path==0) { pending->client.mark_closing(); require(!pending->client.safe_to_release(),"SCAN disconnect waits"); }
            if (path==1) { f.server.shard(f.shard).store().clear(); scan_limit(f,0); }
            if (path==2 || path==4) { f.reclaim(); require(!f.loop.owner_quiesced(),"SCAN handoff waits"); }
            if (path==5) {
                const auto slices=f.server.long_yield_scan_stats(f.owner).slices.load();
                f.loop.snapshot_owner_state_=std::remove_reference_t<decltype(f.loop)>::SnapshotOwnerState::Frozen;
                f.loop.long_yield_begin_rotation(); f.loop.long_yield_rotation();
                require(f.server.long_yield_scan_stats(f.owner).slices.load()==slices,"SCAN waits through snapshot freeze");
                f.loop.snapshot_owner_state_=std::remove_reference_t<decltype(f.loop)>::SnapshotOwnerState::None;
                auto& store=f.server.shard(f.shard).store();
                bool ready=false;
                for (unsigned attempt=0;attempt<1024 && !ready;++attempt)
                    ready=store.snapshot_prepare(99,1000)==FlatStore::SnapshotWriteResult::Ready;
                require(ready,"SCAN snapshot prepare bounded");
                require(store.snapshot_mark(f.shard,1000),"SCAN snapshot cut"); store.snapshot_cancel();
            }
            if (path==3) f.loop.long_yield_rotation(true);
            else f.finish(*pending,4096);
            require(pending->op().state.load()==OpState::Done,"SCAN lifecycle completed");
            require(!f.loop.long_yield_pending_ || f.loop.long_yield_pending_->empty(),"SCAN buffer and continuation released");
            if (path==2 || path==4) { f.reclaim(); require(f.loop.owner_quiesced(),"SCAN handoff drained"); }
            if (path==0) { pending->client.rob().drain([](Op&){}); require(pending->client.safe_to_release(),"SCAN disconnect released"); }
        }
        const auto info=f.sync({"INFO","stats"});
        require(info.find("long_yield_scan_commands:"+std::to_string(f.server.long_yield_scan_stats(f.owner).commands.load())+"\r\n")!=std::string::npos,"SCAN INFO counters");
        scan_limit(f,0);
        const auto before=f.server.long_yield_scan_stats(f.owner).slices.load();
        f.sync(scan_args(initial,10000,{}));
        require(f.server.long_yield_scan_stats(f.owner).slices.load()==before,"SCAN off unchanged counters");
        std::printf("PASS scan slicing shard=%d mode=%u\n",f.shard,unsigned(f.server.thread_mode()));
    }
    static uint64_t oracle(const std::string& value, int64_t start, int64_t end, bool bits) {
        const int64_t total = value.size() * (bits ? 8 : 1);
        if (start < 0 && end < 0 && start > end) return 0;
        if (start < 0) start += total;
        if (end < 0) end += total;
        start = std::max<int64_t>(start, 0);
        end = std::min<int64_t>(std::max<int64_t>(end, 0), total - 1);
        if (!bits) { start *= 8; end = end * 8 + 7; }
        uint64_t count = 0;
        for (int64_t bit = start; bit <= end; ++bit)
            count += (uint8_t(value[bit / 8]) >> (7 - bit % 8)) & 1;
        return count;
    }
    // Exercise the release-sized budget before ranges() sets smaller limits.
    // An exact-size command completes inside dispatch with the hook armed.
    static void bitcount_boundary(auto& f) {
        constexpr unsigned limit = 256 * 1024;
        const auto key = f.key();
        auto& stats = f.server.long_yield_stats(f.owner);
        for (unsigned extra : {0u, 1u}) {
            std::string value(limit, char(0xa5));
            if (extra) value.push_back(char(0x7f));
            require(f.sync({"SET", key, value}) == "+OK\r\n", "boundary seed");
            const auto entries = long_yield_diagnostics.yielding_entries;
            const auto slices = stats.slices.load(), resumes = stats.resumptions.load();
            auto read = f.request({"BITCOUNT", key});
            f.run(*read);
            require(long_yield_diagnostics.yielding_entries == entries + 1,
                    "boundary enters yielding executor once");
            require((read->op().state.load() == OpState::Done) == (extra == 0) &&
                    stats.slices.load() == slices + extra && stats.pins.load() == extra,
                    "only the over-limit value suspends and pins");
            f.finish(*read, extra);
            require(stats.resumptions.load() == resumes + extra &&
                    stats.slices.load() == slices + 2 * extra, "exact continuation work");
            require(read->reply() == ":" + std::to_string(4 * limit + 7 * extra) + "\r\n",
                    "full words and final byte counted once");
        }
    }
    static void ranges(auto& f) {
        const auto key = f.key();
        std::string value(73, '\0');
        for (unsigned i = 0; i < value.size(); ++i) value[i] = char(i * 53 + 17);
        require(f.sync({"SET", key, value}) == "+OK\r\n", "SET seed");
        struct Range { int start, end; bool bits; unsigned slices; };
        for (const auto range : {Range{0,72,false,11}, Range{3,67,false,10},
                                Range{3,543,true,10}, Range{9,13,true,1},
                                Range{-539,-19,true,10}, Range{-5,-1,false,1},
                                Range{-1,-3,false,0}, Range{100,102,false,0}}) {
            std::vector<std::string> args{"BITCOUNT", key, std::to_string(range.start),
                                          std::to_string(range.end), range.bits ? "BIT" : "BYTE"};
            f.limit(0); const auto unsliced = f.sync(args);
            require(unsliced == ":" + std::to_string(oracle(value,range.start,range.end,range.bits)) + "\r\n", "independent count oracle");
            f.limit(7);
            auto& stats = f.server.long_yield_stats(f.owner);
            const auto commands = stats.commands.load(), slices = stats.slices.load();
            const auto resumptions = stats.resumptions.load();
            auto read = f.request(args); f.run(*read);
            if (range.slices > 1) require(read->op().state.load() != OpState::Done, "first slice suspends");
            f.finish(*read, range.slices ? range.slices - 1 : 0);
            require(read->reply() == unsliced, "sliced equals unsliced");
            require(stats.slices.load() - slices == range.slices, "exact slice count");
            require(stats.resumptions.load() - resumptions == (range.slices ? range.slices - 1 : 0), "exact resumptions");
            require(stats.commands.load() - commands == (range.slices > 1), "yielded commands only");
        }
        f.limit(0); const auto unsliced = f.sync({"BITCOUNT",key});
        f.limit(7); auto read = f.request({"BITCOUNT",key}); f.run(*read); f.finish(*read,10);
        require(read->reply() == unsliced, "unranged count");
        require(f.sync({"BITCOUNT",key,"bad","2"}).find("-ERR") == 0, "invalid range");
        require(f.sync({"BITCOUNT",key,"0","7","other"}).find("-ERR") == 0, "invalid unit");
        require(f.sync({"BITCOUNT",f.key()}) == ":0\r\n", "missing key");
        const auto integer = f.key(); require(f.sync({"SET",integer,"12345"}) == "+OK\r\n", "integer seed");
        f.limit(1); auto intread = f.request({"BITCOUNT",integer}); f.run(*intread); f.finish(*intread,4);
        require(intread->reply() == ":" + std::to_string(oracle("12345",0,4,false)) + "\r\n", "integer copy lifetime");
    }
    static void ordering(auto& f) {
        f.limit(64); const auto key = f.key(), other = f.key();
        const std::string original(512, char(255));
        require(f.sync({"SET",key,original}) == "+OK\r\n", "order seed");
        auto read = f.request({"BITCOUNT",key});
        // A younger command of the SAME connection stays behind the initial slice
        // under both schedulers, but may complete while that read is suspended.
        std::vector<std::string> shortargs{"SET",other,"short"};
        Op* next = read->client.rob().template acquire<false>(); require(next, "second slot");
        for (auto& arg : shortargs) require(next->push_arg(slice(arg)), "short args");
        next->spec = command_lookup(next->arg(0)); next->hash = FlatStore::hash_key(next->arg(1));
        next->shard = f.shard; next->state.store(OpState::Issued);
        Task shorttask{&read->client,read->client.rob().dispatch_id(),f.shard,nullptr};
        read->client.rob().publish();
        std::vector<std::string> writeargs{"SET",key,std::string(512,'\0')};
        Op* write = read->client.rob().template acquire<false>(); require(write, "third slot");
        for (auto& arg : writeargs) require(write->push_arg(slice(arg)), "write args");
        write->spec = command_lookup(write->arg(0)); write->hash = FlatStore::hash_key(write->arg(1));
        write->shard = f.shard; write->state.store(OpState::Issued);
        Task writetask{&read->client,read->client.rob().dispatch_id(),f.shard,nullptr};
        read->client.rob().publish();
        f.enqueue(read->task); f.enqueue(shorttask); f.enqueue(writetask); f.drain();
        require(read->op().state.load() != OpState::Done && next->state.load() == OpState::Done &&
                    write->state.load() == OpState::Done,
                "short queued behind first slice completes before long read");
        const auto slices = f.server.long_yield_stats(f.owner).slices.load();
        f.loop.long_yield_rotation();
        require(f.server.long_yield_stats(f.owner).slices.load() == slices,
                "extra owner turns cannot resume in the first-slice rotation");
        unsigned retired = 0; read->client.rob().drain([&](Op&) { ++retired; });
        require(retired == 0, "ROB holds younger reply");
        require(f.sync({"SET",key,std::string(512,'\0')}) == "+OK\r\n", "writer never waits for pin");
        require(f.sync({"GET",key}) == "$512\r\n" + std::string(512,'\0') + "\r\n", "later GET sees replacement");
        f.reclaim();
        for (unsigned rotation = 0; rotation < 7; ++rotation) {
            require(f.sync({"GET",other}) == "$5\r\nshort\r\n", "short stream progresses");
            f.loop.long_yield_begin_rotation();
            const auto before = f.server.long_yield_stats(f.owner).slices.load();
            f.loop.long_yield_rotation();
            require(f.server.long_yield_stats(f.owner).slices.load() == before + 1,
                    "one long slice despite short-command stream");
            require((read->op().state.load() == OpState::Done) == (rotation == 6),
                    "one bounded step each rotation");
        }
        f.finish(*read,0); require(read->reply() == ":4096\r\n", "read sees original value");
        std::vector<std::string> replies;
        read->client.rob().drain([&](Op& op) { replies.emplace_back(op.reply.data(),op.reply.size()); });
        require(replies == std::vector<std::string>{":4096\r\n","+OK\r\n","+OK\r\n"}, "serial reply order");
    }
    static void lifetimes(auto& f) {
        const auto key = f.key(); const std::string value(64,char(255)); f.limit(8);
        for (unsigned path = 0; path < 6; ++path) {
            require(f.sync({"SET",key,value}) == "+OK\r\n", "lifetime seed");
            auto read = f.request({"BITCOUNT",key}); f.run(*read);
            auto& store = f.server.shard(f.shard).store();
            require(store.outstanding_borrows() == 1, "first slice pins");
            if (path == 0) {
                read->client.mark_closing();
                require(!read->client.safe_to_release(), "disconnect retains pending Client");
            }
            if (path == 1) store.clear(); // production FLUSH storage operation
            if (path == 2) {
                // The serverless fixture has no foreign captures. Reclaim prior
                // cases' QSBR debt so this assertion isolates continuation debt.
                f.reclaim();
                require(!f.loop.owner_quiesced(), "migration cannot hand off suspended store");
            }
            if (path == 3) {
                f.loop.long_yield_rotation(true);
                require(store.outstanding_borrows() == 0 && f.server.long_yield_stats(f.owner).pins.load() == 0,
                        "shutdown abandonment releases pin");
                require(read->op().state.load() == OpState::Done, "shutdown completes ROB");
                continue;
            }
            if (path == 4) {
                // The table may be on its way to a smaller one; a cut waits for that.
                auto ready = store.snapshot_prepare(99,1000);
                while (ready == FlatStore::SnapshotWriteResult::Pending) ready = store.snapshot_prepare(99,1000);
                require(ready == FlatStore::SnapshotWriteResult::Ready, "prepare cut");
                require(store.snapshot_mark(f.shard,1000), "snapshot cut");
                store.snapshot_cancel();
            }
            if (path == 5) require(f.sync({"DEL",key}) == ":1\r\n", "delete pinned value");
            f.finish(*read,7); require(read->reply() == ":512\r\n", "control event preserves linearized read");
            if (path == 0) {
                read->client.rob().drain([](Op&) {});
                require(read->client.safe_to_release(), "disconnect can release Client after retirement");
            }
            if (path == 2) require(f.loop.owner_quiesced(), "migration fence opens after completion");
        }
        require(f.sync({"SET",key,value,"PX","1000000"}) == "+OK\r\n", "expiry seed");
        auto read = f.request({"BITCOUNT",key}); f.run(*read);
        auto& expiry_store = f.server.shard(f.shard).store();
        require(expiry_store.set_expire(FlatStore::hash_key(slice(key)), slice(key), 1) ==
                    FlatStore::TtlResult::Updated, "deterministic expired deadline");
        require(f.sync({"GET",key}) == "$-1\r\n", "expiry removes pinned key");
        f.finish(*read,7); require(read->reply() == ":512\r\n", "expiry preserves original read");
        // Disabling admission in the test image must not cancel existing progress.
        require(f.sync({"SET",key,value}) == "+OK\r\n", "disable seed");
        auto pending = f.request({"BITCOUNT",key}); f.run(*pending); f.limit(0);
        f.finish(*pending,7);
        const auto before = f.server.long_yield_stats(f.owner).slices.load();
        require(f.sync({"BITCOUNT",key}) == ":512\r\n", "off synchronous path");
        require(f.server.long_yield_stats(f.owner).slices.load() == before, "off mechanism counter unchanged");
    }
    static void run(bool reorder, bool local) {
        if (!reorder && !local)
            std::printf("longyield continuation bytes=%zu (plus list links and allocator overhead)\n",
                        sizeof(FusedExLoop::LongYieldPending));
        Fixture<> f(reorder, local);
        bitcount_boundary(f);
        ranges(f); ordering(f); lifetimes(f);
        const auto info = f.sync({"INFO","stats"});
        require(info.find("long_yield_commands:" + std::to_string(f.server.long_yield_stats(f.owner).commands.load()) + "\r\n") != std::string::npos,
                "INFO mechanism commands");
        require(info.find("long_yield_pins:0\r\n") != std::string::npos, "INFO drained pins");
        std::printf("PASS longyield reorder=%u read-local=%u: ranges, progress, ordering, replacement, cleanup\n",reorder,local);
    }
};
}
int main() {
    // Exercise admitted service with a valid ring, without requiring io_uring.
    tomo::g_ring_epoll_mode = true;
    tomo::CoreConcurrencyTest::require(tomo::command_registry_init(false), "registry");
#if !defined(TOMO_LONG_YIELD_NO_PROGRESS) && !defined(TOMO_SCAN_YIELD_NO_PROGRESS)
    { tomo::CoreConcurrencyTest::Fixture<> f(false,false); tomo::CoreConcurrencyTest::arming_dispatch(f); }
#endif
#ifdef TOMO_LONG_YIELD_ARM_ALL_CONTROL
    return 0;
#endif
#ifndef TOMO_LONG_YIELD_NO_PROGRESS
#ifndef TOMO_SCAN_YIELD_NO_PROGRESS
    { tomo::CoreConcurrencyTest::Fixture<> f(false,false); tomo::CoreConcurrencyTest::rotation_diagnostics(f); }
    { tomo::CoreConcurrencyTest::Fixture<> f(false,false); tomo::CoreConcurrencyTest::rotation_diagnostics(f, true); }

    for (unsigned rule : {tomo::kLongYieldRule}) {
        { tomo::CoreConcurrencyTest::Fixture<> f(false,false); tomo::CoreConcurrencyTest::budget_runtime(f, rule); }
            { tomo::CoreConcurrencyTest::Fixture<> f(false,true,tomo::ThreadMode::Fused); tomo::CoreConcurrencyTest::budget_runtime(f, rule); }
    }
#endif
#endif

#ifndef TOMO_LONG_YIELD_NO_PROGRESS
    for (int shard : {0,15}) {
        { tomo::CoreConcurrencyTest::Fixture<> f(false,false,tomo::ThreadMode::Fused,shard); tomo::CoreConcurrencyTest::scans(f); }

    }
    { tomo::CoreConcurrencyTest::Fixture<> f(true,true); tomo::CoreConcurrencyTest::scans(f); }

#endif
#ifdef TOMO_SCAN_YIELD_NO_PROGRESS
    return 0;
#endif
    for (bool reorder : {false,true})
        for (bool local : {false,true}) tomo::CoreConcurrencyTest::run(reorder, local);
}
