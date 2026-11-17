// Production phase engine and retry-inbox consumer, without sockets or worker loops.
#define main survivors_unused_main
#include "tests/atomic_survivors_unit.cc"
#undef main

namespace {
std::thread::id expected_run_thread;
unsigned observed_runs;
bool reverse_places = false;
void observe_run() {
    require(std::this_thread::get_id() == expected_run_thread, "Lua executes on dispatching thread");
    ++observed_runs;
}
void front_case_impl(Server& server, const std::string& a, const std::string& b,
                std::vector<std::string> args, const char* error = nullptr, bool gone = false,
                bool wound = false, bool verify_commit = false) {
    const bool expect_wound = wound;
    auto client_storage = std::make_unique<Client>(-1);
    Client& client = *client_storage;
    client.set_id(913);
    Request request(std::move(args));
    ScatterArenaPool pool; ScatterDispatch dispatch; Ring ring;
    observed_runs = 0;
    const auto runs = server.script_run_attempts(), fronts = server.script_front_runs();
    const auto inline_runs = server.script_wave_stat(false);
    const auto arenas = server.script_wave_stat(true);

    require(xshard_prepare(server, request.op, pool, 0, client.id(), dispatch, false, &client)
                == ScatterPrepare::Ready, "front script prepared");
    auto* state = dispatch.state;
    require(state->script_phase == ScriptPhase::Place, "writing script claims first");
    require(state->group_attempt()->slots.count == state->nsub && state->nsub == 2,
            "slot allocation is participant sized");
    require(server.script_wave_stat(true) == arenas + 1,
            "claim arena counted only on arena activation");
    const auto& slots = state->group_attempt()->slots;
    auto* first_slot = &slots.at(state->groups[0].shard);
    auto* second_slot = &slots.at(state->groups[1].shard);
    require(reinterpret_cast<uintptr_t>(first_slot) % 64 == 0 &&
                reinterpret_cast<uintptr_t>(second_slot) % 64 == 0 &&
                (reinterpret_cast<uintptr_t>(first_slot) + sizeof(TxnGroupSlot) - 1) / 64 <
                    reinterpret_cast<uintptr_t>(second_slot) / 64,
            "participant slots never share cache lines");
    std::vector<Task> pending;
    for (unsigned i=0; i<state->nsub; ++i)
        pending.push_back({&client, 0, state->groups[i].shard, state});
    if (reverse_places) std::reverse(pending.begin(), pending.end());
    unsigned finals = 0, owner_runs = 0;
    for (unsigned pass=0; !finals && pass<100; ++pass) {
        for (unsigned tid=0; tid<server.nthreads(); ++tid)
            server.thread(tid).drain_tasks([&](const Task& t) { pending.push_back(t); });
        std::vector<Task> retry;
        for (const auto& task : pending) {
            if (server.thread_mode() == ThreadMode::Split)
                require(state->script_phase != ScriptPhase::Run, "no owner RUN task posted");
            else {
                require(state->script_front_run == false, "fused retains owner RUN");
                owner_runs += state->script_phase == ScriptPhase::Run;
            }
            auto& owner = server.thread(server.worker_of_shard(task.shard));
            const auto result = xshard_execute(task, server.shard(task.shard), request.op, owner.id());
            // Inject after the first owner places and reads, while another
            // participant is missing.
            if (wound && server.txn_counter(TxnCounter::IntentsLive) > 0) {
                require(state->group_attempt()->phase.load() == TxnPhase::Placing,
                        "wound an incomplete placement, before Executing immunity");
                state->group_attempt()->phase.store(TxnPhase::Wounded);
                wound = false;
            }
            if (result == ScatterTaskResult::Defer || result == ScatterTaskResult::Retry) {
                if (gone) {
                    // Disconnect while the first PLACE is still waiting for arrivals.
                    client.mark_closing();
                    script_front_cancel(*state);
                }
                retry.push_back(task); continue;
            }
            if (gone && server.thread_mode() == ThreadMode::Fused && state->pending.load() == 1) {
                client.mark_closing();
                script_front_cancel(*state);
            }
            expected_run_thread = server.thread_mode() == ThreadMode::Fused
                                      ? std::this_thread::get_id() : std::thread::id{};
            const auto finished = xshard_complete_impl<false>(server, owner, ring, task, request.op);
            require(finished != ScatterFinish::Retry, "small test has phase capacity");
            finals += finished == ScatterFinish::Final;
        }
        pending.swap(retry);
        auto* inbox = server.multi_retry_lane(0).head.exchange(nullptr);
        if (inbox) {
            require(!inbox->next, "single front handoff");
            if (!state->group_attempt()->script_front_waiting) {
                require(state->aborted.load() && observed_runs == 0, "wounded PLACE never runs Lua");
                // Test the cancelled attempt's owner cleanup; redispatch is the unchanged path.
                finals = 1;
            } else {
                require(server.thread_mode() == ThreadMode::Split,
                        "fused RUN stays on the PLACE-completing thread");
                // Distinct physical thread: first-use Lua and FCALL registry synchronization.
                std::thread io([&] {
                    expected_run_thread = std::this_thread::get_id();
                    if (gone) {
                        // Closing is checked by the same consumer before workbench construction.
                        client.mark_closing();
                    }
                    script_front_resume<false>(server, server.thread(0), ring, *state, request.op);
                });
                io.join();
                if (request.op.state.load() == OpState::Done) finals = 1;
            }
        }
    }
    require(finals == 1 && pending.empty(), "activation decides exactly once");
    if (expect_wound)
        require(state->aborted.load() && observed_runs == 0, "wound cancelled the attempt before Lua");
    const unsigned expected = ((gone && state->script_front_run) ||
                               (state->aborted.load() && observed_runs == 0)) ? 0 : 1;
    if (server.thread_mode() == ThreadMode::Fused)
        require(owner_runs == expected, "owner RUN executes once");
    require(server.script_wave_stat(false) == inline_runs,
            "deleted inline RUN never fires");
    require(observed_runs == expected && server.script_run_attempts() == runs + expected &&
                server.script_front_runs() == fronts + (state->script_front_run ? expected : 0), "one Lua run and front counter");
    if (error) require(request.reply().find(error) != std::string::npos, "expected script error");
    if (verify_commit) {
        require(request.reply() == ":7\r\n", "successful Lua reply");
        script_front_cancel(*state);
        require(!state->aborted.load(), "close cannot cancel an already committed decision");
        require(local(server, {"GET", a}) == "$1\r\nA\r\n" &&
                local(server, {"GET", b}) == "$1\r\nB\r\n", "both owner writes committed");
    }
    const auto lookup_deltas = state->group_attempt()->script_lookup_hits +
                               state->group_attempt()->script_lookup_misses;
    auto& coordinator_stats = server.shard(state->script_coordinator_shard).stats();
    const auto lookups_before_cleanup = coordinator_stats.hits + coordinator_stats.misses;
    request.op.attach_scatter_state(state); client.atomic_group_started();
    xshard_retire(server, server.thread(0), ring, client, request.op, pool, 0, nullptr,nullptr,nullptr);
    {
        // IO has retired its reply. Simulate receive-buffer reuse and disconnect
        // before any owner consumes the decision or frees its lazy claim anchor.
        client.mark_closing();
        client_storage.reset();
        for (auto& arg : request.args) std::fill(arg.begin(), arg.end(), 'X');
        std::vector<std::string>().swap(request.args);
        for (uint32_t i = 0; i < state->key_count; ++i) {
            const auto key = state->group_attempt()->claim_keys[i];
            require(std::string(key.p, key.n) == (i ? b : a),
                    "claim arena survives receive overwrite and close");
        }
        const auto base = reinterpret_cast<uintptr_t>(state->group_attempt()->claim_bytes.get());
        const auto end = base + a.size() + b.size();
        for (uint32_t i = 0; i < state->nsub; ++i)
            for (const auto& claim : state->group_attempt()->claims[state->groups[i].shard]) {
                const auto key = claim.key.slice();
                const auto address = reinterpret_cast<uintptr_t>(key.p);
                require(!claim.key.empty() && address >= base && address + key.n <= end,
                        "owner claims borrow the unit arena rather than individual strings");
            }
    }
    for (unsigned shard = 0; shard < server.nshards(); ++shard)
        xshard_cleanup_shard(server, server.shard(shard), 256);
    pool.reap_deferred();
    require(coordinator_stats.hits + coordinator_stats.misses == lookups_before_cleanup + lookup_deltas,
            "coordinator owner folds lookup counters exactly once");
    require(server.txn_counter(TxnCounter::IntentsLive) == 0 && server.script_intents_live() == 0,
            "all claim gauges zero");
    require(local(server, {"SET", a, "after"}) == "+OK\r\n" &&
            local(server, {"SET", b, "after"}) == "+OK\r\n", "plain writes after claims complete");
}
// Each case starts with cold thread-local Lua engines, including both FCALL generations.
void front_case(Server& server, const std::string& a, const std::string& b,
                std::vector<std::string> args, const char* error = nullptr, bool gone = false,
                bool wound = false, bool verify_commit = false) {
    std::thread driver([&] { front_case_impl(server,a,b,std::move(args),error,gone,wound,verify_commit); });
    driver.join();
}

}
int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    std::printf("wave layout: slot=%zu phase=%zu age=%zu retry=%zu deadline=%zu arrivals=%zu placements=%zu metadata=%zu front=%zu\n",
                sizeof(TxnGroupSlot), offsetof(TxnGroupAttempt, phase), offsetof(TxnGroupAttempt, age_ns),
                offsetof(TxnGroupAttempt, retry), offsetof(TxnGroupAttempt, retry_after_ns),
                offsetof(TxnGroupAttempt, arrivals), offsetof(TxnGroupAttempt, placements),
                offsetof(TxnGroupAttempt, participants), offsetof(TxnGroupAttempt, script_front_waiting));
    Config cfg; cfg.databases=1; cfg.shards=16; cfg.even_ifid=2; cfg.even_ex=2;
    cfg.key_lb=cfg.client_lb=cfg.flip_auto=0; cfg.save.clear(); cfg.net_io=NetIoEngine::Epoll;
    cfg.enable_debug_command=DebugCommandMode::Yes;
    cfg.atomic = argc > 2 ? std::atoi(argv[2]) : 0;
    cfg.thread_mode=argc>1 && std::string(argv[1])=="1s" ? ThreadMode::Fused : ThreadMode::Split;
    Server server; require(server.prepare_boot(cfg) && server.init(cfg), "serverless init");
    command_bind_server(&server);
    txn_group_slot_oom(server);
    for (unsigned t=0;t<server.nthreads();++t)
        require(cfg.thread_mode==ThreadMode::Fused ? server.thread(t).init_task_inbox_local_fused()
          : server.thread(t).init_task_inbox_local(server.placement().ifid_threads(),server.placement().ex_threads()), "inbox init");
    script_front_test_run=observe_run;
    reverse_places = argc > 5 && std::atoi(argv[5]);
    const unsigned b_shard = argc > 4 && std::atoi(argv[4]) ? server.nthreads() : 1;
    auto a=key_on(server,0,"front-a"), b=key_on(server,b_shard,"front-b");
    const std::string writes="redis.call('GET',KEYS[1]); redis.call('SET',KEYS[1],'A'); "
                             "redis.call('SET',KEYS[2],'B'); ";
    front_case(server,a,b,{"EVAL",writes+"return 7","2",a,b},nullptr,false,false,true);
    require(local(server,{"FUNCTION","LOAD","#!lua name=front\nredis.register_function('front',function(keys,args) redis.call('SET',keys[1],'fn'); return 7 end)"})=="$5\r\nfront\r\n", "load library");
    front_case(server,a,b,{"FCALL","front","2",a,b});
    require(local(server,{"FUNCTION","FLUSH"})=="+OK\r\n", "flush library");
    front_case(server,a,b,{"FCALL","front","2",a,b},"Function not found");
    front_case(server,a,b,{"EVAL",writes+"error('front-runtime')","2",a,b},"front-runtime");
    front_case(server,a,b,{"EVAL",writes+"return redis.call('GET','undeclared')","2",a,b},"declared");
    front_case(server,a,b,{"EVAL",writes+"local n=0; for i=1,1000000 do n=n+i end; return 7","2",a,b},nullptr,false,false,true);
    front_case(server,a,b,{"EVAL",writes+"return 8","2",a,b},nullptr,true);
    front_case(server,a,b,{"EVAL",writes+"return 9","2",a,b},nullptr,false,true);
    const std::string readonly = "return 42";
    front_case(server,a,b,{"EVAL",readonly,"2",a,b});
    {
        Client client{-1}; client.set_id(914);
        Request request({"EVAL",readonly,"2",a,b});
        ScatterArenaPool pool; ScatterDispatch dispatch;
        const auto fronts = server.script_front_runs();
        require(xshard_prepare(server,request.op,pool,0,client.id(),dispatch,false,&client)
                    == ScatterPrepare::Ready, "warm read-only preparation");
        require(dispatch.state->script_phase == ScriptPhase::Pin &&
                    !dispatch.state->script_front_run && server.script_front_runs() == fronts,
                "read-only hint retains original optimistic flow with front switch enabled");
        xshard_abandon_unpublished(dispatch.state,pool,0);
    }
    const auto info = local(server, {"INFO", "stats"});
    require(info.find("script_wave_inline_runs:" + std::to_string(server.script_wave_stat(false)) + "\r\n") != std::string::npos &&
                info.find("script_wave_claim_arenas:" + std::to_string(server.script_wave_stat(true)) + "\r\n") != std::string::npos,
            "INFO exposes exact wave counters");
    std::puts("front Lua placement, one run, errors, claims and fresh-thread FCALL PASS");
}
