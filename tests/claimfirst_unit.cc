// Drive production IO preparation, owner phases, completion and IO retirement without a server.
#define main survivors_unused_main
#include "tests/atomic_survivors_unit.cc"
#undef main

namespace {
void run_script(Server& server, std::vector<std::string> args, bool claims, bool wrote, bool hintable = true, bool timeout = false) {
    Client client{-1};
    client.set_id(901);
    Request request(std::move(args));
    ScatterArenaPool pool;
    ScatterDispatch dispatch;
    const auto runs = server.script_run_attempts();
    const auto retries = server.script_group_occ_retries();
    const auto validations = server.script_validate_owner_tasks();
    const auto starts = server.script_claim_first_stat(0);
    const auto commits = server.script_claim_first_stat(1);
    const auto hints = server.script_claim_first_stat(2);
    require(xshard_prepare(server, request.op, pool, 0, client.id(), dispatch, false, &client) ==
                ScatterPrepare::Ready, "IO prepares two-shard script");
    auto* state = dispatch.state;
    require(state->script_hint_live == hintable,
            "guaranteed readonly calls never record hints");
    require((state->script_phase == ScriptPhase::Place) == claims,
            "unknown/writing script starts with PLACE; readonly hint starts with PIN");
    require(bool(state->group_attempt()) == claims && state->script_slot_live == !claims &&
                state->snapshot_registered == !claims,
            "claim-first has neither optimistic slot nor read cut");
    if (claims) {
        // A deliberately occupied certification flag must not block a claim-first commit.
        require(server.script_try_certification(), "hold certification as a falsifier");
    }
    Ring ring;
    Request reader_key_writer({"SET", request.args[3], "foreign"});
    bool witnessed_read_claim = false;
    std::vector<Task> pending;
    for (unsigned i = 0; i < state->nsub; ++i)
        pending.push_back(Task{&client, 0, state->groups[i].shard, state});
    unsigned finals = 0;
    for (unsigned pass = 0; !finals && pass < 1000; ++pass) {
        for (unsigned tid = 0; tid < server.nthreads(); ++tid)
            server.thread(tid).drain_tasks([&](const Task& task) { pending.push_back(task); });
        std::vector<Task> retry;
        for (const auto& task : pending) {
            auto& shard = server.shard(task.shard);
            auto& owner = server.thread(server.worker_of_shard(task.shard));
            const auto phase = state->script_phase;
            const auto result = xshard_execute(task, shard, request.op, owner.id());
            if (result == ScatterTaskResult::Defer || result == ScatterTaskResult::Retry) {
                retry.push_back(task);
                continue;
            }
            require(result == ScatterTaskResult::Complete, "owner phase completes");
            if (claims && !wrote && phase == ScriptPhase::Place &&
                task.shard == sid(server, request.args[3])) {
                require(!multi_plain_write_ready(shard, reader_key_writer.op),
                        "plain writer waits behind claim on a key the script only reads");
                witnessed_read_claim = true;
            }
            require(!claims || !state->script_certifier, "claim-first never owns certification");
            const auto finished = xshard_complete_impl<false>(server, owner, ring, task, request.op);
            if (finished == ScatterFinish::Final) ++finals;
            else require(finished == ScatterFinish::Waiting, "owner launches next phase");
        }
        pending.swap(retry);
        if (auto* inbox = server.multi_retry_lane(0).head.exchange(nullptr)) {
            require(!inbox->next && inbox == &state->group_attempt()->retry &&
                        state->group_attempt()->script_front_waiting,
                    "one split IO RUN handoff");
            script_front_resume<false>(server, server.thread(0), ring, *state, request.op);
            if (request.op.state.load() == OpState::Done) ++finals;
        }
    }
    require(finals == 1 && pending.empty() && !state->aborted.load(), "script commits once");
    require(state->script_has_writes == wrote, "completed write classification");
    if (claims && !wrote)
        require(witnessed_read_claim && multi_plain_write_ready(
                    server.shard(sid(server, request.args[3])), reader_key_writer.op),
                "read-only key claim releases at decision");
    require(server.script_run_attempts() == runs + 1 &&
                server.script_group_occ_retries() == retries, "one Lua run and no OCC retries");
    if (claims) {
        require(server.script_validate_owner_tasks() == validations && !state->script_pins_live &&
                    !state->script_ticket_live && !state->script_certifier,
                "claim-first avoids validation, pins and long-lived tickets");
        require(!server.script_try_certification(), "unrelated certification remains held");
        server.script_finish_certification();
    }
    if (timeout) require(request.reply().starts_with("-ERR Script killed") &&
                         request.reply().find("Script killed by user with SCRIPT KILL...") != std::string::npos,
                         "cross-shard script returns killed error");
    request.op.attach_scatter_state(state);
    client.atomic_group_started();
    xshard_retire(server, server.thread(0), ring, client, request.op, pool, 0,
                   nullptr, nullptr, nullptr);
    require(server.script_claim_first_stat(0) == starts + unsigned(claims) &&
                server.script_claim_first_stat(1) == commits + unsigned(claims) &&
                server.script_claim_first_stat(2) == hints + unsigned(!claims && hintable),
            "distinct starts, retired commits and hint counters");
    release_records(server);
    pool.reap_deferred();
}
}
#ifndef TOMO_SCRIPTLIMIT_UNIT
int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.databases = 1;
    cfg.shards = 16;
    cfg.even_ifid = 2;
    cfg.even_ex = 2;
    cfg.key_lb = cfg.client_lb = cfg.flip_auto = 0;
    cfg.save.clear();
    cfg.net_io = NetIoEngine::Epoll;
    cfg.enable_debug_command = DebugCommandMode::Yes;
    cfg.thread_mode = argc > 1 && std::string(argv[1]) == "1s" ? ThreadMode::Fused : ThreadMode::Split;
    cfg.atomic = argc > 2 ? std::atoi(argv[2]) : 0;
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "serverless owners");
    command_bind_server(&server);
    for (unsigned tid = 0; tid < server.nthreads(); ++tid)
        require(cfg.thread_mode == ThreadMode::Fused
                    ? server.thread(tid).init_task_inbox_local_fused()
                    : server.thread(tid).init_task_inbox_local(server.placement().ifid_threads(),
                                                               server.placement().ex_threads()),
                "production owner inbox initialized");
    const auto a = key_on(server, 0, "claimfirst-a"), b = key_on(server, 1, "claimfirst-b");
    const std::string body = "if ARGV[1]=='write' then redis.call('SET',KEYS[1],'A'); "
                             "redis.call('SET',KEYS[2],'B') end; return 7";
    run_script(server, {"EVAL", body, "2", a, b, "read"}, true, false);
    Request eval({"EVAL", body, "2", a, b});
    uint32_t first, count;
    ScriptRouteMetadata metadata;
    require(command_validate_script_route(eval.op, first, count, &metadata), "cached EVAL identity");
    const auto identity = script_hint_identity(Slice(metadata.eval_digest, 16));
    require(metadata.can_write, "route returns cached write capability");
    const auto loaded = local(server, {"SCRIPT", "LOAD", body});
    const auto digest = loaded.substr(5, 40);
    require(identity == script_hint_identity(Slice(digest)), "EVAL and EVALSHA identity equality");
    auto upper = digest;
    for (char& ch : upper) if (ch >= 'a' && ch <= 'f') ch -= 'a' - 'A';
    require(identity == script_hint_identity(Slice(upper)), "uppercase digest identity equality");
    Request sha_route({"EVALSHA", upper, "2", a, b});
    ScriptRouteMetadata sha_metadata;
    require(command_validate_script_route(sha_route.op, first, count, &sha_metadata) &&
                sha_metadata.can_write, "digest validation also returns write capability");
    Request local_route({"EVAL", body, "1", a});
    ScriptRouteMetadata local_metadata;
    require(command_validate_script_route(local_route.op, first, count, &local_metadata) &&
                !local_metadata.can_write && local_metadata.eval_digest[0] == 0,
            "single-key validation leaves dispatch metadata untouched");
    run_script(server, {"EVALSHA", upper, "2", a, b, "read"}, false, false);
    run_script(server, {"EVAL", body, "2", a, b, "write"}, false, true);
    run_script(server, {"EVAL", body, "2", a, b, "write"}, true, true);
    require(local(server, {"GET", a}) == "$1\r\nA\r\n" &&
                local(server, {"GET", b}) == "$1\r\nB\r\n", "both script writes visible");
    const std::string ro = "return redis.call('GET',KEYS[1])";
    run_script(server, {"EVAL_RO", ro, "2", a, b}, false, false, false);
    run_script(server, {"EVAL_RO", ro, "2", a, b}, false, false, false);
    const auto ro_loaded = local(server, {"SCRIPT", "LOAD", ro});
    run_script(server, {"EVALSHA_RO", ro_loaded.substr(5, 40), "2", a, b}, false, false, false);
    const std::string declared_ro = "#!lua flags=no-writes\n" + ro;
    run_script(server, {"EVAL", declared_ro, "2", a, b}, false, false, false);
    const auto declared_loaded = local(server, {"SCRIPT", "LOAD", declared_ro});
    run_script(server, {"EVALSHA", declared_loaded.substr(5, 40), "2", a, b}, false, false, false);
    require(local(server, {"FUNCTION", "LOAD", "#!lua name=cfro\n"
        "redis.register_function{function_name='cfro',callback=function(keys,args) "
        "return 7 end,flags={'no-writes'}}"}) == "$4\r\ncfro\r\n", "load readonly function");
    run_script(server, {"FCALL_RO", "cfro", "2", a, b}, false, false, false);
    run_script(server, {"FCALL", "cfro", "2", a, b}, false, false, false);
    require(local(server, {"FUNCTION", "LOAD", "#!lua name=claimfirst\n"
        "redis.register_function('claimfirst',function(keys,args) "
        "if args[1]=='write' then redis.call('SET',keys[1],'A') end; return 7 end)"})
        == "$10\r\nclaimfirst\r\n", "load function");
    run_script(server, {"FCALL", "claimfirst", "2", a, b, "read"}, true, false);
    run_script(server, {"FCALL", "claimfirst", "2", a, b, "read"}, false, false);
    run_script(server, {"FCALL", "claimfirst", "2", a, b, "write"}, false, true);
    run_script(server, {"FCALL", "claimfirst", "2", a, b, "write"}, true, true);
    std::puts("claim-first dispatch, one Lua run, certification exclusion, readonly hints and correction PASS");
}

#endif
