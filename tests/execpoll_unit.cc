// Production EXEC owner turns, no worker, listener, load generator or timing loop.
#define TOMO_CORE_CONCURRENCY_TEST
#define TOMO_STORE_REGRESSION_TEST
#define main execpoll_core_unused_main
#include "tests/core_concurrency_unit.cc"
#undef main
#define main execpoll_atomic_unused_main
#include "tests/atomic_survivors_unit.cc"
#undef main

namespace tomo {
struct TxnChainTest {
    template <bool Fused>
    static void classify(unsigned commands, bool same_owner, bool sets, bool diagnostic,
                         unsigned owners, bool late = false, unsigned atomic = 1, const std::string& scenario = "wait") {
        CoreConcurrencyTest::Fixture<Fused> f(false, Fused ? owners : 8, 16, 1, 8 - owners, false, -1, atomic);
        command_bind_server(&f.server);
        const_cast<Config&>(f.server.cfg()).enable_debug_command = DebugCommandMode::Yes;
        std::string error;
        require(acl_initialize(f.server, f.server.cfg(), error), "default ACL");
        require(local(f.server, {"DEBUG", "EXEC-POLL", diagnostic ? "1" : "0"}) == "+OK\r\n",
                "arm diagnostic through DEBUG");
        require(local(f.server, {"DEBUG", "EXEC-POLL", "2"}) == "-ERR expected 0 or 1\r\n",
                "reject invalid selector");
        require(local(f.server, {"DEBUG", "EXEC-WAIT", "1"}).starts_with("-ERR"),
                "removed study word is rejected");
        Client client{-1};
        f.client(client);
        std::vector<int32_t> shards;
        const auto first_owner = f.server.worker_of_shard(0);
        for (unsigned sid = 0; sid < f.server.nshards(); ++sid)
            if (same_owner ? f.server.worker_of_shard(sid) == first_owner
                           : (!Fused || f.server.worker_of_shard(sid) < owners))
                shards.push_back(sid);
        require(!shards.empty(), "selected shards");
        std::vector<std::string> keys;
        for (unsigned i = 0; i < commands; ++i) {
            // Private keys, including distinct keys when commands outnumber shards.
            const auto sid = shards[i % shards.size()];
            auto key = f.key(sid);
            if (i >= shards.size()) {
                for (unsigned suffix = i; ; ++suffix) {
                    key = "execpoll-" + std::to_string(i) + "-" + std::to_string(suffix);
                    if (f.server.router().shard_of(FlatStore::hash_key(slice(key))) == sid) break;
                }
            }
            keys.push_back(key);
            require(local(f.server, {"SET", key, "old"}) == "+OK\r\n", "seed value");
        }
        require(multi_io(f.server, client, {"MULTI"}) == "+OK\r\n", "MULTI");
        std::string expected = "*" + std::to_string(commands) + "\r\n";
        for (unsigned i = 0; i < commands; ++i) {
            const bool write = sets || i % 2;
            if (scenario == "error" && i == 0) {
                require(multi_io(f.server, client, {"INCR", keys[i]}) == "+QUEUED\r\n",
                        "queue execution error");
                expected += "-ERR value is not an integer or out of range\r\n";
                continue;
            }
            require(multi_io(f.server, client, write ? std::vector<std::string>{"SET", keys[i], "new"}
                                                    : std::vector<std::string>{"GET", keys[i]}) ==
                        "+QUEUED\r\n", "queued command");
            expected += write ? "+OK\r\n" : "$3\r\nold\r\n";
        }
        Request request({"EXEC"});
        MultiExecState* state = nullptr;
        require(multi_handle_io(f.server, client, request.op, f.io_id, state) == MultiIoAction::Dispatch,
                "prepare EXEC");
        Op* carrier = client.rob().acquire();
        require(carrier, "ROB carrier");
        carrier->spec = request.op.spec;
        carrier->attach_multi_state(state);
        client.rob().publish();
        multi_dispatch_started(client, state);
        client.atomic_group_started();
#ifndef TOMO_EXECWAIT_NO_GUARD
        // Isolate every release predicate before dispatch; emulate a remote
        // publication after a bounded refused sample, without clocks or workers.
        {
            const auto sid = state->shards.front();
            const auto owner = f.server.worker_of_shard(sid);
            auto task = multi_make_task(&client, 0, sid, state);
            auto& node = multi_owner_retry_node(task);
            node.wait_reason = static_cast<uint8_t>(ExecPollWait::Placement);
            require(!multi_exec_wait_ready(task, owner), "abort still waits for placement cleanup");
            state->watch_phase_done.store(true, std::memory_order_release);
#ifndef TOMO_EXECWAIT_DROP_RELEASE
            require(multi_exec_wait_ready(task, owner), "placement publication releases waiter");
#endif
            state->watch_phase_done.store(false);
            node.wait_reason = static_cast<uint8_t>(ExecPollWait::Decision);
            require(!multi_exec_wait_ready(task, owner), "abort still waits for finalizer cleanup");
            state->finalized.store(true, std::memory_order_release);
#ifndef TOMO_EXECWAIT_DROP_RELEASE
            require(multi_exec_wait_ready(task, owner), "decision publication releases waiter");
#endif
            state->finalized.store(false);
            state->decision.aborted.store(false);
            node.wait_reason = static_cast<uint8_t>(ExecPollWait::OlderUnit);
            std::atomic<uint64_t> epoch{0};
            std::atomic<bool> aborted{false};
            std::atomic<uint32_t> refs{0};
            auto& blocker = state->place_blockers[state->slot(sid)];
            blocker.pin(&epoch, &aborted, &refs);
            require(!multi_exec_wait_ready(task, owner), "an older live claim stops the retry");
#ifndef TOMO_EXECWAIT_DROP_RELEASE
            epoch.store(1, std::memory_order_release);
            require(multi_exec_wait_ready(task, owner), "older claim committed");
            epoch.store(0);
            aborted.store(true, std::memory_order_release);
            require(multi_exec_wait_ready(task, owner), "older claim abandoned");
            aborted.store(false);
            state->decision.aborted.store(true, std::memory_order_release);
            require(multi_exec_wait_ready(task, owner), "wounded waiter must release its own claims");
            state->decision.aborted.store(false);
#endif
            blocker.clear();
            require(!refs.load(), "no pin leaked");
            // The routing escape must bypass any closed predicate.
            node.wait_reason = static_cast<uint8_t>(ExecPollWait::Decision);
            require(multi_exec_wait_ready(task, (owner + 1) % f.server.nthreads()),
                    "stale owner never retains a waiter behind the guard");
            node.wait_reason = 255;
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
                auto& c = f.server.exec_poll_counters(tid);
                c.wait_skips.store(0);
                c.wait_releases.store(0);
                c.wait_backstops.store(0);
            }
        }
#endif
        // One fair owner turn, in production order: retry service, then inbox batch.
        // No synthetic delay, busy loop, timer or assumptions about peer speed.
        bool injected = false;
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
            auto& loop = f.loops[tid];
            loop.template service_multi_retries<false>();
            for (int32_t sid : state->shards)
                if (f.server.worker_of_shard(sid) == tid) {
                    require(loop.execute(multi_make_task(&client, 0, sid, state)), "initial fragment");
                    if ((scenario == "abort" || scenario == "wound") && !injected) {
                        if (scenario == "wound") {
                            state->decision.phase.store(TxnPhase::Wounded);
                            multi_cancel_decision(state->decision, sid);
                        } else state->decision.aborted.store(true, std::memory_order_release);
                        injected = true;
                    }
                    if (scenario == "close" && !injected) {
                        multi_close_entry(f.io, client);
                        injected = true;
                    }
                    if (late && !injected) {
                        auto& counter = f.server.exec_poll_counters(tid)
                            .values[1][0][static_cast<unsigned>(Fused && kExecFusedOnewave ? ExecPollWait::Placement : ExecPollWait::Arrival)];
                        const auto before = counter.load();
                        loop.template service_multi_retries<false>();
#ifdef TOMO_EXECWAIT_NO_GUARD
                        require(counter.load() == before + 1,
#else
                        require(counter.load() == before,
#endif
                                "late remote placement records exactly one no-progress re-execution");
                        injected = true;
                    }
                }
        }
        require(!late || injected, "late placement control ran");
        unsigned rounds = 0;
        for (; rounds < 16 && state->tasks_pending.load(); ++rounds)
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
                f.loops[tid].template service_multi_retries<false>();
        require(!state->tasks_pending.load() && state->finalized.load(), "bounded EXEC liveness");
        if (scenario == "wound") {
            require(state->doomed && f.server.multi_retry_lane(f.io_id).head.load(),
                    "wound hands completed attempt to existing IO retry lane");
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
                require(f.loops[tid].multi_retries_.empty(), "wound leaves no EX waiter");
            release_records(f.server);
            multi_shutdown_entry(f.io);
            require(carrier->state.load() == OpState::Done, "shutdown releases wounded attempt");
            return;
        }
        require(carrier->state.load() == OpState::Done, "Done published");
        const auto participant_count = state->shards.size();
        if (!diagnostic)
            for (int32_t sid : state->shards)
                require(!(state->execution_noted[state->slot(sid)] & 32u),
                        "off preserves spare owner bit");
        // Child replies are assembled by the ordinary retirement path.
        std::vector<MultiExecState*> deferred;
        multi_retire(client, *carrier, deferred);
        // multi_retire can retain MVCC records; verify reply before releasing them.
        if (scenario == "abort") expected = "-EXECABORT Transaction discarded because of an execution error.\r\n";
        require(std::string(carrier->reply.data(), carrier->reply.size()) == expected, "exact aggregate reply");
        for (unsigned i = 0; i < commands; ++i)
            require(local(f.server, {"GET", keys[i]}) ==
                        (scenario != "abort" && (sets || i % 2) ? "$3\r\nnew\r\n" : "$3\r\nold\r\n"), "final value");
        uint64_t totals[2][2]{};
        std::printf("CELL mode=%s owners=%u shape=%s commands=%u kind=%s diagnostic=%u rounds=%u atomic=%u participants=%zu\n",
                    Fused ? "1s" : "2s", owners, same_owner ? "same" : "distributed", commands,
                    sets ? "SET" : "GETSET", diagnostic, rounds, atomic, participant_count);
        for (unsigned resumed = 0; resumed < 2; ++resumed)
            for (unsigned advanced = 0; advanced < 2; ++advanced)
                for (unsigned wait = 0; wait < static_cast<unsigned>(ExecPollWait::Count); ++wait) {
                    uint64_t count = 0;
                    for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
                        count += f.server.exec_poll_counters(tid).values[resumed][advanced][wait].load();
                    totals[resumed][advanced] += count;
                    if (count) std::printf("  %s %s %s %llu\n", resumed ? "resume" : "initial",
                                           advanced ? "advanced" : "wait", exec_poll_wait_names[wait],
                                           (unsigned long long)count);
                }
        const auto surface = local(f.server, {"DEBUG", "EXEC-POLL"});
        require(surface.find("resume advanced complete ") != std::string::npos,
                "DEBUG exposes per-owner classification");
        require(surface.find(" skips ") != std::string::npos &&
                    surface.find(" releases ") != std::string::npos &&
                    surface.find(" backstops ") != std::string::npos,
                "DEBUG EXEC-POLL exposes guard counters");
        if (diagnostic) {
            require(totals[0][1] > 0, "diagnostic observed initial protocol steps");
            if (participant_count > 1)
                require(totals[1][0] + totals[1][1] > 0, "diagnostic observed re-execution");
        } else
            require(totals[0][0] + totals[0][1] + totals[1][0] + totals[1][1] == 0,
                    "off leaves diagnostics untouched");
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid)
            require(f.loops[tid].multi_retries_.empty(), "no queued tasks");
        {
            uint64_t skips = 0, releases = 0, backstops = 0;
            for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
                auto& c = f.server.exec_poll_counters(tid);
                skips += c.wait_skips.load();
                releases += c.wait_releases.load();
                backstops += c.wait_backstops.load();
                for (unsigned resumed = 0; resumed < 2; ++resumed)
                    for (unsigned advanced = 0; advanced < 2; ++advanced)
                        if constexpr (Fused && kExecFusedOnewave)
                        require(c.values[resumed][advanced][static_cast<unsigned>(ExecPollWait::Arrival)].load() == 0,
                                "EXEC never records an arrival wait");
                for (auto reason : {ExecPollWait::Arrival, ExecPollWait::Placement, ExecPollWait::Decision})
                    require(c.values[1][0][static_cast<unsigned>(reason)].load() == 0,
                            "guard prevents unchanged barrier executions");
            }
            std::printf("  guarded skips=%llu releases=%llu backstops=%llu\n",
                        (unsigned long long)skips, (unsigned long long)releases,
                        (unsigned long long)backstops);
            require(backstops == 0, "conflict-free has no backstop resumptions");
            if (diagnostic && scenario == "wait")
                require(totals[1][1] == (Fused && kExecFusedOnewave ? 2 : 3) * participant_count -
                                            (Fused && kExecFusedOnewave ? 2 : 3),
                        "one execution per useful protocol step after barrier releases");
            require(!late || skips != 0, "late guard actually skipped");
        }
        release_records(f.server);
        multi_reap_deferred(deferred);
        require(deferred.empty(), "all state pins released");
    }
};
}
int main(int argc, char** argv) {
    require(argc >= 6 && argc <= 9, "1s|2s same|distributed 2|8|32 GETSET|SET owners");
    require(command_registry_init(false), "commands");
    const auto commands = std::strtoul(argv[3], nullptr, 10);
    const auto owners = std::strtoul(argv[5], nullptr, 10);
    require(commands == 2 || commands == 8 || commands == 32, "command count");
    require(owners == 4 || owners == 8, "owner count");
    const bool same = std::string(argv[2]) == "same", sets = std::string(argv[4]) == "SET";
    const bool diagnostic = argc < 7 || std::string(argv[6]) != "off";
    const bool late = argc >= 7 && std::string(argv[6]) == "late";
    const unsigned atomic = argc >= 8 ? std::strtoul(argv[7], nullptr, 10) : 1;
    require(atomic <= 1, "atomic selector");
    if (std::string(argv[1]) == "1s")
        TxnChainTest::classify<true>(commands, same, sets, diagnostic, owners, late, atomic, argc == 9 ? argv[8] : "wait");
    else {
        require(owners == 4, "split fixture has four IO and four EX");
        TxnChainTest::classify<false>(commands, same, sets, diagnostic, owners, late, atomic, argc == 9 ? argv[8] : "wait");
    }
}
