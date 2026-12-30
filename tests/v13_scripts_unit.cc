// Use the existing serverless one-wave driver, including the production cancel,
// retry and retirement paths. The two wrappers only control test inputs.
#include "build/v13-scripts-wave.inc"
#include "src/cmd/info_stats.h"
#include "src/cmd/script_source_cache.h"
#include <barrier>
#include <sys/mman.h>
#include <thread>

// Weak where the unit also builds on the base, which lacks these.
namespace tomo {
[[gnu::weak]] bool script_worker_cleanup();
[[gnu::weak]] uint64_t function_library_bytes();
}

namespace {
thread_local bool expire_body;
thread_local unsigned body_attempts;
// How long the body that the wrapper makes fail runs. A worker pauses for as long before it runs
// a failed library again (E.S02), so the second call below falls well inside the pause.
constexpr uint32_t kFailedBodyMs = 50;
constexpr size_t MiB = 1u << 20;
uint64_t physical = UINT64_MAX;
unsigned failures;
void check(bool pass, const char* name, std::string observed = {}) {
    while (observed.size() && (observed.back() == '\n' || observed.back() == '\r')) observed.pop_back();
    std::printf("%s %s %s\n", pass ? "PASS" : "FAIL", name, observed.substr(0, observed.find_first_of("\r\n")).c_str());
    failures += !pass;
}
}

extern "C" uint64_t __real__ZN4tomo6Server22detect_physical_memoryEv();
extern "C" uint64_t __wrap__ZN4tomo6Server22detect_physical_memoryEv() {
    return std::min(physical, __real__ZN4tomo6Server22detect_physical_memoryEv());
}
extern "C" int __real__ZN4tomo20script_pcall_libraryEP9lua_Statej(lua_State*, uint32_t);
extern "C" int __wrap__ZN4tomo20script_pcall_libraryEP9lua_Statej(lua_State* state, uint32_t timeout) {
    ++body_attempts;
    if (expire_body) {
        lua_pop(state, 1);
        require(luaL_loadstring(state, "while true do end") == 0, "load deadline witness");
        timeout = kFailedBodyMs;  // drive the actual library count hook
    }
    return __real__ZN4tomo20script_pcall_libraryEP9lua_Statej(state, timeout);
}

