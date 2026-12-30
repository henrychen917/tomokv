// The strict coordinator after a conflicting SET between a read's collection and its check: it
// collects every key again (order::LeanOdds), and that collection stands.
#define main survivors_fixture_main
#include "atomic_survivors_unit.cc"
#undef main

int main() {
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.databases = 1;
    cfg.shards = 16;
    cfg.strict_order = true;
    cfg.key_lb = cfg.client_lb = 0;
    cfg.save.clear();
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "in-memory owner setup");
    command_bind_server(&server);
    std::string error;
    require(acl_initialize(server, cfg, error), "ACL");
    for (uint32_t tid = 0; tid < server.nthreads(); ++tid)
        require(server.thread(tid).init_task_inbox_local_fused(), "owner inbox");
    Ring ring;
    const auto a = key_on(server, 0, "capture-first");
    const auto b = key_on(server, 1, "capture-second");
    require(server.worker_of_shard(0) != server.worker_of_shard(1), "two owners");
    require(local(server, {"SET", a, "0"}) == "+OK\r\n" &&
            local(server, {"SET", b, "0"}) == "+OK\r\n", "seed");
    mkopt::LeanRun read(server, {"MGET", a, b});
    read.gather();
    require(read.value(0) == "0" && read.value(1) == "0", "first collection");
    require(local(server, {"SET", a, "1"}) == "+OK\r\n", "conflict between rounds");
    const auto step = strict_lean_round2<false>(server, server.thread(0), ring, *read.state);
    require(step == StrictLeanStep::Waiting, "coordinator detected the conflict");
    std::vector<Task> tasks;
    for (uint32_t tid = 0; tid < server.nthreads(); ++tid)
        server.thread(tid).drain_tasks([&](const Task& task) { tasks.push_back(task); });
    const auto* lean = read.state->strict_lean;
    unsigned regathers = 0;
    for (const auto& task : tasks) {
        auto& shard = server.shard(task.shard);
        shard.set_cached_now_ms(now_realtime_ms());
        if (!lean->wave) ++regathers;
        require(xshard_execute(task, shard, read.request.op, server.worker_of_shard(task.shard)) ==
                    ScatterTaskResult::Complete, "posted owner task completed");
    }
    if (regathers)
        require(regathers == read.state->nsub && read.value(0) == "1" && read.value(1) == "0",
                "the second collection read the new data");
    std::printf("strict lean attempts=%u repeated owner collections=%u\n",
                unsigned(lean->attempt), regathers);
    require(lean->attempt == 2 && regathers == read.state->nsub, "every key is read again, once");
    require(strict_lean_round2<false>(server, server.thread(0), ring, *read.state) ==
                StrictLeanStep::Accept, "the second collection stands");
    // A read is repeated three times at most, and not at all while most attempts fail.
    order::LeanOdds odds;
    require(odds.again(1) && odds.again(3) && !odds.again(4), "the limit");
    unsigned failures = 0;
    while (odds.again(1) && failures < 1000) { odds.note(true); ++failures; }
    require(failures > 30 && failures < 60, "a load where nearly all fail goes to the claims at once");
    unsigned successes = 0;
    while (!odds.again(1) && successes < 1000) { odds.note(false); ++successes; }
    require(successes < 4, "and comes back when they stand again");
    return 0;
}
