// One owner, no IO. Drive real SORT source, dereference and STORE waves, and
// resolve SCAN cursors all the way to zero, including the yielded visitor.
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#include "src/cmd/xshard.cc"
#include "src/cmd/long_yield.h"
#include "v13_local_fixture.h"
#include <set>

using namespace data_test;
using namespace std::string_literals;
namespace tomo {
// Arm the real producer without a writer. A small post-image stays buffered.
struct PersistFixTest {
    static void arm(Server& server) {
        auto& aof = server.aof();
        aof.server_ = &server;
        aof.nthreads_ = server.nthreads();
        aof.chunk_in_ = std::make_unique<AofManager::ChunkChan[]>(server.nthreads());
        aof.nshards_ = server.nshards();
        aof.writer_tid_ = 0;
        if (!aof.provision_storage()) std::abort();
        aof.recording_.store(true);
        server.shard(0).store().bind_aof(&aof, 0, 0);
    }
    static void disarm(Server& server) {
        server.aof().recording_.store(false);
        server.shard(0).store().bind_aof(nullptr, 0, 0);
    }
};
}  // namespace tomo
namespace {
const std::string conversion = "-ERR One or more scores can't be converted into double\r\n";
std::string bulk(const std::string& s) {
    return "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n";
}

struct Owner {
    Server server;
    Client client{-1};
    ScatterArenaPool pool;
    Owner() {
        Config cfg;
        cfg.shards = 1;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.key_lb = cfg.client_lb = cfg.atomic = 0;
        cpu_set_t cpus;
        require(sched_getaffinity(0, sizeof cpus, &cpus) == 0, "affinity");
        int cpu = 0;
        while (cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &cpus)) ++cpu;
        require(cpu < CPU_SETSIZE, "owner cpu");
        std::string placement = "ifid@" + std::to_string(cpu);
        cfg.place = placement.c_str();
        require(server.prepare_boot(cfg) && server.init(cfg), "private owner");
        command_bind_server(&server);
        command_set_local_context(nullptr, &server.thread(0));
        server.shard(0).set_cached_now_ms(1000);
        client.set_id(1);
    }
    ~Owner() {
        command_set_local_context(nullptr, nullptr);
        command_bind_server(nullptr);
    }
    std::string call(const Args& args, AofOwnerContext* log = nullptr) {
        Request r(args);
        auto& op = r.op;
        if (op.cmd_name().eq_icase("scan"))
            require(command_prepare_scan_route(server, op, 0, client.id()), "scan route");
        if (op.cmd_name().eq_icase("sort") || op.cmd_name().eq_icase("sort_ro")) {
            op.detach_scatter_state();
            ScatterDispatch dispatch;
            const auto path = xshard_prepare(server, op, pool, 0, client.id(), dispatch);
            if (path == ScatterPrepare::Ready) {
                auto& state = *dispatch.state;
                state.now_cut_ms = 1000;
                require(!state.atomic_group && state.nsub == 1, "sort group");
                for (;;) {
                    Task task{&client, 0, 0, &state};
                    require(xshard_execute(task, server.shard(0), op, 0) ==
                                ScatterTaskResult::Complete, "sort owner turn");
                    if (log) xshard_aof_emit(task, server.shard(0), op, *log);
                    const auto next = xshard_multi_child_complete(state, op, 0);
                    if (next == MultiChildFinish::Final) break;
                    require(next == MultiChildFinish::PhaseAdvanced, "sort wave transition");
                }
                assemble_final(client, op, state, nullptr, nullptr, nullptr);
                op.detach_scatter_state();
                xshard_destroy(&state, pool, 0);
                pool.reap_deferred();
                return r.reply();
            }
            require(path == ScatterPrepare::NotScatter, "local SORT");
        }
        r.run(server.shard(0));
        if (log) xshard_aof_emit_local(server.shard(0), op, *log);
        return r.reply();
    }

