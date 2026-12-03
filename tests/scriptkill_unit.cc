// Production owner/workbench/EXEC paths; no sockets or workers are started.
#define TOMO_SCRIPTLIMIT_UNIT
#include "tests/claimfirst_unit.cc"
#include <unistd.h>
#include <thread>
#include <sys/wait.h>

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
    // Also bounds the no-clock negative control's deliberate infinite loop.
    alarm(15);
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
    // First case must also fail with the revision-1 root-state inference restored.
    require(local(server, {"FUNCTION", "LOAD", "#!lua name=hookroot\nlocal n=0; for i=1,10000 do n=n+i end; redis.register_function{function_name='hookroot',flags={'no-writes'},callback=function(keys,args) local n=0; for i=1,10000 do n=n+i end; return n end}"}).starts_with("$"), "long registration body");
    for (const char* verb : {"FCALL", "FCALL_RO"}) {
        require(single_script(server, {verb, "hookroot", "1", a}) == ":50005000\r\n" &&
                    server.script_running_count() == 0, "long function returns and clears actual root");
    }
    require(local(server, {"SET", a, "1"}) == "+OK\r\n", "function GET seed");
    require(local(server, {"FUNCTION", "LOAD", "#!lua name=hookcall\nlocal co; redis.register_function{function_name='hookcall',flags={'no-writes'},callback=function(keys,args) if args[1]=='co' then if not co then co=coroutine.create(function(keys) while true do local n=0; for i=1,10000 do n=n+i end; coroutine.yield(redis.call('GET',keys[1])) end end) end; local ok,v=coroutine.resume(co,keys); if not ok then error(v) end; return v end; local n=0; for i=1,10000 do n=n+i end; return redis.call('GET',keys[1]) end}"}).starts_with("$"), "function with retained coroutine loaded");
    for (const char* mode : {"direct", "co", "co"})
        require(single_script(server, {"FCALL_RO", "hookcall", "1", a, mode}) == "$1\r\n1\r\n" &&
                    server.script_running_count() == 0, "function native call after hook including retained coroutine");

    require(single_script(server, {"EVAL", "local x=0; for i=1,1000000 do x=x+i end; return x", "1", a}) ==
            ":500000500000\r\n", "million-iteration loop completes");
    require(local(server, {"SET", a, "1"}) == "+OK\r\n", "seed GET loop");
    require(single_script(server, {"EVAL", "local x=0; for i=1,100000 do x=x+tonumber(redis.call('GET',KEYS[1])) end; return x", "1", a}) ==
            ":100000\r\n", "100000 nested GETs complete");
    require(server.script_kill() == 0, "idle kill is NOTBUSY");
    auto killer = [&](unsigned candidates, const char* verb, bool written, unsigned worker = 129) {
        return std::thread([&, candidates, verb, written, worker] {
            const auto deadline = now_ns() + 3000000000ULL;
            while (server.script_busy_count(worker) < candidates && now_ns() < deadline)
                std::this_thread::yield();
            require(server.script_busy_count(worker) >= candidates, "script reaches busy threshold");
            Request request({verb, "KILL"});
            request.op.spec->handler(server.shard(0), request.op);
            require(written ? request.reply().starts_with("-UNKILLABLE Sorry the script already executed write")
                            : request.reply() == "+OK\r\n", "killer Redis reply");
        });
    };
    for (int limit : {0, -1}) {
        server.set_script_time_limit(limit);
        auto control = std::thread([&] {
            const auto deadline = now_ns() + 3000000000ULL;
            while (!server.script_running_count() && now_ns() < deadline) std::this_thread::yield();
            require(server.script_running_count() == 1, "disabled-threshold script running");
            Request request({"SCRIPT", "KILL"});
            request.op.spec->handler(server.shard(0), request.op);
            require(request.reply() == "-NOTBUSY No scripts in execution right now.\r\n",
                    "nonpositive threshold is NOTBUSY");
        });
        require(single_script(server, {"EVAL", "local x=0; for i=1,1000000 do x=x+i end; return x", "1", a}) ==
                ":500000500000\r\n", "nonpositive threshold completes");
        control.join();
    }
    server.set_script_time_limit(1000000);
    auto young = std::thread([&] {
        const auto deadline = now_ns() + 3000000000ULL;
        while (!server.script_running_count() && now_ns() < deadline) std::this_thread::yield();
        require(server.script_running_count() == 1, "young script published");
        Request request({"SCRIPT", "KILL"});
        request.op.spec->handler(server.shard(0), request.op);
        require(request.reply() == "-NOTBUSY No scripts in execution right now.\r\n",
                "running but below threshold is NOTBUSY");
    });
    require(single_script(server, {"EVAL", "local n=0; for i=1,1000000 do n=n+i end; return n", "1", a}) ==
                ":500000500000\r\n", "young body finishes normally");
    young.join();
    require(server.script_running_count() == 0, "normal return hook clears publication");
    require(single_script(server, {"EVAL", "local co=coroutine.create(function() local n=0; for i=1,1000000 do n=n+i end; return n end); local ok,n=coroutine.resume(co); return n", "1", a}) ==
                ":500000500000\r\n" && server.script_running_count() == 0,
            "first hook in coroutine still clears at the short root's return");
    require(single_script(server, {"EVAL", "local n=0; for i=1,1000000 do n=n+i end; error('expected')", "1", a}).find("expected") != std::string::npos &&
                server.script_running_count() == 0, "ordinary long-script error clears publication");
    require(single_script(server, {"EVAL", "local function f() local n=0; for i=1,1000000 do n=n+i end; return n end; return f()", "1", a}) ==
                ":500000500000\r\n" && server.script_running_count() == 0,
            "tail-called root clears publication at final tail return");
    server.set_script_time_limit(50);
    const std::string spin = "while true do end";
    auto before = server.script_kills();
    for (const char* verb : {"EVAL", "EVALSHA"}) {
        std::string source = spin;
        if (std::string(verb) == "EVALSHA") {
            Request load({"SCRIPT", "LOAD", spin});
            load.op.spec->handler(server.shard(0), load.op);
            source = load.reply().substr(5, 40);
        }
        auto kill = killer(1, "SCRIPT", false);
        const auto reply = single_script(server, {verb, source, "1", a});
        kill.join();
        require(reply.starts_with("-ERR Script killed by user with SCRIPT KILL... script: ") &&
                    reply.ends_with(", on @user_script:1.\r\n"), "Redis killed caller error shape");
    }
    for (const char* body : {
            "pcall(function() while true do end end); redis.call('SET',KEYS[1],'bad'); return 7",
            "return xpcall(function() error('x') end,function(e) while true do end end)",
            "local co=coroutine.create(function() while true do end end); return coroutine.resume(co)"}) {
        auto protected_kill = killer(1, "SCRIPT", false);
        require(single_script(server, {"EVAL", body, "1", a}).starts_with("-ERR Script killed"),
                "protected calls, error handlers and coroutines cannot swallow KILL");
        protected_kill.join();
        require(local(server, {"GET", a}) == "$1\r\n1\r\n", "caught kill cannot execute later write");
    }
    auto& limited = server.shard(sid(server, a)).store();
    require(limited.configure_maxmemory(true, 1, MaxmemoryPolicy::NoEviction, 5), "arm OOM admission");
    auto oom_kill = killer(1, "SCRIPT", false);
    require(single_script(server, {"EVAL", "local n=0; for i=1,100000 do n=n+i end; local e=redis.pcall('SET',KEYS[1],'bad'); if not e.err or not string.find(e.err,'OOM') then error('expected OOM') end; while true do end", "1", a}).starts_with("-ERR Script killed"),
            "write rejected at admission leaves activation killable");
    oom_kill.join();
    require(limited.configure_maxmemory(false, 0, MaxmemoryPolicy::NoEviction, 5), "restore unlimited admission");
    require(local(server, {"GET", a}) == "$1\r\n1\r\n", "OOM write applied nothing");
    require(local(server, {"FUNCTION", "LOAD", "#!lua name=killunit\nredis.register_function('killunit',function() while true do end end)"}).starts_with("$"), "function loaded");
    // Redis scriptKill (verified live on 7.4.10): the other kind's KILL answers BUSY naming the
    // right one and kills nothing; the right one then kills. Each body still ends killed once.
    auto wrong_then_right = [&](const char* wrong, const char* busy, const char* right) {
        return std::thread([&, wrong, busy, right] {
            const auto deadline = now_ns() + 3000000000ULL;
            while (server.script_busy_count() < 1 && now_ns() < deadline) std::this_thread::yield();
            require(server.script_busy_count() >= 1, "script reaches busy threshold");
            Request refused({wrong, "KILL"});
            refused.op.spec->handler(server.shard(0), refused.op);
            require(refused.reply() == std::string("-") + busy + "\r\n", "other kind's KILL answers BUSY");
            Request accepted({right, "KILL"});
            accepted.op.spec->handler(server.shard(0), accepted.op);
            require(accepted.reply() == "+OK\r\n", "matching KILL accepted");
        });
    };
    for (const char* name : {"FUNCTION", "SCRIPT"}) {
        auto kill = std::string(name) == "FUNCTION" ? killer(1, name, false)
                                                    : wrong_then_right("SCRIPT", kScriptBusyFunction, "FUNCTION");
        const auto function_reply = single_script(server, {"FCALL", "killunit", "1", a});
        kill.join();
        require(function_reply.starts_with("-ERR Script killed by user with SCRIPT KILL... script: killunit,"), "FCALL killed error");
    }
    for (bool claims : {true, false}) {
        // Warm the source's readonly hint before exercising optimistic RUN.
        const std::string cross = std::string("if ARGV[1]=='spin' then while true do end end; return 7") +
            (claims ? " -- claim" : " -- optimistic");
        if (!claims) run_script(server, {"EVAL", cross, "2", a, b, "warm"}, true, false);
        const bool split = cfg.thread_mode == ThreadMode::Split;
        if (split) script_bind_worker(0); // emulate the real connection worker lifetime binding
        auto cross_kill = killer(1, "SCRIPT", false, split ? 0 : 129);
        run_script(server, {"EVAL", cross, "2", a, b, "spin"}, claims, false, true, true);
        cross_kill.join();
        if (split) script_bind_worker(128);
        require(local(server, {"SET", a, "released"}) == "+OK\r\n" &&
                    local(server, {"SET", b, "released"}) == "+OK\r\n", "killed claims released");
    }
    require(server.script_kills() == before + 10, "ten caller kills counted");
    auto refusal = killer(1, "SCRIPT", true);
    require(single_script(server, {"EVAL", "local x=0; for i=1,100000 do x=x+i end; redis.call('SET',KEYS[1],'kept'); for i=1,50000000 do x=x+i end; return 7", "1", a}) ==
                ":7\r\n", "written script survives KILL and finishes naturally");
    refusal.join();
    require(server.script_kill_refused_written() == 1 &&
                local(server, {"GET", a}) == "$4\r\nkept\r\n", "refusal counted and write retained");
    require(server.script_kill() == 0, "finished activation unpublishes");
    for (bool claims : {true, false}) {
        const std::string cross = std::string("if ARGV[1]=='write' then redis.call('SET',KEYS[1],'staged'); local n=0; for i=1,50000000 do n=n+i end end; return 7") +
            (claims ? " -- written claim" : " -- written optimistic");
        if (!claims) run_script(server, {"EVAL", cross, "2", a, b, "warm"}, true, false);
        const bool split = cfg.thread_mode == ThreadMode::Split;
        if (split) script_bind_worker(0);
        auto written_kill = killer(1, "SCRIPT", true, split ? 0 : 129);
        run_script(server, {"EVAL", cross, "2", a, b, "write"}, claims, true);
        written_kill.join();
        if (split) script_bind_worker(128);
        require(local(server, {"GET", a}) == "$6\r\nstaged\r\n",
                "refused staged write applies after natural completion");
    }
    require(server.script_kill_refused_written() == 3, "claim-first and optimistic write CALLs refuse kills");
    auto writer = std::thread([&] {
        require(single_script(server, {"EVAL", "redis.call('SET',KEYS[1],'mixed'); local n=0; for i=1,50000000 do n=n+i end; return 7", "1", b}) ==
                    ":7\r\n", "mixed written activation keeps running");
    });
    auto mixed = killer(2, "SCRIPT", false);
    require(single_script(server, {"EVAL", spin, "1", a}).starts_with("-ERR Script killed"),
            "mixed unwritten activation killed");
    mixed.join();
    writer.join();
    require(server.script_kills() == before + 11 && server.script_kill_refused_written() == 4,
            "mixed request counts kill and refusal separately");
    require(server.script_busy_count() == 0 && server.script_kill() == 0,
            "all activations released");
    const auto child = fork();
    require(child >= 0, "fork serverless shutdown witness");
    if (child == 0) {
        alarm(3);
        std::thread unkillable([&] {
            require(single_script(server, {"EVAL", "redis.call('SET',KEYS[1],'written'); while true do end", "1", a}).starts_with("-ERR Script killed"),
                    "terminal shutdown unwinds even a written body");
        });
        while (!server.script_busy_count()) std::this_thread::yield();
        Request shutdown({"SHUTDOWN", "NOSAVE"});
        shutdown.op.spec->handler(server.shard(0), shutdown.op);
        unkillable.join(); // the real process supervisor also joins physical workers
        require(server.script_kills() == before + 11 && server.script_shutdown_unwinds() == 1,
                "shutdown unwind has separate telemetry from SCRIPT KILL");
        std::_Exit(0);
    }
    int status = 0;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "NOSAVE exits despite a written endless Lua body");
    std::printf("scriptkill %s kills=%llu refused=%llu PASS\n",
        cfg.thread_mode == ThreadMode::Fused ? "1s" : "2s",
        (unsigned long long)server.script_kills(),
        (unsigned long long)server.script_kill_refused_written());
    // The converse after every count assertion: FUNCTION KILL refuses an EVAL body.
    {
        auto kill = wrong_then_right("FUNCTION", kScriptBusyEval, "SCRIPT");
        const auto reply = single_script(server, {"EVAL", spin, "1", a});
        kill.join();
        require(reply.starts_with("-ERR Script killed by user with SCRIPT KILL... script: "), "EVAL killed after FUNCTION KILL refused");
    }
    release_records(server);
    alarm(0);
}
