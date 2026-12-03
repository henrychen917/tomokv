// Production owner/workbench/EXEC paths; no sockets or workers are started.
#define TOMO_SCRIPTLIMIT_UNIT
#include "tests/claimfirst_unit.cc"
#include <unistd.h>

static std::string single_script(Server& server, std::vector<std::string> args) {
    Request request(std::move(args));
    auto& shard = server.shard(sid(server, request.args[3]));
    shard.set_cached_now_ms(now_realtime_ms(), 0);
    request.op.shard = shard.id();
    PlainForeignReadScope scope;
    require(xshard_plain_prepare(server, shard, request.op, 91, scope), "single owner preparation");
    request.op.spec->handler(shard, request.op);
    xshard_plain_finish(shard, scope);
    return request.reply();
}

int main(int argc, char** argv) {
    // Bound serverless fixture failures.
    alarm(8);
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.wb_policy = 1;  // The serverless workbench uses an unopened callback ring.
    cfg.databases = 1;
    cfg.shards = 16;
    cfg.even_ifid = cfg.even_ex = 2;
    cfg.key_lb = cfg.client_lb = cfg.flip_auto = 0;
    cfg.save.clear();
    cfg.net_io = NetIoEngine::Epoll;
    cfg.thread_mode = argc > 1 && std::string(argv[1]) == "1s" ? ThreadMode::Fused : ThreadMode::Split;
    cfg_process_store(cfg, cfg_process_find(Slice("lua-time-limit")), "50");
    require(std::string(cfg_process_value(cfg, cfg_process_find(Slice("busy-reply-threshold")))) == "50",
            "boot aliases share value");
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "serverless setup");
    command_bind_server(&server);
    // Exercise the real CONFIG publication and both names, including disabled values.
    for (const auto& setting : {std::pair{"busy-reply-threshold", "0"},
                                std::pair{"lua-time-limit", "0"},
                                std::pair{"busy-reply-threshold", "50"}}) {
        Request update({"CONFIG", "SET", setting.first, setting.second});
        require(command_validate_config_set(update.op), "runtime limit validates");
        update.op.spec->handler(server.shard(0), update.op);
        require(update.reply().empty(), "CONFIG owner fragment applied");
        for (unsigned tid = 0; tid <= 128; ++tid)
            require(server.script_time_limit(tid) == std::stoll(setting.second),
                    "runtime limit reaches every worker and registration slot");
        for (const char* alias : {"busy-reply-threshold", "lua-time-limit"}) {
            Request get({"CONFIG", "GET", alias});
            get.op.spec->handler(server.shard(0), get.op);
            require(get.reply().ends_with(std::string(setting.second) + "\r\n"),
                    "runtime aliases report the same value");
        }
    }
    for (const char* alias : {"busy-reply-threshold", "lua-time-limit"}) {
        Request invalid({"CONFIG", "SET", alias, "-1"});
        require(!command_validate_config_set(invalid.op), "negative runtime threshold is rejected");
        require(server.script_time_limit(0) == 50, "rejected threshold leaves the value unchanged");
    }
    std::string error;
    require(acl_initialize(server, cfg, error), "ACL");
    for (unsigned tid = 0; tid < server.nthreads(); ++tid)
        require(cfg.thread_mode == ThreadMode::Fused
                    ? server.thread(tid).init_task_inbox_local_fused()
                    : server.thread(tid).init_task_inbox_local(server.placement().ifid_threads(),
                                                               server.placement().ex_threads()), "owner inbox");
    const auto a = key_on(server, 0, "scriptlimit-a"), b = key_on(server, 1, "scriptlimit-b");
    server.set_script_time_limit(5000);
    require(single_script(server, {"EVAL", "local x=0; for i=1,1000000 do x=x+i end; return x", "1", a}) ==
            ":500000500000\r\n", "million-iteration loop completes");
    require(local(server, {"SET", a, "1"}) == "+OK\r\n", "seed GET loop");
    require(single_script(server, {"EVAL", "local x=0; for i=1,100000 do x=x+tonumber(redis.call('GET',KEYS[1])) end; return x", "1", a}) ==
            ":100000\r\n", "100000 nested GETs complete");
    require(single_script(server, {"EVAL", "local t={}; for i=1,100001 do t[i]=i end; return #t", "1", a}) ==
            ":100001\r\n", "large result source allowed");
    server.set_script_time_limit(5000);
    auto large = single_script(server, {"EVAL", "local t={}; for i=1,100001 do t[i]=1 end; return t", "1", a});
    require(large.starts_with("*100001\r\n") && large.size() == 400013, "result exceeds old element cap");
    const auto list = key_on(server, 0, "scriptlimit-list");
    const auto hash = key_on(server, 0, "scriptlimit-hash");
    const auto set = key_on(server, 0, "scriptlimit-set");
    for (unsigned base = 0; base < 100001; base += 256) {
        std::vector<std::string> lp{"RPUSH", list}, sp{"SADD", set}, hp{"HSET", hash};
        for (unsigned i = base; i < base + 256 && i < 100001; ++i) {
            lp.push_back("v"); sp.push_back(std::to_string(i));
            if (i < 50001) { hp.push_back(std::to_string(i)); hp.push_back("v"); }
        }
        require(local(server, std::move(lp)).starts_with(":"), "list seeded");
        require(local(server, std::move(sp)).starts_with(":"), "set seeded");
        if (hp.size() > 2) require(local(server, std::move(hp)).starts_with(":"), "hash seeded");
    }
    require(single_script(server, {"EVAL", "return #redis.call('LRANGE',KEYS[1],0,-1)", "1", list}) ==
            ":100001\r\n", "nested LRANGE exceeds old cap");
    require(single_script(server, {"EVAL", "return #redis.call('HGETALL',KEYS[1])", "1", hash}) ==
            ":100002\r\n", "nested HGETALL exceeds old cap");
    require(single_script(server, {"EVAL", "return #redis.call('SMEMBERS',KEYS[1])", "1", set}) ==
            ":100001\r\n", "nested SMEMBERS exceeds old cap");
    require(single_script(server, {"EVAL", "return redis.call('KEYS','*')", "1", a}).starts_with("-ERR"),
            "KEYS is excluded from scripts independently of reply size");
    std::printf("scriptlimit %s kills=%llu claims=%llu commits=%llu PASS\n",
        cfg.thread_mode == ThreadMode::Fused ? "1s" : "2s",
        (unsigned long long)server.script_kills(),
        (unsigned long long)server.script_claim_first_stat(0),
        (unsigned long long)server.script_claim_first_stat(1));
    release_records(server);
    alarm(0);
}