    // Steps of the scans that ran in slices, and how many of those were resumptions of a call. A walk
    // goes from key to key, so a page of a tiny database can need one step only.
    unsigned scan_steps = 0, scan_resumptions = 0;
    std::set<std::string> scan(const char* filter, bool yield) {
        std::set<std::string> names, cursors;
        scan_steps = 0;
        std::string cursor = "0";
        do {
            require(cursors.insert(cursor).second, "SCAN made progress");
            Args args{"SCAN", cursor, "COUNT", yield ? "2" : "1"};
            if (filter) args.insert(args.end(), {"TYPE", filter});
            Request req(args);
            auto& op = req.op;
            require(command_prepare_scan_route(server, op, 0, client.id()), "route");
            if (yield) {
                long_yield_hook.scan_op = &op;
                long_yield_hook.scan_limit = 1;
                long_yield_hook.context = this;
                long_yield_hook.scan_start = [](void* ctx, Shard& sh, Op& op, ScanYieldState&& s) {
                    auto& owner = *static_cast<Owner*>(ctx);
                    for (++owner.scan_steps; !long_yield_scan_step(sh, op, s); ++owner.scan_steps)
                        ++owner.scan_resumptions;
                    long_yield_scan_reply(op, s);
                };
            }
            req.run(server.shard(0));
            long_yield_hook = {};
            const auto wire = req.reply();
            size_t pos = 0;
            auto line = [&]() {
                const size_t end = wire.find("\r\n", pos);
                require(end != std::string::npos, "SCAN frame");
                auto s = wire.substr(pos, end - pos);
                pos = end + 2;
                return s;
            };
            require(line() == "*2" && line().starts_with('$'), "SCAN tuple");
            cursor = line();
            const auto count = line();
            require(count.starts_with('*'), "key array");
            for (int i = std::stoi(count.substr(1)); i; --i) {
                require(line().starts_with('$'), "bulk key");
                names.insert(line());
            }
            require(pos == wire.size(), "complete SCAN tuple");
        } while (cursor != "0");
        require(!yield || scan_steps, "SCAN ran in slices");
        return names;
    }
};
void scans(Owner& o, Results& results) {
    require(o.call({"SET", "s", "one"}) == "+OK\r\n" &&
                o.call({"RPUSH", "t", "two"}) == ":1\r\n", "scan seed");
    auto check = [&](const std::string& phase) {
        for (bool yield : {false, true}) {
            const auto desc = phase + (yield ? " yielded" : " COUNT 1");
            results.check(o.scan(nullptr, yield) == std::set<std::string>{"s", "t"},
                          "scan control" + desc);
            results.check(o.scan("", yield).empty(), "R.C12 empty TYPE" + desc);
            results.check(o.scan("LiSt", yield) == std::set<std::string>{"t"},
                          "scan list" + desc);
            results.check(o.scan("string", yield) == std::set<std::string>{"s"},
                          "scan string" + desc);
        }
    };
    check("");
    require(o.scan_resumptions, "SCAN resumed within a page");
    // Remove the list from the table, leaving its predecessor visible at the old cut.
    auto& store = o.server.shard(0).store();
    const Slice key("t");
    const auto hash = FlatStore::hash_key(key);
    const auto cut = o.server.atomic_snapshot();
    const auto ticket = o.server.atomic_commit_reserve();
    void* entry = nullptr;
    KvObj* tombstone = nullptr;
    require(ticket > cut && store.atomic_prepare_plain(key, hash, 0, entry), "SCAN delete");
    store.atomic_install_plain(hash, key, entry, tombstone, ticket);
    store.atomic_set_read_context(cut, o.client.id());
    require(!store.aof_physical(hash, key) && store.atomic_resolve(hash, key, cut),
            "record-only list at SCAN cut");
    check(" MVCC");
    store.atomic_clear_read_epoch();
#if TOMO_STRICT_BUILD
    o.server.atomic_commit_publish(ticket);
#else
    o.server.atomic_commit_publish();
#endif
    store.atomic_shutdown_release_records();
}
void sorts(Owner& o, Results& results) {
    for (bool by : {false, true}) {
        for (const auto& text : {""s, " 5"s, "1\0x"s, "5e-324"s, "0x10"s, "1e400"s}) {
            o.call({"DEL", "l"});
            require(o.call({"RPUSH", "l", by ? "a" : text}) == ":1\r\n", "numeric seed");
            require(o.call({"SET", "w:a", text}) == "+OK\r\n", "weight");
            require(o.call({"SET", "d", "keep"}) == "+OK\r\n", "sentinel");
            Args args{"SORT_RO", "l"};
            if (by) args.insert(args.end(), {"BY", "w:*"});
            const auto ro = o.call(args);
            args[0] = "SORT";
            args.insert(args.end(), {"STORE", "d"});
            const auto store = o.call(args);
            const auto expected = "*1\r\n" + bulk(by ? "a" : text);
            const bool valid = text == "5e-324" || text == "0x10";
            const bool matched = valid ? ro == expected && store == ":1\r\n" &&
                                            o.call({"LRANGE", "d", "0", "-1"}) == expected
                                       : ro == conversion && store == conversion &&
                                            o.call({"GET", "d"}) == bulk("keep");
            const auto label = text.empty() ? "empty"s : text.size() == 3 ? "nul"s : text;
            results.check(matched && o.call({"LRANGE", "l", "0", "-1"}) == expected,
                          "R.C13 "s + (by ? "BY " : "direct ") + label);
        }
    }
    o.call({"DEL", "l"});
    require(o.call({"RPUSH", "l", "b", "a"}) == ":2\r\n", "order seed");
    require(o.call({"SET", "w:b", "2"}) == "+OK\r\n" &&
                o.call({"SET", "w:a", "1"}) == "+OK\r\n", "weights");
    auto both = [&](Args args, const std::string& expected, const std::string& name) {
        const auto reply = o.call(args);
        args[0] = "SORT";
        args.insert(args.end(), {"STORE", "d"});
        const auto ack = o.call(args);
        const auto stored = o.call({"LRANGE", "d", "0", "-1"});
        results.check(reply == expected && ack == ":2\r\n" && stored == expected, name);
    };
    const auto source = "*2\r\n" + bulk("b") + bulk("a");
    both({"SORT_RO", "l", "BY", "w:*"}, "*2\r\n" + bulk("a") + bulk("b"), "BY control");
    both({"SORT_RO", "l", "BY", "nosort", "BY", "w:*"}, source, "R.C14 BY latch");
    both({"SORT_RO", "l", "BY", "w:*", "BY", "constant"}, source, "R.C14 reverse BY");
    both({"SORT_RO", "l", "BY", "w:*", "BY", "constant", "BY", "w:*", "GET", "w:*"},
         "*2\r\n" + bulk("2") + bulk("1"), "R.C14 latch with GET");
    require(o.call({"SADD", "set", "b", "a"}) == ":2\r\n" &&
                o.call({"SET", "w:b", "0"}) == "+OK\r\n", "set seed with reversed weights");
    results.check(o.call({"SORT", "set", "BY", "nosort", "BY", "w:*", "STORE", "d"}) ==
                      ":2\r\n" && o.call({"LRANGE", "d", "0", "-1"}) ==
                      "*2\r\n" + bulk("a") + bulk("b"), "R.C14 deterministic set STORE");
    both({"SORT_RO", "l", "BY", "nosort", "GET", "#"}, source, "self control");
    both({"SORT_RO", "l", "BY", "nosort", "GET", "#\0x"s}, source, "R.C32 self");
    for (const auto& arg : {"a"s, "b"s}) {
        require(o.call({"SET", "p" + arg + "\0->f"s, arg}) == "+OK\r\n", "binary key");
        require(o.call({"SET", "p\0"s + arg, arg}) == "+OK\r\n", "binary prefix");
        require(o.call({"SET", "k" + arg + "->\0x"s, arg}) == "+OK\r\n", "empty field");
        require(o.call({"HSET", "h" + arg, "f\0x"s, arg}) == ":1\r\n", "binary field");
    }
    both({"SORT_RO", "l", "BY", "nosort", "GET", "p*\0->f"s}, source, "R.C32 arrow");
    both({"SORT_RO", "l", "BY", "nosort", "GET", "k*->\0x"s}, source, "R.C32 empty field");
    both({"SORT_RO", "l", "BY", "nosort", "GET", "h*->f\0x"s}, source, "R.C32 field length");
    both({"SORT_RO", "l", "BY", "p\0*"s}, source, "R.C32 hidden BY wildcard");
    results.check(o.call({"SORT_RO", "l", "BY", "nosort", "GET", "p\0*"s}) ==
                      "*2\r\n$-1\r\n$-1\r\n" &&
                  o.call({"SORT", "l", "BY", "nosort", "GET", "p\0*"s, "STORE", "d"}) == ":2\r\n" &&
                  o.call({"LRANGE", "d", "0", "-1"}) == "*2\r\n" + bulk("") + bulk(""),
                  "R.C32 star");
}
void journal(Owner& o, Results& results) {
    require(o.call({"RPUSH", "bad", "x"}) == ":1\r\n" &&
                o.call({"SET", "d", "keep", "PX", "60000"}) == "+OK\r\n" &&
                o.call({"SET", "w:b", " 5"}) == "+OK\r\n", "journal seed");
    auto& store = o.server.shard(0).store();
    const auto deadline = store.watch_deadline(FlatStore::hash_key(Slice("d")), Slice("d"));
    require(deadline > 0, "destination deadline");
    PersistFixTest::arm(o.server);
    AofOwnerContext log{};
    auto fresh = [&] {
        std::destroy_at(&store.aof());
        std::construct_at(&store.aof());
        store.bind_aof(&o.server.aof(), 0, 0);
        require(store.aof().enabled() && !store.aof().has_pending(), "empty active AOF");
        require(o.call({"SET", "d", "keep", "PXAT", std::to_string(deadline)}) == "+OK\r\n",
                "restore sentinel");
    };
    auto intact = [&] {
        return !store.aof().has_pending() && !o.server.aof().failed() &&
               o.call({"GET", "d"}) == bulk("keep") &&
               store.watch_deadline(FlatStore::hash_key(Slice("d")), Slice("d")) == deadline;
    };
    fresh();
    results.check(o.call({"SORT", "bad", "STORE", "d"}, &log) == conversion && intact(),
                  "R.C13 local error no AOF, TTL intact");
    fresh();
    results.check(o.call({"SORT", "l", "BY", "w:*", "STORE", "d"}, &log) == conversion && intact(),
                  "R.C13 BY error no AOF, TTL intact");
    fresh();
    results.check(o.call({"GEOSEARCHSTORE", "d", "imp", "FROMMEMBER", "absent", "BYRADIUS",
                          "1", "km"}, &log) == "-ERR could not decode requested zset member\r\n" &&
                      intact(), "R.C21 local error no AOF, TTL intact");
    fresh();
    results.check(o.call({"SORT", "l", "BY", "nosort", "STORE", "d"}, &log) == ":2\r\n" &&
                      !o.server.aof().failed() && store.aof().has_pending(), "STORE logs success");
    for (bool success : {false, true}) {
        fresh();
        Args args{"SORT", "bad", "STORE", "d"};
        if (success) args.emplace_back("ALPHA");
        Request req(args);
        auto& op = req.op;
        char buffer[128];
        op.direct = buffer;
        op.direct_cap = sizeof(buffer);
        op.reply_code_ok_ = 1;
        req.run(o.server.shard(0));
        xshard_aof_emit_local(o.server.shard(0), op, log);
        if (success)
            results.check(op.reply_code_ == static_cast<uint8_t>(ReplyCode::Int) &&
                              store.aof().has_pending(), "STORE logs coded success");
        else
            results.check(std::string_view(buffer, op.direct_len) == conversion && intact(),
                          "R.C13 direct buffer error no AOF");
    }
    PersistFixTest::disarm(o.server);
}
void geo(Owner& o, Results& results) {
    auto point = [&](std::string x, std::string y, std::string score, std::string member) {
        require(o.call({"GEOADD", "g", x, y, member}) == ":1\r\n", "geo seed");
        results.check(o.call({"ZSCORE", "g", member}) == bulk(score), "R.C21 " + member);
    };
    point("180", "-85.05112878", "9007199254740992", "east");
    point("-180", "85.05112878", "4503599627370496", "north");
    point("13.361389", "38.115556", "3479099956230698", "interior");
    point("179.999999", "-85.05112878", "3002399751580330", "adjacent");
    point("-180", "85.051125", "1501199875790164", "adjacent-north");
    point("180", "85.05112878", "13510798882111488", "corner");
    // Longitude sets bit 53 and latitude sets bit 0. The zset stores the rounded double.
    point("180", "-85.051125", "9007199254740992", "rounded");
    results.check(o.call({"GEOPOS", "g", "corner"}) ==
                      "*1\r\n*2\r\n" + bulk("180") + bulk("85.0511287799999991"),
                  "R.C21 both axes clamp");
    results.check(o.call({"GEOHASH", "g", "east", "north"}) ==
                      "*2\r\n" + bulk("00bh0hbj200") + bulk("bp05b5048p0"),
                  "R.C21 standard hashes");
    results.check(o.call({"GEODIST", "g", "east", "rounded"}) == bulk("0.0000"),
                  "R.C21 rounded distance");
    require(o.call({"ZADD", "pole", "4503599627370496", "north"}) == ":1\r\n", "import north");
    results.check(o.call({"GEOSEARCH", "pole", "FROMMEMBER", "north", "BYRADIUS", "1", "km",
                          "WITHHASH"}) == "*1\r\n*2\r\n" + bulk("north") +
                          ":4503599627370496\r\n", "R.C21 north WITHHASH");
    require(o.call({"ZADD", "imp", "9007199254740992", "p"}) == ":1\r\n", "import");
    const auto pos = o.call({"GEOPOS", "imp", "p"});
    results.check(pos.starts_with("*1\r\n*2\r\n" + bulk("180")), "R.C21 decoded clamp");
    results.check(o.call({"GEOSEARCH", "imp", "FROMMEMBER", "p", "BYRADIUS", "1", "km"}) ==
                      "*1\r\n" + bulk("p"), "R.C21 FROMMEMBER");
    results.check(o.call({"GEOSEARCHSTORE", "dest", "imp", "FROMMEMBER", "p", "BYRADIUS",
                          "1", "km"}) == ":1\r\n" &&
                      o.call({"ZSCORE", "dest", "p"}) == bulk("9007199254740992"), "R.C21 STORE");
    results.check(o.call({"GEOSEARCHSTORE", "dest", "imp", "FROMLONLAT", "180", "-85.05112878",
                          "BYBOX", "1", "1", "km"}) == ":1\r\n" &&
                      o.call({"ZSCORE", "dest", "p"}) == bulk("9007199254740992"),
                  "R.C21 coordinate STORE");
    results.check(o.call({"GEOSEARCHSTORE", "dest", "imp", "FROMMEMBER", "p", "BYRADIUS",
                          "1", "km", "STOREDIST"}) == ":1\r\n" &&
                      o.call({"ZSCORE", "dest", "p"}) == bulk("0"), "R.C21 STOREDIST");
    require(o.call({"SET", "dest", "keep"}) == "+OK\r\n", "GEO sentinel");
    results.check(o.call({"GEOSEARCHSTORE", "dest", "imp", "FROMMEMBER", "absent", "BYRADIUS",
                          "1", "km"}) == "-ERR could not decode requested zset member\r\n" &&
                      o.call({"GET", "dest"}) == bulk("keep") &&
                      o.call({"ZSCORE", "imp", "p"}) == bulk("9007199254740992"),
                  "GEO missing center preserves both keys");
}
}  // namespace
int main() {
    require(command_registry_init(false), "registry");
    Owner o;
    Results results;
    scans(o, results);
    sorts(o, results);
    geo(o, results);
    journal(o, results);
    return results.finish();
}
