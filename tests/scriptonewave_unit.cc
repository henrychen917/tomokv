// Deterministic production owner phases; no workers, sockets, or ring startup.
static int onewave_test_control = 0;
#define TOMO_ONEWAVE_TEST(n) (onewave_test_control == (n))
#define main onewave_survivors_main
#include "tests/atomic_survivors_unit.cc"
#undef main

namespace {
using Counter = Server::ScriptOnewaveCounter;
// Claim fixture and wound-publication window from at412_owner.cc.
struct ScriptUnit {
    Server& server;
    Client client{-1};
    std::unique_ptr<MultiExecState> exec;
    ScatterState state;
    TxnGroupAttempt attempt;
    bool script;
    ScriptUnit(Server& s, bool e, uint64_t age) : server(s), script(e) {
        client.set_id(e ? 801 : 802);
        // This owner-only fixture declares physical shard IDs directly, just
        // like the survivor/index fixtures. Production EXEC discovers compact
        // participant slots while preparing its queued commands.
        exec.reset(fixture_allocate_state(s, client, 0, MultiStateKind::Execute));
        require(bool(exec), "owner unit allocation");
        exec->read_only = false;
        state.server = &s;
        state.kind = Kind::Script;
        state.watch_refs.store(ScatterState::kGroupAttemptRef);
        state.group_attempt_storage = &attempt;
        attempt.slots.init(s.nshards());
        attempt.age_ns = exec->decision.age_ns = age;
    }
    auto& phase() { return script ? attempt.phase : exec->decision.phase; }
    auto& epoch() { return script ? state.epoch : exec->decision.epoch; }
    auto& aborted() { return script ? state.aborted : exec->decision.aborted; }
    const void* token() { return script ? static_cast<void*>(&state) : exec.get(); }
    void claim(unsigned sid, const std::string& key) {
        txn_add_claim(exec->claims[sid], slice(key), TxnClaimMode::Write);
    }
    void unpin() {
        for (unsigned sid : {0, 1})
            (script ? attempt.place_blockers[sid] : exec->place_blockers[sid]).clear();
    }
    bool place(unsigned sid) {
        Shard::WatchReservation entry{
            token(), &epoch(), &aborted(), script ? &state.watch_refs : &exec->watch_refs,
            &client, 0,        false,      true};
        entry.unit_kind = script ? 2 : 1;
        return server.shard(sid).watch_place_unit(exec->claims[sid], entry);
    }
    void finish() {
        epoch().store(server.atomic_commit());
        for (unsigned sid : {0, 1}) server.shard(sid).watch_finish_unit(exec->claims[sid], token());
    }
    ~ScriptUnit() {
        aborted().store(true);
        unpin();
        for (unsigned sid : {0, 1}) server.shard(sid).watch_finish_unit(exec->claims[sid], token());
    }
};

void wound_window(Server& server) {
    ScatterState state;
    state.server = &server;
    state.kind = Kind::Script;
    Request op({"EVAL", "return 1", "0"});
    require(script_group_prepare(state, server, 0, op.op), "script sidecar exists before owner wave");
    state.group_attempt()->phase.store(TxnPhase::Wounded);
    require(!state.epoch.load() && !state.aborted.load(),
            "pause wound before cancellation publication");
    require(script_group_read(state, server.shard(0), op.op) == ScatterTaskResult::Complete,
            "wounded script stops materialization");
    require(state.aborted.load() && state.epoch.load() == kAtomicCancelledEpoch,
            "script guard publishes cancellation before completion");
    uint64_t zero = 0;
    require(!state.epoch.compare_exchange_strong(zero, 123),
            "terminal commit cannot win the wound window");
    // Integration: the wound decision survives the owner->IO retry hand-off.
    Client client{-1};
    Ring ring;
    state.owner_io = 0;
    state.pending.store(0);
    server.atomic_apply_open(0, state.apply_open);
    require(script_escalate_handoff(server, server.thread(0), ring, Task{&client, 0, 0, &state},
                                    op.op) == ScatterFinish::Waiting,
            "wounded escalated script hands off, never publishes a final reply");
    require(state.epoch.load() == kAtomicCancelledEpoch && !state.apply_open.load() &&
                op.op.reply.size() == 0 &&
                server.multi_retry_lane(0).head.exchange(nullptr) == &state.group_attempt()->retry,
            "cancelled decision, closed apply and one retry survive hand-off");
    require(txn_group_release(state), "empty sidecar retires");
    std::puts("AT4-WOUND-1 script cancellation and hand-off PASS");
}

struct Wave {
    Server& server;
    Client client{-1};
    std::vector<std::string> args;
    Op& op;
    ScatterArenaPool pool;
    Ring ring;
    ScatterState* state = nullptr;
    std::vector<Task> tasks;
    unsigned finals = 0;
    Wave(Server& s, std::vector<std::string> a, uint64_t id = 951)
        : server(s), args(std::move(a)), op(*client.rob().acquire()) {
        client.set_id(id);
        op.reset();
        for (auto& arg : args) require(op.push_arg(slice(arg)), "wave arguments");
        op.spec = command_lookup(op.arg(0));
        ScatterDispatch dispatch;
        const auto prepared = xshard_prepare(s, op, pool, 0, id, dispatch, false, &client);
        if (prepared != ScatterPrepare::Ready)
            std::fprintf(stderr, "wave command=%s prepare=%u reply=%.*s\n", args[0].c_str(),
                         unsigned(prepared), int(op.reply.size()), op.reply.data());
        require(prepared == ScatterPrepare::Ready, "wave prepares");
        state = dispatch.state;
        op.attach_scatter_state(state);
        client.rob().publish();
        client.atomic_group_started();
        for (unsigned i = 0; i < state->nsub; ++i)
            tasks.push_back(Task{&client, 0, state->groups[i].shard, state});
    }
    bool execute(Task task) {
        auto& owner = server.thread(server.worker_of_shard(task.shard));
        const auto result = xshard_execute(task, server.shard(task.shard), op, owner.id());
        if (result == ScatterTaskResult::Defer || result == ScatterTaskResult::Retry) return false;
        require(result == ScatterTaskResult::Complete, "owner completes");
        if (state->kind == Kind::Script && state->group_attempt() &&
            state->script_phase == ScriptPhase::Apply)
            require(server.shard(task.shard).store().atomic_cancel_targets() == 0,
                    "claim APPLY contributes no scatter cancel targets");
        const auto finish = xshard_complete_impl<false>(server, owner, ring, task, op);
        if (finish == ScatterFinish::Final) ++finals;
        else if (finish == ScatterFinish::CommitQueued) xshard_queue_commit(server, owner, task);
        else require(finish == ScatterFinish::Waiting, "wave completion is waiting");
        return true;
    }
    bool shard(unsigned sid) {
        auto it = std::find_if(tasks.begin(), tasks.end(), [&](const Task& t) { return t.shard == int(sid); });
        require(it != tasks.end(), "requested participant exists");
        Task task = *it;
        if (!execute(task)) return false;
        tasks.erase(it);
        return true;
    }
    void turn(bool allow_retry = false) {
        for (unsigned tid = 0; tid < server.nthreads(); ++tid)
            server.thread(tid).drain_tasks([&](const Task& task) {
                require(task.client == &client, "wave owns dispatched task");
                tasks.push_back(task);
            });
        std::vector<Task> pending;
        pending.swap(tasks);
        for (const auto& task : pending) if (!execute(task)) tasks.push_back(task);
        if (auto* node = server.multi_retry_lane(0).head.exchange(nullptr)) {
            require(node == &state->group_attempt()->retry && !node->next, "unique IO handoff");
            if (state->group_attempt()->script_front_waiting) {
                script_front_resume<false>(server, server.thread(0), ring, *state, op);
                if (op.state.load() == OpState::Done) ++finals;
            } else {
                require(allow_retry, "unexpected wounded retry");
                script_escalate_redispatch<false>(server, server.thread(0), ring, pool, *state);
                state = op.scatter_state();
            }
        }
    }
    void finish(bool allow_retry = false) {
        for (unsigned pass = 0; !finals && pass < 32; ++pass) turn(allow_retry);
        require(finals == 1 && tasks.empty() && state->pending.load() == 0,
                "bounded script completion and released pending credit");
        require(!state->apply_open.load(), "owner closes apply window");
    }
    void retire() {
        xshard_retire(server, server.thread(0), ring, client, op, pool, 0, nullptr, nullptr, nullptr);
        state = nullptr;
        release_records(server);
        pool.reap_deferred();
        require(!server.atomic_inflight() && !server.atomic_apply_inflight(), "admission and apply drained");
        for (unsigned sid = 0; sid < server.nshards(); ++sid)
            require(!server.shard(sid).has_watches(), "all claims and anchors released");
    }
};
std::vector<std::string> script_args(Server& server, unsigned n, const char* prefix) {
    std::vector<std::string> args{"EVAL", "redis.call('SET',KEYS[1],'new'); return redis.call('GET',KEYS[2])", std::to_string(n)};
    for (unsigned i = 0; i < n; ++i) args.push_back(key_on(server, i, prefix));
    return args;
}
void conflict_free(Server& server) {
    auto args = script_args(server, 4, "onewave");
    for (unsigned i = 3; i < args.size(); ++i) local(server, {"SET", args[i], "old"});
    const auto places = server.script_onewave_stat(Counter::Place);
    const auto runs = server.script_run_attempts();
    const auto applies = server.script_apply_owner_tasks();
    Wave wave(server, args);
    Request writer({"SET", args[3], "foreign"});
    require(wave.shard(0), "zero arrival parks: first participant reads on first invocation");
    require(!multi_plain_write_ready(server.shard(0), writer.op), "plain writer cannot pass first read");
    wave.finish();
    require(multi_plain_write_ready(server.shard(0), writer.op),
                         "plain writer passes after script decision");
    require(server.script_run_attempts() == runs + 1 && server.script_apply_owner_tasks() == applies + 1,
            "one Lua run and D APPLY invocations");
    require(server.script_onewave_stat(Counter::Place) == places + 4, "exactly P PLACE invocations");
    require(server.script_onewave_stat(Counter::ArrivalParks) == 0, "zero arrival parks");
    require(server.script_onewave_stat(Counter::WaitPolls) == 0, "zero deferred polls without conflict");
    require(std::string(wave.op.reply.data(), wave.op.reply.size()) == "$3\r\nold\r\n", "Lua reads expected image");
    require(local(server, {"GET", args[3]}) == "$3\r\nnew\r\n", "script value visible");
    require(server.shard(0).store().atomic_cancel_targets() == 0, "claim APPLY contributes no scatter cancel targets");
    auto& store = server.shard(0).store();
    const auto taken = store.atomic_cancel_walks_taken(), skipped = store.atomic_cancel_walks_skipped();
    cancel_applied_scripts(store, FlatStore::hash_key(slice(args[3])), slice(args[3]), wave.state);
    require(store.atomic_cancel_walks_taken() == taken && store.atomic_cancel_walks_skipped() == skipped + 1,
            "claim APPLY takes no walk");
    wave.retire();
}
void blind(Server& server, bool completing) {
    auto args = script_args(server, 2, completing ? "onewave-completing" : "onewave-crossing");
    for (unsigned i = 3; i < args.size(); ++i) local(server, {"SET", args[i], "old"});
    const auto restarts = server.script_onewave_stat(Counter::BlindRestarts);
    const auto runs = server.script_run_attempts();
    Wave script(server, args);
    // The blind group's fragments are real production installs. Keep its final
    // commit queued so pending==0, epoch==0 is a genuine Completing witness.
    const auto extra = key_on(server, 2, "onewave-blind-extra");
    Wave group(server, {"MSET", completing ? extra : args[3], "G", args[4], "G"}, 952);
    require(group.shard(1), "blind installs on B");
    if (completing) {
        require(script.shard(0), "script holds a read claim elsewhere");
        require(group.shard(2), "blind finishes both fragments");
    }
    else require(script.shard(0), "script reads A before blind A arrives");
    const bool completed = script.shard(1);
    if (completing) require(!completed, "Completing group is not read before decision");
    if (completing) {
        require(!script.state->aborted.load() && script.state->group_attempt()->placements.load() == 1,
                "Completing group is not read before decision");
        require(server.script_onewave_stat(Counter::BlindRestarts) == restarts, "Completing never restarts");
    } else {
        require(completed && script.state->group_attempt()->phase.load() == TxnPhase::Wounded &&
                    server.script_onewave_stat(Counter::BlindRestarts) == restarts + 1,
                "Crossing causes exactly one blind restart");
        require(group.shard(0), "blind progresses without victim poll");
    }
    const auto owner = server.worker_of_shard(completing ? 2 : 0);
    xshard_flush_commits(server, server.thread(owner), group.ring, nullptr, [](void*, Client*) {});
    require(group.state->epoch.load() && !group.state->pending.load(), "blind decides independently of script claims");
    group.finals = 1;
    // Retire blind without global-drained assertions while the script is live.
    xshard_retire(server, server.thread(0), group.ring, group.client, group.op, group.pool, 0, nullptr, nullptr, nullptr);
    group.state = nullptr;
    if (!completing) {
        // Complete the wounded B credit and consume exactly one retry handoff.
        require(!script.state->pending.load(), "wounded B already completed its credit");
        auto* old = script.state->group_attempt();
        const auto age = old->age_ns;
        old->retry_after_ns.store(0);  // deterministic backoff expiry; no sleeping
        script.turn(true);
        require(script.state->group_attempt()->age_ns == age,
                "retry inherits age");
    }
    script.finish();
    require(server.script_run_attempts() == runs + 1, "wounded attempt never runs Lua");
    require(std::string(script.op.reply.data(), script.op.reply.size()) == "$1\r\nG\r\n", "script sees decided blind value");
    script.retire();
}
void abort_after_read(Server& server) {
    auto args = script_args(server, 3, "onewave-abort");
    for (unsigned i = 3; i < args.size(); ++i) local(server, {"SET", args[i], "old"});
    const auto runs = server.script_run_attempts();
    Wave wave(server, args);
    require(wave.shard(0), "first participant placed and read before abort");
    fail_new_after = 0;
    require(wave.shard(1) && allocation_failed, "second participant claim allocation aborts");
    fail_new_after = -1;
    wave.finish();
    require(wave.state->aborted.load() && server.script_run_attempts() == runs, "abort skips Lua");
    require(wave.op.reply.size() && wave.op.reply.data()[0] == '-', "abort error reply");
    for (unsigned i = 3; i < args.size(); ++i)
        require(local(server, {"GET", args[i]}) == "$3\r\nold\r\n", "abort changes no value");
    wave.retire();
}
void wound_states(Server& server) {
    auto args = script_args(server, 4, "onewave-wound");
    for (unsigned i = 3; i < args.size(); ++i) local(server, {"SET", args[i], "old"});
    ScriptUnit blocker(server, false, 1), older(server, false, 2);
    blocker.claim(1, args[4]);
    require(blocker.place(1), "older blocker owns S2 key");
    blocker.phase().store(TxnPhase::Executing);
    const auto runs = server.script_run_attempts();
    const auto wounds = server.script_onewave_stat(Counter::Wounds);
    Wave victim(server, args);
    auto* previous = victim.state;
    const auto age = previous->group_attempt()->age_ns;
    require(victim.shard(0), "S4 participant read and completed");
    require(!victim.shard(1), "S2 participant waits for older claim");
    const auto polls = server.script_onewave_stat(Counter::WaitPolls);
    require(!victim.shard(1) && server.script_onewave_stat(Counter::WaitPolls) == polls + 1,
            "resumed owner that still waits counts one wait poll");
    auto& store = server.shard(2).store();
    const auto hash = FlatStore::hash_key(slice(args[5]));
    require(store.atomic_script_pin(hash, slice(args[5])), "watermark record pin");
    server.atomic_commit_reserve();
    require(local(server, {"SET", args[5], "newer"}) == "+OK\r\n", "write above held watermark");
    require(!victim.shard(2) && (previous->group_attempt()->arrived[2] & 2u),
            "S3 participant placed but waits for watermark");
    require(!(previous->group_attempt()->arrived[3] & 8u), "S0 participant still queued");
    older.claim(0, args[3]);
    require(older.place(0), "older wounds S4 holder and places in same invocation");
    require(previous->group_attempt()->phase.load() == TxnPhase::Wounded &&
                server.script_onewave_stat(Counter::Wounds) == wounds + 1,
            "one older-unit wound");
    server.atomic_commit_publish();
    store.atomic_script_unpin(hash, slice(args[5]));
    blocker.finish();
    older.finish();
    previous->group_attempt()->retry_after_ns.store(0);
    victim.turn(true);
    require(victim.state != previous && !victim.finals && server.script_run_attempts() == runs,
            "wounded attempt never runs Lua or finalizes before retry");
    require(victim.state->group_attempt()->age_ns == age &&
                victim.state->group_attempt()->attempt == 1,
            "one redispatch inherits age");
    victim.finish();
    require(server.script_run_attempts() == runs + 1, "only retry runs Lua");
    victim.retire();
}
void optimistic_cancel(Server& server) {
    // Production optimistic APPLY must still publish a cancel target. Unlike
    // atomhot's synthetic record this exercises the publication classification.
    auto args = script_args(server, 2, "onewave-optimistic");
    ScatterRun run(server, args);  // forced child preparation selects optimistic path
    run.phase(ScriptPhase::Pin);
    run.state->script_cut = server.atomic_snapshot();
    run.phase(ScriptPhase::Read);
    run.phase(ScriptPhase::Run);
    require(server.script_try_certification(), "optimistic certification");
    run.state->script_certifier = true;
    run.state->script_ticket = server.atomic_commit_reserve();
    run.state->script_ticket_live = true;
    run.phase(ScriptPhase::Validate);
    run.state->script_apply_after_unpin = true;
    run.phase(ScriptPhase::Unpin);
    run.phase(ScriptPhase::Apply);
    ScatterState writer;
    auto& store = server.shard(0).store();
    cancel_applied_scripts(store, FlatStore::hash_key(slice(args[3])), slice(args[3]), &writer);
    require(run.state->aborted.load() && run.state->epoch.load() == kAtomicCancelledEpoch,
            "optimistic undecided record cancelled by scatter writer");
    server.atomic_commit_publish();
    run.state->script_ticket_live = false;
    server.script_finish_certification();
    run.state->script_certifier = false;
}
}
int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.wb_policy = 1;  // State-only schedule: the callback ring is intentionally unopened.
    cfg.databases = 1;
    cfg.shards = 16;
    cfg.even_ifid = 2; cfg.even_ex = 2;
    cfg.key_lb = cfg.client_lb = cfg.flip_auto = 0;
    cfg.save.clear();
    cfg.enable_debug_command = DebugCommandMode::Yes;
    cfg.net_io = NetIoEngine::Epoll;
    cfg.thread_mode = argc > 1 && std::string(argv[1]) == "1s" ? ThreadMode::Fused : ThreadMode::Split;
    cfg.atomic = argc > 2 ? std::atoi(argv[2]) : 1;
    onewave_test_control = argc > 3 ? std::atoi(argv[3]) : 0;
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "serverless setup");
    command_bind_server(&server);
    for (const auto* value : {"0", "1", "2"})
        require(local(server, {"DEBUG", "SCRIPT-ONEWAVE", value})[0] == '-', "removed selector rejected");
    bool notify_pending[kMaxThreads] = {};
    for (unsigned tid = 0; tid < server.nthreads(); ++tid) {
        server.bind_owner_notify_pending(tid, &notify_pending[tid]);
        require(cfg.thread_mode == ThreadMode::Fused ? server.thread(tid).init_task_inbox_local_fused() :
                    server.thread(tid).init_task_inbox_local(server.placement().ifid_threads(), server.placement().ex_threads()), "owner lanes");
    }
    const auto control = onewave_test_control;
    if (control == 2 || control == 3) {
        server.set_atomic_enabled(true);
        blind(server, control == 3);
    }
    else if (control == 4) wound_states(server);
    else if (control == 5) wound_window(server);
    else if (control == 9) abort_after_read(server);
    else if (control == 10) optimistic_cancel(server);
    else {
        conflict_free(server);
        if (!control) {
            // Blind groups are atomic even when the surrounding script fixture uses atomic 0.
            server.set_atomic_enabled(true);
            blind(server, false);
            blind(server, true);
            abort_after_read(server);
            optimistic_cancel(server);
            wound_states(server);
            wound_window(server);
        }
    }
    const auto info = local(server, {"INFO", "stats"});
    const char* fields[] = {"place_invocations", "arrival_parks", "wait_polls", "blind_restarts", "wounds"};
    for (unsigned i = 0; i < static_cast<unsigned>(Counter::Count); ++i)
        require(info.find(std::string("script_onewave_") + fields[i] + ":" +
                    std::to_string(server.script_onewave_stat(static_cast<Counter>(i))) + "\r\n") !=
                    std::string::npos, "INFO exposes exact study counters");
    release_records(server);
    std::puts("PASS scriptonewave");
}