namespace {
std::string command(Server& server, std::vector<std::string> args) {
    Request r(std::move(args));
    if (r.args[0].starts_with("EVAL")) {
        uint32_t first, count;
        if (!command_validate_script_route(r.op, first, count)) return r.reply();
    }
    r.op.spec->handler(server.shard(0), r.op);
    return r.reply();
}
std::string body(int i) { return "return " + std::to_string(i); }
std::string digest(int i) { return scriptcost::sha1_hex(slice(body(i))); }
bool present(Server& server, int i) {
    return command(server, {"SCRIPT", "EXISTS", digest(i)}) == "*1\r\n:1\r\n";
}
void cache(Server& s) {
    for (int i = 0; i < 500; ++i)
        require(command(s, {"EVAL", body(i), "0"}) == ":" + std::to_string(i) + "\r\n", "seed EVAL");
    check(script_stats().cached_scripts == 500 && present(s, 0), "500 implicit bodies");
    auto sha = digest(0);
    for (auto& ch : sha) if (ch >= 'a' && ch <= 'f') ch -= 'a' - 'A';
    require(command(s, {"EVALSHA", sha, "0"}) == ":0\r\n", "touch mixed spelling");
    require(present(s, 1), "EXISTS probes LRU");
    require(command(s, {"EVAL", body(500), "0"}) == ":500\r\n", "501st EVAL");
    check(!present(s, 1) && present(s, 0) && script_stats().cached_scripts == 500,
          "B.B18 501st evicts untouched LRU", std::to_string(script_stats().cached_scripts));
    check(command(s, {"EVALSHA", digest(1), "0"}).starts_with("-NOSCRIPT"), "evicted digest misses");
    require(command(s, {"SCRIPT", "LOAD", body(2)}).find(digest(2)) != std::string::npos, "promote");
    require(command(s, {"SCRIPT", "LOAD", body(-1)}).find(digest(-1)) != std::string::npos, "explicit");
    for (int i = 501; i < 2000; ++i)
        require(command(s, {"EVAL", body(i), "0"}).starts_with(":"), "churn");
    check(script_stats().cached_scripts == 502 && present(s, 2) && present(s, -1) && !present(s, 0),
          "LOAD and promotion survive 2k", std::to_string(script_stats().cached_scripts));
    check(local(s, {"INFO", "stats"}).find("evicted_scripts:1499\r\n") != std::string::npos,
          "exact eviction count");
}
// As EVAL enters it. The base cache had no other kind.
template <class Cache> bool enter(Cache& cache, const std::string& text, std::string& sha) {
    if constexpr (requires { cache.store(slice(text), 0, 0, sha, true); })
        return cache.store(slice(text), 0, 0, sha, true);
    else return cache.store(slice(text), 0, 0, sha);
}
int vm_bytes(lua_State* vm) {
    lua_gc(vm, LUA_GCCOLLECT, 0);
    return lua_gc(vm, LUA_GCCOUNT, 0) * 1024 + lua_gc(vm, LUA_GCCOUNTB, 0);
}
// The call that the owner pass makes after a removal, however idle the worker's interpreters are.
void owner_cleanup() {
    if (script_worker_cleanup) while (script_worker_cleanup()) {}
}
void churn(Server& s) {
    scriptcost::ScriptCache cache;
    std::string sha;
    require(enter(cache, body(0), sha), "lease seed");
    std::weak_ptr<const scriptcost::ScriptSource> weak;
    {
        auto pinned = cache.find(slice(sha));
        weak = pinned.owner();
        std::thread producer([&] {
            std::string next;
            for (int i = 1; i <= 2000; ++i)
                require(enter(cache, body(i), next), "implicit store");
        });
        producer.join();
        check(!cache.find(slice(sha)) && pinned->source == body(0), "M.M18 evicted lease only");
        cache.flush();
        require(!cache.find(slice(sha)) && pinned->source == body(0), "lease survives concurrent invalidation");
    }
    check(weak.expired(), "lease ends at last use");
    std::barrier sync(2);
    std::thread worker([&] {
        auto* vm = script_thread_state();
        const int start = vm_bytes(vm);
        int next = 0;
        auto run = [&](int count) {
            for (const int end = next + count; next < end; ++next)
                require(command(s, {"EVAL", body(next), "0"}).starts_with(":"), "worker compiled");
            return vm_bytes(vm) - start;
        };
        const int cached = run(500), full = run(4000);
        check(full <= 3 * cached, "M.M18 a worker keeps no more chunks than twice the cache",
              std::to_string(cached) + " -> " + std::to_string(full));
        sync.arrive_and_wait();
        // This interpreter runs nothing more.
        sync.arrive_and_wait();
        owner_cleanup();
        const int drained = vm_bytes(vm) - start;
        check(drained * 10 < cached, "M.M18 dormant worker drops Lua roots",
              std::to_string(full) + " -> " + std::to_string(drained));
    });
    sync.arrive_and_wait();
    require(command(s, {"SCRIPT", "FLUSH"}) == "+OK\r\n", "flush");
    sync.arrive_and_wait();
    worker.join();
}
// One script stops the collector of an interpreter that every later script shares.
void collector(Server& s) {
    auto* vm = script_thread_state();
    const std::string junk = "local t={} for i=1,100 do t[i]=i..KEYS[1] end return #t";
    auto grown = [&](const char* first) {
        lua_gc(vm, LUA_GCCOLLECT, 0);
        const int before = lua_gc(vm, LUA_GCCOUNT, 0);
        require(command(s, {"EVAL", first, "0"}) == ":1\r\n", first);
        for (int i = 0; i < 2000; ++i)
            require(command(s, {"EVAL", junk, "1", "k" + std::to_string(i)}) == ":100\r\n", "garbage");
        return lua_gc(vm, LUA_GCCOUNT, 0) - before;
    };
    const int normal = grown("return 1");
    const int stopped = grown("collectgarbage('stop') return 1");
    const int paused = grown("collectgarbage('setpause', 1000000) return 1");
    check(stopped < 4 * normal && paused < 4 * normal, "M.M18 the collector outlives collectgarbage('stop')",
          std::to_string(normal) + " KB, stopped " + std::to_string(stopped) + ", paused " + std::to_string(paused));
}
std::string library(char name, int i) {
    return std::string("#!lua name=") + name + "\nredis.register_function('" + name +
           "', function() return " + std::to_string(i) + " end)";
}
// CONFIG SET maxmemory, as every owner's next pass applies it.
void limit(Server& s, uint64_t bytes) {
    s.set_maxmemory_config(bytes, MaxmemoryPolicy::NoEviction, 0, true, false, false);
    for (unsigned i = 0; i < s.nshards(); ++i)
        s.shard(i).configure_maxmemory(bytes != 0, s.memory_budget(), MaxmemoryPolicy::NoEviction, 5);
}
std::string dump(Server& s) {
    auto payload = command(s, {"FUNCTION", "DUMP"});
    payload.erase(0, payload.find("\r\n") + 2);
    payload.resize(payload.size() - 2);
    return payload;
}
void registry(Server& s) {
    require(command(s, {"FUNCTION", "LOAD", library('a', 1)}) == "$1\r\na\r\n", "initial LOAD");
    const auto payload = dump(s);
    const auto gen = function_stats().generation;
    limit(s, 1);
    std::vector<std::string> update{"FUNCTION", "LOAD", "REPLACE", library('a', 2)};
    Client client(-1);
    client.set_id(321);
    require(multi_io(s, client, {"MULTI"}) == "+OK\r\n", "begin");
    Request pending(update);
    MultiExecState* exec = nullptr;
    auto action = multi_handle_io(s, client, pending.op, 0, exec);
    require(action == MultiIoAction::LocalRejected && !exec, "MULTI rejects before dispatch");
    auto queued = pending.reply();
    auto direct = command(s, update);
    check(queued.starts_with("-OOM") && direct == queued, "M.M29 direct and MULTI refuse equally", direct);
    require(multi_io(s, client, {"DISCARD"}) == "+OK\r\n", "discard");
    auto restored = command(s, {"FUNCTION", "RESTORE", payload, "FLUSH"});
    check(restored.starts_with("-OOM") && function_stats().generation == gen,
          "M.M29 refused RESTORE preserves registry generation", restored);
    limit(s, 0);
    check(command(s, {"FCALL", "a", "0"}) == ":1\r\n", "previous registry usable");

    // There is room for more, but not for this library in the registry and in every interpreter.
    const auto held = [] { return function_library_bytes ? function_library_bytes() : 0; };
    limit(s, held() + 300000);
    const std::string large = "#!lua name=a\n--" + std::string(200000, 'x') +
        "\nlocal t={} for i=1,1000 do t[i]=i..'x' end redis.register_function('a', function() return #t end)";
    auto refused = command(s, {"FUNCTION", "LOAD", "REPLACE", large});
    check(refused.starts_with("-OOM") && function_stats().generation == gen &&
          command(s, {"FCALL", "a", "0"}) == ":1\r\n", "M.M29 LOAD reserves the registry and every interpreter", refused);

    // What LOAD reserved covers a first call on any worker, however little is left by then.
    limit(s, 0);
    require(command(s, {"FUNCTION", "LOAD", "#!lua name=reader\nlocal t={} for i=1,5000 do t[i]=i..'x' end\n"
                        "redis.register_function{function_name='reader', callback=function() return #t end, "
                        "flags={'no-writes'}}"}).starts_with("$"), "read-only library");
    const auto reserved = held();
    require(local(s, {"SET", key_on(s, 0, "dataset"), "x"}) == "+OK\r\n", "a dataset over the limit");
    limit(s, 1);
    int used = 0;
    for (int i = 0; i < 2; ++i)
        std::thread([&] {
            require(command(s, {"FCALL", "a", "0"}).starts_with("-OOM"), "a deny-oom function is refused everywhere");
            require(command(s, {"FCALL", "reader", "0"}) == ":5000\r\n", "a read-only function runs everywhere");
            used = vm_bytes(script_thread_state(ScriptArgStyle::Params));
        }).join();
    const uint64_t taken = uint64_t(used) * s.nthreads();
    check(reserved == held() && reserved > taken * 9 / 10 && reserved < taken * 11 / 10,
          "M.M29 a first call takes what LOAD reserved", std::to_string(reserved) + " for " +
          std::to_string(s.nthreads()) + " x " + std::to_string(used));
    limit(s, 0);
    require(command(s, {"FUNCTION", "DELETE", "reader"}) == "+OK\r\n", "delete reader");
    auto stale = function_stats().generation;
    auto duplicate = command(s, {"FUNCTION", "RESTORE", payload, "APPEND"});
    check(duplicate.starts_with("-ERR Library") && stale == function_stats().generation,
          "failed APPEND leaves all previous callbacks live");
    limit(s, 1);
    check(command(s, {"FUNCTION", "DELETE", "a"}) == "+OK\r\n" && !held(), "cleanup under pressure");
    limit(s, 0);

    // RESTORE FLUSH with every allocation failing in turn: all of the old set or all of the new.
    const auto pair = [&](const char* value) {
        for (std::string name : {"first_long_function_name", "second_long_function_name"})
            require(command(s, {"FUNCTION", "LOAD", "REPLACE", "#!lua name=" + name + "\nredis.register_function('" +
                                name + "', function() return " + value + " end)"}).starts_with("$"), name.c_str());
    };
    const auto both = [&] {
        return command(s, {"FCALL", "first_long_function_name", "0"}) +
               command(s, {"FCALL", "second_long_function_name", "0"});
    };
    pair("7");
    const auto image = dump(s);
    pair("8");
    unsigned failed = 0;
    std::string partial;
    for (int n = 0;; ++n) {
        allocation_failed = false;
        fail_new_after = n;
        try { command(s, {"FUNCTION", "RESTORE", image, "FLUSH"}); } catch (const std::bad_alloc&) {}
        fail_new_after = -1;
        if (const auto now = both(); now != ":8\r\n:8\r\n" && now != ":7\r\n:7\r\n") partial = now;
        if (!allocation_failed || !partial.empty()) break;
        ++failed;
        pair("8");
    }
    check(partial.empty() && failed > 20, "M.M29 a RESTORE that runs out of memory changes nothing",
          std::to_string(failed) + " failures " + partial);
}
void materialize(Server& s) {
    require(command(s, {"FUNCTION", "LOAD", "#!lua name=a\nlocal n=0\nredis.register_function('a', "
                        "function() n=n+1 return n end)"}).starts_with("$"), "a");
    require(command(s, {"FCALL", "a", "0"}) == ":1\r\n", "first interpreter");
    std::barrier sync(2);
    auto turn = [&] { sync.arrive_and_wait(); sync.arrive_and_wait(); };  // the other thread's
    std::thread second([&] {
        require(command(s, {"FCALL", "a", "0"}) == ":1\r\n", "second interpreter");
        turn();
        expire_body = true;
        const unsigned before = body_attempts;
        auto first = command(s, {"FCALL", "b", "0"});
        require(first.find("FUNCTION LOAD timeout") != std::string::npos, "real timeout");
        auto again = command(s, {"FCALL", "B", "0"});
        auto healthy = command(s, {"FCALL", "a", "0"});
        check(first == again && body_attempts == before + 1, "E.S02 one failed revision attempt",
              std::to_string(body_attempts - before));
        check(healthy == ":2\r\n", "E.S02 healthy closure and its state survive", healthy);
        expire_body = false;
        // Three times the failed run, and far less than LOAD's 500 ms, which the pause once was.
        std::this_thread::sleep_for(std::chrono::milliseconds(3 * kFailedBodyMs));
        const auto later = command(s, {"FCALL", "b", "0"});
        check(later == ":2\r\n", "a passing failure ends after as long as the failed run took", later);
        turn();
        check(command(s, {"FCALL", "b", "0"}) == ":3\r\n" && command(s, {"FCALL", "a", "0"}) == ":3\r\n",
              "a replacement starts afresh beside an unchanged library");
        // This interpreter calls no function while another connection deletes a large library.
        auto* vm = script_thread_state(ScriptArgStyle::Params);
        const int small = vm_bytes(vm);
        turn();
        require(command(s, {"FCALL", "big", "0"}) == ":20000\r\n", "large library");
        const int large = vm_bytes(vm);
        turn();
        owner_cleanup();
        const int left = vm_bytes(vm);
        check(large - small > 400000 && (left - small) * 20 < large - small,
              "M.M29 dormant worker drops a deleted library",
              std::to_string(large - small) + " -> " + std::to_string(left - small));
    });
    sync.arrive_and_wait();
    require(command(s, {"FUNCTION", "LOAD", library('b', 2)}).starts_with("$"), "b");
    require(command(s, {"FCALL", "b", "0"}) == ":2\r\n", "b healthy on first interpreter");
    sync.arrive_and_wait();
    sync.arrive_and_wait();
    require(command(s, {"FUNCTION", "LOAD", "REPLACE", library('b', 3)}).starts_with("$"), "replace");
    sync.arrive_and_wait();
    sync.arrive_and_wait();
    require(command(s, {"FUNCTION", "LOAD", "#!lua name=big\nlocal t={} for i=1,20000 do t[i]=i..'x' end\n"
                        "redis.register_function('big', function() return #t end)"}).starts_with("$"), "big");
    sync.arrive_and_wait();
    sync.arrive_and_wait();
    require(command(s, {"FUNCTION", "DELETE", "big"}) == "+OK\r\n", "delete big");
    sync.arrive_and_wait();
    second.join();
}
std::string reply(Wave& w) { return std::string(w.op.reply.data(), w.op.reply.size()); }
std::string run(Server& s, const std::vector<std::string>& args) {
    Wave w(s, args);
    w.finish();
    const auto text = reply(w);
    w.retire();
    return text;
}
// What scripts have reserved for private copies. The base reserved nothing.
template <class Host> uint64_t copies(Host& s) {
    if constexpr (requires { s.script_copy_bytes(); }) return s.script_copy_bytes();
    else return 0;
}
bool untouched(Server& s, const std::vector<std::string>& args, const std::string& length) {
    for (size_t i = 3; i < args.size(); ++i)
        if (local(s, {"STRLEN", args[i]}) != length) return false;
    const Shard* workbench = t_script_workbench.shard.get();
    return !copies(s) && (!workbench || !workbench->store().object_bytes());
}
// The owners publish their sizes and the monitor thread samples them, every 100 ms.
void sample(Server& s) {
    for (unsigned i = 0; i < s.nshards(); ++i) s.shard(i).publish_size();
    info_stats_tick(s);
}
uint64_t objects(Server& s) {
    uint64_t bytes = 0;
    for (unsigned i = 0; i < s.nshards(); ++i) bytes += s.shard(i).store().object_bytes();
    return bytes;
}
// 16 MiB of memory. Each script reads and rewrites two values of 2 MiB and a byte.
void stage(Server& s) {
    const auto args = script_args(s, 2, "stage");
    const std::string value(2 * MiB + 1, 'a'), stored = "$2097153\r\n" + value + "\r\n";
    const auto fill = [&] {
        for (int i : {3, 4}) require(local(s, {"SET", args[i], value}) == "+OK\r\n", "large input");
        sample(s);
    };
    fill();
    auto text = run(s, args);
    check(text == stored && !copies(s), "K.M3 large staged values go by the memory there is", text);
    // The dataset grows until the copies no longer fit beside it.
    fill();
    const auto ballast = key_on(s, 2, "ballast");
    require(local(s, {"SET", ballast, std::string(9 * MiB, 'b')}) == "+OK\r\n", "ballast");
    sample(s);
    {
        Wave w(s, args);
        w.finish();
        unsigned copied = 0;
        for (unsigned i = 0; i < 2; ++i) copied += !w.state->images[i].payload.empty();
        check(reply(w) == "-ERR cross-shard script staging limit exceeded\r\n" && w.state->aborted && copied < 2,
              "K.M3 staging refuses before the copy", std::to_string(copied) + " copied, " + reply(w));
        w.retire();
    }
    check(untouched(s, args, ":2097153\r\n"), "a staging refusal has no effect and keeps nothing");
    require(local(s, {"DEL", ballast}) == ":1\r\n", "drop ballast");
    for (unsigned i = 0; i < s.nshards(); ++i) s.shard(i).publish_size();  // no tick has passed
    text = run(s, args);
    check(text == stored, "a refusal measures the dataset again", text);
    // Small fields take several times the size of their image once they are loaded.
    auto fields = script_args(s, 2, "fields");
    fields[1] = "return redis.call('HLEN',KEYS[1])+redis.call('HLEN',KEYS[2])";
    const uint64_t before = objects(s);
    for (int i : {3, 4}) {
        std::vector<std::string> set{"HSET", fields[i]};
        for (int f = 0; f < 20000; ++f) set.insert(set.end(), {std::to_string(f), "v"});
        require(local(s, set) == ":20000\r\n", "small fields");
    }
    Wave w(s, fields);
    w.finish();
    uint64_t needed = objects(s) - before;
    for (unsigned i = 0; i < 2; ++i) needed += w.state->images[i].payload.size();
    check(reply(w) == ":40000\r\n" && copies(s) >= needed, "K.M3 every copy is reserved at its size in memory",
          std::to_string(copies(s)) + " for " + std::to_string(needed));
    w.retire();
    check(!copies(s), "and returned");
}
std::vector<std::string> writer(Server& s, const char* call, unsigned keys) {
    std::vector<std::string> args{"EVAL", "local v=string.rep('x', 1024*1024); for i=1,#KEYS do redis." +
        std::string(call) + "('SET',KEYS[i],v) end; return 1", std::to_string(keys)};
    for (unsigned i = 0; i < keys; ++i) args.push_back(key_on(s, i, "workbench"));
    return args;
}
void workbench(Server& s) {
    require(s.physical_memory() == physical && !s.maxmemory_configured(), "bounded physical, unlimited logical");
    // 12 MiB of memory: ten values fit the workbench, but not their results as well.
    for (const char* call : {"call", "pcall"}) {
        const auto args = writer(s, call, 10);
        const auto text = run(s, args);
        check(text == "-ERR cross-shard script workbench limit exceeded\r\n",
              "E.S01/C.C25 distinct workbench error without maxmemory", text);
        check(untouched(s, args, ":0\r\n"), "K.M3 a full workbench has no effect and keeps nothing", call);
    }
    const auto text = run(s, writer(s, "call", 3));
    check(text == ":1\r\n", "a script that fits still runs", text);
}
// One script's private keyspace may hold what the server's own may, now.
void live(Server& s) {
    const auto args = writer(s, "call", 6);
    const auto drop = [&] { for (size_t i = 3; i < args.size(); ++i) local(s, {"DEL", args[i]}); };
    auto text = run(s, args);
    check(text == ":1\r\n", "unlimited", text);
    drop();
    limit(s, 4 * MiB);
    text = run(s, args);
    check(text == "-ERR cross-shard script workbench limit exceeded\r\n" && untouched(s, args, ":0\r\n"),
          "K.M3 the workbench follows a live decrease of maxmemory", text);
    limit(s, 64 * MiB);
    text = run(s, args);
    check(text == ":1\r\n", "and a live increase", text);
    drop();
    // Redis decides out of memory at the start of a script and at its first deny-oom command.
    limit(s, 0);
    auto small = script_args(s, 2, "small");
    for (int i : {3, 4}) local(s, {"SET", small[i], std::string(9000, 'a')});
    small[1] = "redis.call('DEL',KEYS[2]) for i=1,2 do redis.call('SET',KEYS[i],string.rep('z',9000)) end return 1";
    limit(s, 1);
    text = run(s, small);
    check(text == ":1\r\n", "a small script runs over the limit, as in Redis", text);
}
void conflict(Server& s) {
    auto args = script_args(s, 2, "conflict");
    args[0] = "FCALL";
    args[1] = "x";
    auto code = [](char c) {
        return std::string("#!lua name=x\nredis.register_function('x', function(keys) ") +
            "return redis.call('SET',keys[1],'" + c + "') end)";
    };
    require(command(s, {"FUNCTION", "LOAD", code('a')}).starts_with("$"), "load old x");
    auto id = FlatStore::hash_key(slice(args[1]));
    s.script_claim_first_lane(0).hints[id % 64] = {id, false, true};
    Wave w(s, args);
    require(!w.state->group_attempt(), "optimistic start");
    const auto runs = s.script_run_attempts();
    for (int i = 0; i < 64 && !w.state->group_attempt(); ++i) w.turn(true);
    require(w.state->group_attempt(), "escalation reached");
    check(s.script_run_attempts() == runs + 1, "K.M3 no private rerun without progress",
          std::to_string(s.script_run_attempts() - runs));
    require(command(s, {"FUNCTION", "LOAD", "REPLACE", code('b')}).starts_with("$"), "replace x");
    w.finish(true);
    check(reply(w) == "+OK\r\n" && local(s, {"GET", args[3]}) == "$1\r\nb\r\n",
          "single decision uses current code on retry");
    w.retire();

    // A rival commits between the script's read and its validation.
    args = script_args(s, 2, "rival");
    args[1] = "local n=redis.call('GET',KEYS[2]) redis.call('SET',KEYS[1],n) return n";
    require(local(s, {"SET", args[4], "old"}) == "+OK\r\n", "first version");
    id = script_hint_identity(slice(scriptcost::sha1_hex(slice(args[1]))));
    s.script_claim_first_lane(0).hints[id % 64] = {id, false, true};
    Wave v(s, args);
    const auto runs_before = s.script_run_attempts(), escalations = s.script_escalations();
    while (v.state->script_phase != ScriptPhase::Run) v.turn();
    require(local(s, {"SET", args[4], "rival"}) == "+OK\r\n", "rival");
    v.finish(true);
    check(reply(v) == "$5\r\nrival\r\n" && local(s, {"GET", args[3]}) == "$5\r\nrival\r\n" &&
          s.script_run_attempts() == runs_before + 2 && s.script_escalations() == escalations + 1,
          "K.M3 a script takes claims before it runs again",
          std::to_string(s.script_run_attempts() - runs_before) + " runs, " +
          std::to_string(s.script_escalations() - escalations) + " claimed");
    v.retire();
}
const std::string too_deep = "-ERR reached lua stack limit\r\n";
void stack(Server& s) {
    auto deep = command(s, {"EVAL", "local t=7; for i=1,256 do t={t} end; return t", "0"});
    check(deep.size() == 256 * 4 + 4 && deep.ends_with(":7\r\n"), "legal nested result");
    // Redis answers nested arrays with the error innermost.
    auto cycle = command(s, {"EVAL", "local t={}; t[1]=t; return t", "0"});
    std::string levels;
    while (levels.size() + too_deep.size() < cycle.size()) levels += "*1\r\n";
    check(levels.size() > 7000 * 4 && cycle == levels + too_deep, "a cycle ends as in Redis",
          std::to_string(levels.size() / 4) + " levels");
    check(command(s, {"EVAL", body(1), "0"}) == ":1\r\n", "VM reusable after nesting error");
}
// Every level holds itself twice, so a reply that goes on after the error has no end.
void cycles(Server& s) {
    for (const char* script : {"local t={}; t[1]=t; t[2]=t; return t",
                               "local t={}; t.map={}; t.map[t]=t; return t"}) {
        const auto text = command(s, {"EVAL", script, "0"});
        check(text.size() < 8000 * 2 * too_deep.size() && text.ends_with(too_deep),
              "K.M3 a branching cycle ends once", std::to_string(text.size()) + " bytes");
    }
}
// Runs on a thread with a stack of this size, which must have a page left at its deepest point.
template <class Run> void on_stack(size_t bytes, Run run) {
    constexpr size_t kPage = 4096;
    auto* guard = static_cast<char*>(mmap(nullptr, kPage + bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    require(guard != MAP_FAILED && !mprotect(guard, kPage, PROT_NONE), "stack");
    char* const low = guard + kPage;
    std::memset(low, 0x5a, bytes);
    pthread_attr_t attributes;
    pthread_t thread;
    require(!pthread_attr_init(&attributes) && !pthread_attr_setstack(&attributes, low, bytes) &&
            !pthread_create(&thread, &attributes, [](void* raw) -> void* {
                (*static_cast<Run*>(raw))();
                return nullptr;
            }, &run) && !pthread_join(thread, nullptr), "thread with its own stack");
    const size_t left = std::find_if(low, low + bytes, [](char c) { return c != 0x5a; }) - low;
    check(left >= kPage, "the reserve holds the error path", std::to_string(left) + " bytes left");
    munmap(guard, kPage + bytes);
}
// The stack limit is this thread's own, not that of the VM alone.
void small_stack(Server& s) {
    on_stack(MiB / 2, [&] {
        const auto cycle = command(s, {"EVAL", "local t={}; t[1]=t; return t", "0"});
        const auto after = command(s, {"EVAL", body(1), "0"});
        check(cycle.starts_with("*1\r\n*1\r\n") && cycle.ends_with(too_deep) && after == ":1\r\n",
              "K.M3 nesting stops at the native stack", std::to_string(cycle.size() / 4) + " levels");
    });
}
unsigned busy_passes;
void hook(Server& s) {
    // string.rep copies its 64 KiB a byte at a time, so 1,000 instructions outlast many service periods.
    s.set_script_time_limit(1);
    script_bind_busy_pass(nullptr, [](void*, Op*, bool, uint64_t) { ++busy_passes; });
    const uint64_t start = now_ns();
    require(command(s, {"EVAL", "for i=1,2000 do local v=string.rep('x',65536) end return 1", "0"}) == ":1\r\n", "slow calls");
    const uint64_t ms = (now_ns() - start) / 1000000;
    script_bind_busy_pass(nullptr, nullptr);
    s.set_script_time_limit(5000);
    check(busy_passes * 4 > ms, "K.M3 slow native calls leave time for busy service",
          std::to_string(busy_passes) + " passes in " + std::to_string(ms) + " ms");
}
// Each optional or repeated item of a pattern is one level of C recursion, which Lua 5.1 does not bound.
void patterns(Server& s) {
    const std::string refused = "-ERR user_script:1: pattern too complex script: ", far = "3000000";
    const auto match = [&](std::string items, const char* text, const char* item) {
        return command(s, {"EVAL", "return #string.match(string.rep(ARGV[2],ARGV[1]),string.rep(ARGV[3],ARGV[1]))",
                           "0", items, text, item});
    };
    size_t limits[2]{};
    for (const bool small : {false, true}) on_stack(small ? MiB / 2 : 8 * MiB, [&] {
        // Every length works up to the limit and none beyond it.
        size_t works = 1000, fails = std::stoul(far);
        while (fails - works > 1) {
            const size_t items = (works + fails) / 2;
            const auto text = match(std::to_string(items), "a", "a?");
            if (text == ":" + std::to_string(items) + "\r\n") works = items;
            else if (text.starts_with(refused)) fails = items;
            else return check(false, "a pattern matches or is refused", text);
        }
        limits[small] = works;
        for (const char* item : {"a?b", "a*b", "a+b", "a-b"}) {
            const auto text = match(far, "ab", item);
            check(match("1000", "ab", item) == ":2000\r\n" && text.starts_with(refused), item, text);
        }
        check(command(s, {"EVAL", body(1), "0"}) == ":1\r\n", "VM reusable after a refused pattern");
    });
    // Only the reserve is the same on every stack.
    check(limits[0] > 16 * limits[1] && limits[1] > 1000, "a pattern is limited by the stack of its thread",
          std::to_string(limits[0]) + " items in 8 MiB, " + std::to_string(limits[1]) + " in 512 KiB");

    for (std::string call : {"string.find(s,p)", "string.gmatch(s,p)()", "string.gsub(s,p,'')"}) {
        const auto text = command(s, {"EVAL", "local s,p=string.rep('a',ARGV[1]),string.rep('a?',ARGV[1]) "
                                      "local ok,e=pcall(function() return " + call + " end) return e", "0", far});
        check(text == "$34\r\nuser_script:1: pattern too complex\r\n", call.c_str(), text);
    }
    require(command(s, {"FUNCTION", "LOAD", "#!lua name=deep\nredis.register_function('deep', function(keys, args) "
                        "return #string.match(string.rep('a',args[1]),string.rep('a?',args[1])) end)"}).starts_with("$"), "library");
    const auto called = command(s, {"FCALL", "deep", "0", far});
    check(called.starts_with("-ERR user_function:2: pattern too complex script: deep") &&
          command(s, {"FCALL", "deep", "0", "1000"}) == ":1000\r\n", "FCALL", called);
    // An error, like any other: what the script wrote before it stays, on every owner.
    auto args = script_args(s, 2, "pattern");
    args[1] = "for i=1,2 do redis.call('SET',KEYS[i],'v') end "
              "return #string.match(string.rep('a',ARGV[1]),string.rep('a?',ARGV[1]))";
    args.push_back(far);
    const auto written = run(s, args);
    check(written.starts_with(refused) && local(s, {"GET", args[3]}) == "$1\r\nv\r\n" &&
          local(s, {"GET", args[4]}) == "$1\r\nv\r\n" && !copies(s), "a cross-owner script", written);
}
}
int main(int argc, char** argv) {
    require(argc == 2 && command_registry_init(false), "registry");
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string test = argv[1];
    if (test == "workbench") physical = 12 * MiB;
    if (test == "stage") physical = 16 * MiB;
    Config cfg;
    cfg.databases = 1;
    cfg.shards = 16;
    cfg.key_lb = cfg.client_lb = 0;
    cfg.save.clear();
    cfg.net_io = NetIoEngine::Epoll;
    cfg.atomic = 1;
    Server s;
    require(s.prepare_boot(cfg) && s.init(cfg), "serverless owners");
    command_bind_server(&s);
    bool pending[kMaxThreads]{};
    for (unsigned tid = 0; tid < s.nthreads(); ++tid) {
        s.bind_owner_notify_pending(tid, &pending[tid]);
        require(s.thread(tid).init_task_inbox_local_fused(), "inbox");
    }
    if (test == "cache") cache(s);
    else if (test == "churn") churn(s);
    else if (test == "collector") collector(s);
    else if (test == "registry") registry(s);
    else if (test == "materialize") materialize(s);
    else if (test == "stage") stage(s);
    else if (test == "workbench") workbench(s);
    else if (test == "live") live(s);
    else if (test == "conflict") conflict(s);
    else if (test == "stack") stack(s);
    else if (test == "cycles") cycles(s);
    else if (test == "small-stack") small_stack(s);
    else if (test == "hook") hook(s);
    else if (test == "patterns") patterns(s);
    else return 2;
    release_records(s);
    return failures != 0;
}
