// Real IO preparation and bounded owner schedules; no workers or sockets.
static int exec_onewave_control = 0;
#define TOMO_EXECONEWAVE_TEST(n) (exec_onewave_control == (n))
#define main execonewave_survivors_main
#include "tests/atomic_survivors_unit.cc"
#undef main

namespace {
using EC = Server::ExecOnewaveCounter;
struct ExecWave {
    Server& server;
    Client client{-1};
    MultiExecState* state = nullptr;
    std::vector<bool> done;
    unsigned invocations = 0;
    ExecWave(Server& s, const std::vector<std::vector<std::string>>& commands,
             const std::string& watch = {}) : server(s) {
        client.set_id(981);
        if (!watch.empty()) require(multi_io(s, client, {"WATCH", watch}) == "+OK\r\n", "WATCH setup");
        require(multi_io(s, client, {"MULTI"}) == "+OK\r\n", "MULTI setup");
        for (const auto& command : commands)
            require(multi_io(s, client, command) == "+QUEUED\r\n", "queue command");
        Request request({"EXEC"});
        require(multi_handle_io(s, client, request.op, 0, state) == MultiIoAction::Dispatch && state,
                "prepare EXEC");
        state->now_cut_ms = now_realtime_ms();
        state->exec_op_id = 0;
        for (auto& command : state->commands)
            if (command->scatter) command->scatter->now_cut_ms = state->now_cut_ms;
        initialize_multi_owner_record_refs(*state);
        // The real IO dispatch opens the apply window after preparation.
        server.atomic_apply_open(0, state->apply_open);
        multi_dispatch_started(client, state);
        require(state->apply_open.load(), "preparation opened apply window");
        auto* carrier = client.rob().acquire();
        require(carrier, "carrier exists");
        carrier->spec = request.op.spec;
        done.resize(state->shards.size());
    }
    MultiTaskResult step(unsigned sid) {
        auto it = std::find(state->shards.begin(), state->shards.end(), sid);
        require(it != state->shards.end(), "participant exists");
        auto index = it - state->shards.begin();
        require(!done[index], "participant still has task");
        ++invocations;
        auto result = multi_execute_task(server, multi_make_task(&client, 0, sid, state),
                                        server.shard(sid), server.worker_of_shard(sid), 0, nullptr);
        if (!multi_task_retry(result)) done[index] = true;
        return result;
    }
    void finish() {
        for (unsigned pass = 0; pass < 16 && !std::all_of(done.begin(), done.end(), [](bool x){return x;}); ++pass)
            for (unsigned i = 0; i < done.size(); ++i) if (!done[i]) step(state->shards[i]);
        require(std::all_of(done.begin(), done.end(), [](bool x){return x;}), "bounded EXEC drain");
        require(!state->tasks_pending.load() && !state->apply_open.load(), "task and apply credits drained");
    }
    std::string reply() {
        Request result({"EXEC"});
        set_state_reply(*state, result.op);
        return result.reply();
    }
    void retry() {
        auto* node = server.multi_retry_lane(0).head.exchange(nullptr);
        require(node == &state->retry && !node->next, "exactly one retry handoff");
        auto* next = multi_rebuild_attempt(*state);
        require(next &&
                    next->decision.age_ns == state->decision.age_ns && next->attempt == state->attempt + 1,
                "retry inherits age");
        next->admitted = state->admitted;
        next->admission_generation = state->admission_generation;
        state->admitted = false;
        next->now_cut_ms = now_realtime_ms();
        release_records(server);
        destroy_multi_state(state);
        state = next;
        multi_dispatch_started(client, state);
        server.atomic_apply_open(0, state->apply_open);
        done.assign(state->shards.size(), false);
    }
    void retire(bool drained = true) {
        require(!state->watch_refs.load(), "no claim or WATCH refs remain");
        release_records(server);
        destroy_multi_state(state);
        state = nullptr;
        if (!drained) return;
        require(!server.atomic_inflight() && !server.atomic_apply_inflight(), "all admission credits released");
        for (unsigned sid = 0; sid < server.nshards(); ++sid)
            require(!server.shard(sid).has_watches() && !server.shard(sid).store().atomic_pending_entries(),
                    "no claims or records remain");
    }
};
std::vector<std::vector<std::string>> sets(Server& s, unsigned n, const char* prefix) {
    std::vector<std::vector<std::string>> commands;
    for (unsigned i = 0; i < n; ++i) commands.push_back({"SET", key_on(s, i, prefix), "new"});
    return commands;
}
void conflict_free(Server& s, bool checked = false) {
    const auto before = s.exec_onewave_stat(EC::Invocations);
    ExecWave wave(s, sets(s, 8, "exec-onewave-free"));
    if (checked) {
        Client prefix{-1};
        Op* older = prefix.rob().acquire();
        require(older, "prefix entry");
        prefix.rob().publish();
        require(!multi_first_visit(*wave.state, prefix), "unfinished prefix needs arrival");
        older->state.store(OpState::AofWait, std::memory_order_release);
        require(multi_first_visit(*wave.state, prefix), "a durability wait has finished applying");
        wave.state->first_visit = multi_first_visit(*wave.state, wave.client);
        require(wave.state->first_visit, "an empty prefix can place immediately");
    }
    const auto first = wave.step(0);
    const bool fused = checked || kExecFusedOnewave;
    if (!fused) {
        require(multi_task_retry(first) && !wave.state->watch_shard_done[wave.state->slot(0)] &&
                    wave.state->watch_arrived.load() == 1, "split first invocation waits for arrival");
        for (unsigned sid = 1; sid < 8; ++sid) wave.step(sid);
        require(!wave.state->watch_phase_done.load() && wave.state->watch_pending.load() == 7,
                "split last arrival places only itself");
        for (unsigned sid = 0; sid < 7; ++sid) wave.step(sid);
        wave.step(7);  // join the earlier placer before revisiting the final placer
    } else {
    require(multi_task_retry(first) && wave.state->watch_shard_done[wave.state->slot(0)],
            "first invocation places without arrival park");
    require(!wave.state->watch_phase_done.load() && !wave.state->shard_cursors[wave.state->slot(0)],
            "queued commands still await placement barrier");
    for (unsigned sid = 1; sid < 8; ++sid) wave.step(sid);
    require(wave.state->watch_phase_done.load(), "last first invocation opens placement barrier");
    }
    // P first calls, P-1 calls execute/join, P-1 calls retire after decision.
    wave.finish();
    require(wave.invocations == (fused ? 22u : 29u) &&
                s.exec_onewave_stat(EC::Invocations) == before + (fused ? 22u : 0u),
            "eight-participant EXEC uses fused 3P-2 or split 4P-3 invocations");
    require(wave.reply() == "*8\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n+OK\r\n", "eight SET reply");
    wave.retire();
}
void blind(Server& s, bool completing, bool wound = false) {
    auto commands = sets(s, 2, completing ? "exec-completing" : "exec-crossing");
    const auto& a = commands[0][1]; const auto& b = commands[1][1];
    const auto extra = key_on(s, 2, "exec-blind-extra");
    const auto restarts = s.exec_onewave_stat(EC::BlindRestarts);
    std::unique_ptr<ExecWave> wounder;
    if (wound) wounder = std::make_unique<ExecWave>(s, std::vector<std::vector<std::string>>{{"SET", a, "older"}});
    ExecWave wave(s, commands);
    wave.state->first_visit = multi_first_visit(*wave.state, wave.client);
    // Use the production blind install and completion, keeping the commit batch queued.
    {
        ScatterRun group(s, {"MSET", completing ? extra : a, "G", b, "G"}, false);
        // Commit flushing resolves the public Op through the client ROB, just as
        // normal dispatch does; ScatterRun's request alone is not that carrier.
        auto* group_carrier = group.client.rob().acquire();
        require(group_carrier, "blind public carrier");
        group_carrier->reset();
        for (const auto& arg : group.request.args)
            require(group_carrier->push_arg(slice(arg)), "blind carrier arguments");
        group_carrier->spec = group.request.op.spec;
        group_carrier->attach_scatter_state(group.state);
        group.client.rob().publish();
        auto fragment = [&](unsigned sid) {
            Task task{&group.client, 0, int32_t(sid), group.state};
            require(xshard_execute(task, s.shard(sid), group.request.op, s.worker_of_shard(sid)) ==
                        ScatterTaskResult::Complete, "blind fragment executes");
            Ring ring;
            const auto result = xshard_complete_impl<false>(s, s.thread(s.worker_of_shard(sid)), ring, task, group.request.op);
            if (result == ScatterFinish::CommitQueued) xshard_queue_commit(s, s.thread(s.worker_of_shard(sid)), task);
            else require(result == ScatterFinish::Waiting, "blind waits for fragments");
        };
        fragment(1);
        wave.step(0);
        require(wave.state->watch_shard_done[wave.state->slot(0)], "EXEC holds first claim");
        if (completing) fragment(2);
        wave.step(1);
        if (completing) {
            require(!wave.state->watch_shard_done[wave.state->slot(1)] && !wave.state->decision.aborted.load(),
                    "Completing group is waited for before placement");
            require(s.exec_onewave_stat(EC::BlindRestarts) == restarts, "Completing never restarts");
        } else {
            require(wave.state->decision.phase.load() == TxnPhase::Wounded &&
                        s.exec_onewave_stat(EC::BlindRestarts) == restarts + 1, "Crossing causes one restart");
            fragment(0);
        }
        if (wounder) {
            const auto wounds = s.exec_onewave_stat(EC::Wounds);
            wounder->step(0);
            require(wave.state->decision.phase.load() == TxnPhase::Wounded &&
                        s.exec_onewave_stat(EC::Wounds) == wounds + 1,
                    "older wounds EXEC with a Completing waiter");
            wounder->finish();
        }
        Ring ring;
        xshard_flush_commits(s, s.thread(s.worker_of_shard(completing ? 2 : 0)), ring, nullptr, [](void*, Client*){});
        require(group.state->epoch.load() && !group.state->pending.load(), "blind decides without EXEC progress");
        wave.finish();
        if (!completing || wounder) {
            wave.retry();
            require(!multi_first_visit(*wave.state, wave.client), "a retry keeps arrival");
            wave.finish();
        }
        require(wave.state->decision.epoch.load() != kAtomicCancelledEpoch, "retry or waited EXEC commits");
    } // Retire the blind group's admission and records before the drained assertion.
    if (wounder) wounder->retire(false);
    wave.retire();
}
void wounds(Server& s) {
    auto commands = sets(s, 3, "exec-wound");
    ExecWave older(s, {{"SET", commands[0][1], "older"}});
    Client blocker_client{-1};
    blocker_client.set_id(982);
    auto* blocker = fixture_allocate_state(s, blocker_client, 0, MultiStateKind::Execute);
    require(blocker, "blocker state");
    blocker->decision.age_ns = 1;
    txn_add_claim(blocker->claims[1], slice(commands[1][1]), TxnClaimMode::Write);
    Shard::WatchReservation held{blocker, &blocker->decision.epoch, &blocker->decision.aborted,
                                &blocker->watch_refs, &blocker_client, 0, false, true};
    held.unit_kind = 1;
    require(s.shard(1).watch_place_unit(blocker->claims[1], held), "older blocker places");
    blocker->decision.phase.store(TxnPhase::Executing);
    ExecWave victim(s, commands);
    const auto wounds = s.exec_onewave_stat(EC::Wounds);
    victim.step(0);  // placed and awaiting peers
    require(victim.state->watch_shard_done[victim.state->slot(0)], "victim partially placed");
    victim.step(1);
    require(!victim.state->watch_shard_done[victim.state->slot(1)] &&
                victim.state->claims[victim.state->slot(1)][0].waiter.waiting,
                "victim has an older-claim waiter and an uninvoked participant");
    older.step(0);
    require(victim.state->decision.phase.load() == TxnPhase::Wounded &&
                s.exec_onewave_stat(EC::Wounds) == wounds + 1, "older wounds partially placed EXEC");
    older.finish();
    victim.finish(); // queued participants have not placed; placed participant must drain too
    blocker->decision.epoch.store(s.atomic_commit());
    s.shard(1).watch_finish_unit(blocker->claims[1], blocker);
    destroy_multi_state(blocker);
    victim.retry();
    victim.finish();
    older.retire(false);
    victim.retire();
}
void error_and_ownwrites(Server& s) {
    const auto a = key_on(s, 0, "exec-own"), b = key_on(s, 1, "exec-own");
    ExecWave wave(s, {{"SET", a, "new"}, {"LPUSH", a, "x"}, {"GET", a}, {"SET", b, "new"}});
    wave.finish();
    const auto reply = wave.reply();
    require(!wave.state->decision.aborted.load() && reply.starts_with("*4\r\n+OK\r\n-WRONGTYPE ") &&
                reply.ends_with("$3\r\nnew\r\n+OK\r\n"),
                "command error preserves other writes and read-your-own-writes");
    require(local(s, {"GET", a}) == "$3\r\nnew\r\n" &&
                local(s, {"GET", b}) == "$3\r\nnew\r\n", "both writes commit around command error");
    wave.retire();
}
void failure(Server& s, bool watch, bool oom) {
    auto commands = sets(s, 2, watch ? "exec-watch-failure" : "exec-abort");
    ExecWave wave(s, commands, watch ? commands[1][1] : "");
    wave.step(0);
    require(wave.state->watch_shard_done[wave.state->slot(0)], "first participant placed before failure");
    if (watch) local(s, {"SET", commands[1][1], "foreign"});
    else if (oom) { fail_new_after = 0; allocation_failed = false; }
    else wave.state->decision.aborted.store(true);
    wave.step(1);
    fail_new_after = -1;
    if (oom) require(allocation_failed, "placement allocation failed");
    wave.finish();
    require(wave.state->decision.aborted.load(), "failure aborts transaction");
    if (watch) require(wave.reply() == "*-1\r\n", "WATCH failure has null reply");
    require(local(s, {"GET", commands[0][1]}) == "$-1\r\n", "partial placement writes nothing");
    wave.retire();
}
}
#ifndef TOMO_EXECONEWAVE_FIXTURE
int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.databases = 1; cfg.shards = 16;
    cfg.thread_mode = argc > 1 && std::string(argv[1]) == "2s" ? ThreadMode::Fused : ThreadMode::Fused;
    cfg.atomic = argc > 2 ? std::atoi(argv[2]) : 1;
    cfg.enable_debug_command = DebugCommandMode::Yes;
    cfg.net_io = NetIoEngine::Epoll;
    cfg.key_lb = cfg.client_lb = 0; cfg.save.clear();
    exec_onewave_control = argc > 3 ? std::atoi(argv[3]) : 0;
    Server s;
    require(s.prepare_boot(cfg) && s.init(cfg), "serverless topology");
    command_bind_server(&s);
    std::string acl_error;
    require(acl_initialize(s, cfg, acl_error), "default ACL setup");
    const std::string word = "EXEC-ONEWAVE", unknown = "NO-SUCH-WORD";  // the reply names it
    for (const auto& value : {"0", "1", "2"}) {
        auto reply = local(s, {"DEBUG", unknown, value});
        if (const auto at = reply.find(unknown); at != std::string::npos) reply.replace(at, unknown.size(), word);
        require(local(s, {"DEBUG", word, value}) == reply, "removed word uses unknown subcommand response");
    }
    require(local(s, {"DEBUG", "EXEC-ONEWAVE", "1"}).starts_with("-ERR"), "removed selector refused");
    // Allow the interleaved groups of the blind and wound schedules in one batch.
    s.thread(0).atomic_admission_state().visit = atomic_window::Visit::Open;
    if (exec_onewave_control == 2) { s.set_atomic_enabled(true); blind(s, false); }
    else if (exec_onewave_control == 3) { s.set_atomic_enabled(true); blind(s, true); }
    else if (exec_onewave_control == 4) wounds(s);
    else {
        conflict_free(s);
        if (!exec_onewave_control && s.thread_mode() == ThreadMode::Fused) {
            conflict_free(s, true);
            s.set_atomic_enabled(true);
            blind(s, false); blind(s, true); blind(s, true, true);
            s.set_atomic_enabled(cfg.atomic);
            if (kExecFusedOnewave) {
                wounds(s);
                failure(s, true, false); failure(s, false, false); failure(s, false, true);
            }
            error_and_ownwrites(s);
            rename(s, false); rename(s, true);
        }
    }
    auto info = local(s, {"INFO", "stats"});
    const char* fields[] = {"invocations", "blind_restarts", "wounds"};
    for (unsigned i = 0; i < 3; ++i)
        require(info.find(std::string("exec_onewave_") + fields[i] + ":" +
                    std::to_string(s.exec_onewave_stat(static_cast<EC>(i))) + "\r\n") != std::string::npos,
                "INFO reports exact counters");
    std::puts("PASS execonewave");
}
#endif
