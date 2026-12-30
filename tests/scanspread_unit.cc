#include "src/core/server.h"
#include "src/core/scan_spread.h"
#include "src/cmd/long_yield.h"
#include <algorithm>
#include <set>
#include <string>
#include <cstdio>
#include <cstdlib>
using namespace tomo;
static void require(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "FAIL scanspread: %s\n", what); std::exit(1); }
}
static Slice sl(const std::string& s) { return {s.data(), uint32_t(s.size())}; }
struct Result { uint64_t cursor; std::vector<std::string> keys; uint32_t shard; };
// Primitive budget for deterministic sliced-versus-unsliced comparisons.
static uint32_t scan_test_limit = 128;
static Result step(Server& server, uint64_t cursor, unsigned count, uint8_t db = 0,
                   const char* match = "*", const char* type = "string",
                   uint32_t worker = 0, uint64_t connection = 0) {
    Op op;
    std::vector<std::string> args{"SCAN", std::to_string(cursor), "COUNT", std::to_string(count), "MATCH", match, "TYPE", type};
    for (const auto& a : args) require(op.push_arg(sl(a)), "argv");
    op.spec = command_lookup(op.arg(0)); op.physical_db = db;
    require(command_prepare_scan_route(server, op, worker, connection), "route");
#ifdef SCANSPREAD_ZERO
    if (!cursor) {
        op.hash = ScanCursor{0, 0, 0, true}.encode(); op.shard = 0;
    }
#endif
#ifdef SCANSPREAD_SPLIT_NEGATIVE
    if (!cursor && server.thread_mode() == ThreadMode::Fused) {
        const auto start = uint32_t(connection ? (connection - 1) % server.nshards()
                                              : server.scan_spread_stats(worker).sequence++ % server.nshards());
        op.hash = ScanCursor{start, start, 0, true}.encode(); op.shard = start;
    }
#endif
    const auto shard = uint32_t(op.shard);
    unsigned slices = 0;
    long_yield_hook.scan_op = scan_test_limit ? &op : nullptr;
    long_yield_hook.scan_limit = scan_test_limit;
    long_yield_hook.context = &slices;
    long_yield_hook.scan_start = [](void* context, Shard& sh, Op& op, ScanYieldState&& state) {
        bool done;
        do {
            done = long_yield_scan_step(sh, op, state);
            ++*static_cast<unsigned*>(context);
#ifdef YIELDINT_OLD_CURSOR
            if (state.cursor) {
                auto c = ScanCursor::decode(state.cursor);
                state.cursor = (uint64_t(c.shard) << 56) | c.position;
            }
#endif
        } while (!done);
        long_yield_scan_reply(op, state);
    };
    op.spec->handler(server.shard(shard), op);
    long_yield_hook = {};
    // A shard that holds nothing of the database is passed before any slice.
    if (scan_test_limit && count > scan_test_limit)
        require(slices > 0 || !server.shard(shard).store().owner_database_keys(db), "sliced mechanism fired");
    std::string reply(op.reply.data(), op.reply.size());
    size_t p = 0;
    auto line = [&]() { auto e = reply.find("\r\n", p); require(e != std::string::npos, "RESP line");
        auto s = reply.substr(p, e-p); p = e+2; return s; };
    require(line() == "*2", "SCAN pair");
    auto bulk = [&]() { auto h = line(); require(h[0] == '$', "bulk");
        auto n = std::stoul(h.substr(1)); auto s = reply.substr(p,n); p += n+2; return s; };
    Result r{std::stoull(bulk()), {}, shard};
    auto h = line(); require(h[0] == '*', "keys array"); auto n = std::stoul(h.substr(1));
    while (n--) r.keys.push_back(bulk());
    require(p == reply.size(), "complete SCAN reply");
#ifdef SCANSPREAD_EARLY
    if (r.cursor) { auto c = ScanCursor::decode(r.cursor);
        if (c.shard == (c.start + server.nshards()-1) % server.nshards()) r.cursor = 0;
    }
#endif
    return r;
}
static std::set<std::string> walk(Server& s, unsigned count, bool churn, uint8_t db = 0, uint64_t cursor = 0) {
    std::set<std::string> found;
    unsigned steps = 0;
    do {
        auto r = step(s, cursor, count, db); cursor = r.cursor;
        for (auto& k : r.keys) {
            if (k.starts_with("stable")) {
                if (!churn) require(!found.count(k), "quiescent duplicate");
                found.insert(k);
            }
        }
        if (churn) {
            auto& store = s.shard(steps % s.nshards()).store();
            auto key = "transient" + std::to_string(steps);
            auto hash = FlatStore::hash_key(sl(key));
            require(store.insert(hash, store.make_set_string(sl(key), Slice("v"))) == FlatStore::InsertResult::Inserted, "churn insert");
            store.erase(hash, sl(key));
        }
        require(++steps < 10000, "bounded walk");
    } while (cursor);
    return found;
}
int main() {
    require(command_registry_init(false), "registry");
    for (auto mode : {ThreadMode::Fused})
    for (unsigned shards : {1u, 2u, 16u, 32u}) {
        Config cfg; cfg.thread_mode = mode; cfg.shards = shards; cfg.databases = TOMO_SINGLE_DATABASE ? 1 : 2;

        cfg.key_lb = cfg.client_lb = 0;
        cfg.enable_debug_command = DebugCommandMode::Yes;
        cfg.save.clear(); cfg.slowlog_log_slower_than = -1;
        Server server; require(server.prepare_boot(cfg) && server.init(cfg), "serverless init");
        command_bind_server(&server);
        command_set_local_context(nullptr, &server.thread(0));
        auto render = [&](std::vector<std::string> args) {
            Op op; for (const auto& a : args) require(op.push_arg(sl(a)), "debug argv");
            op.spec = command_lookup(op.arg(0)); op.spec->handler(server.shard(0), op);
            return std::string(op.reply.data(), op.reply.size());
        };
        scan_test_limit = mode == ThreadMode::Fused ? 128 : 0;
        // A fresh boot has every release mechanism; the old controls are ordinary unknowns.
        for (const char* word : {"SCRIPT-CLAIM-FIRST", "SCRIPT-FRONT-RUN", "UNIT-HISTORY",
                                 "WORD-PUBLISH", "EX-CHAIN-PREFETCH", "IDLE-SPIN",
                                 "SCRIPT-WAVE", "EXEC-WAVE", "SCAN-SPREAD"})
            for (const char* value : {"0", "1", "5", "8", "64"})
                require(render({"DEBUG", word, value}) ==
                    std::string("-ERR unknown subcommand or wrong number of arguments for '") + word +
                        "'. Try DEBUG HELP.\r\n",
                    "removed controls use ordinary unknown-subcommand error");

        const bool fused = mode == ThreadMode::Fused;
        std::set<std::string> expected;
        for (unsigned sh = 0; sh < shards; ++sh) for (unsigned i = 0; i < 20; ++i) {
            auto key = "stable-" + std::to_string(sh) + "-" + std::to_string(i); expected.insert(key);
            auto& store = server.shard(sh).store();
            require(store.insert(FlatStore::hash_key(sl(key)), store.make_set_string(sl(key), Slice("v"))) == FlatStore::InsertResult::Inserted, "seed");
        }
        for (unsigned count : {7u,31u,1000u})
            for (unsigned start = 0; start < shards; ++start) {
                auto replies = [&](unsigned quantum) {
                    scan_test_limit = quantum;
                    server.scan_spread_stats(0).sequence = start;
                    std::vector<std::pair<uint64_t,std::vector<std::string>>> result;
                    uint64_t cursor = 0;
                    do {
                        auto r = step(server,cursor,count);
                        cursor = r.cursor; result.emplace_back(cursor,std::move(r.keys));
                        require(result.size() < 10000, "bounded comparison walk");
                    } while (cursor);
                    return result;
                };
                // COUNT is a number of keys. A call in slices walks until it has examined them
                // or its shard ends; a call in one step also stops after ten homes per key asked
                // for. The size of a slice never shows: every quantum gives the same pages. Where
                // ten homes per key cover a shard's whole table (COUNT 1000 here), one step
                // gives those pages too; with a smaller COUNT it gives more and shorter ones.
                const auto unsliced = replies(0), sliced = replies(1);
                for (unsigned quantum : {3u,8u})
                    require(replies(quantum) == (count > quantum ? sliced : unsliced),
                            "pages do not depend on the quantum");
                if (count == 1000) require(sliced == unsliced, "sliced and unsliced tagged/legacy replies");
                require(sliced.size() <= unsliced.size(), "one step never walks further than slices");
                std::vector<std::string> one, all;
                for (const auto& page : unsliced) one.insert(one.end(), page.second.begin(), page.second.end());
                for (const auto& page : sliced) all.insert(all.end(), page.second.begin(), page.second.end());
                require(one == all, "the same keys in the same order, paged differently");
            }
        // Re-run the spread lane's coverage and distribution with slicing armed.
        scan_test_limit = 1;
        for (unsigned count : {7u, 31u, 1000u}) {
            for (unsigned start = 0; start < shards; ++start) {
                server.scan_spread_stats(0).sequence = start;
                require(walk(server,count,false) == expected, "rotated full set");
                require(walk(server,count,false,0,ScanCursor{start,start,0,true}.encode()) == expected,
                        "held tagged cursor full set in either mode");
            }
            require(walk(server,count,true) == expected, "stable keys during churn");
        }
        require(step(server, 0, 1000, 0, "absent*").keys.empty(), "MATCH filter");
        require(step(server, 0, 1000, 0, "*", "list").keys.empty(), "TYPE filter");
        std::set<unsigned> starts;
        for (unsigned n = 0; n < 64; ++n) starts.insert(step(server,0,7).shard);
        require(starts.size() == (fused ? std::min(64u,shards) : 1u), "64 walker distribution");
        starts.clear();
        for (unsigned n = 0; n < 64; ++n) {
            auto r = step(server,0,7,0,"*","string", n % server.nthreads(), n+1);
            starts.insert(r.shard);
            require(r.shard == (fused ? n % shards : 0u), "connection start survives producer assignment");
        }
        require(starts.size() == (fused ? std::min(64u,shards) : 1u), "64 connections across producers");
        auto legacy = step(server, uint64_t(shards-1) << 56, 4096);
        require(legacy.cursor == 0 && legacy.keys.size() == 20, "old cursor starts at shard zero and ends at last shard");
        require(ScanCursor::decode(ScanCursor{shards-1,shards-1,ScanCursor::max_position,true}.encode()).valid(shards), "largest position");
        require(!ScanCursor::decode(ScanCursor::tag | (ScanCursor::max_position+1)).valid(shards), "reject excessive position");
        if constexpr (!TOMO_SINGLE_DATABASE) require(walk(server,7,false,1).empty(), "database isolation");

        auto tagged = ScanCursor{shards-1,shards-1,0,true};
        require(step(server,tagged.encode(),1).shard == shards-1, "incoming tagged cursor retains its start");
        const auto info = render({"INFO", "STATS"});
        require(info.find("scan_walks_started:") != std::string::npos &&
                (info.find("scan_spread_walks_started:0\r\n") == std::string::npos) == fused,
                "INFO firing evidence");
        const auto distribution = render({"DEBUG", "SCAN-SPREAD-STARTS"});
        require(distribution.starts_with("*" + std::to_string(shards) + "\r\n"), "DEBUG distribution shape");
        uint64_t total = 0, spread = 0, walks = 0;
        for (unsigned t = 0; t < server.nthreads(); ++t) {
            walks += server.scan_spread_stats(t).walks.load();
            spread += server.scan_spread_stats(t).spread.load();
            for (unsigned sh = 0; sh < shards; ++sh)
                total += server.scan_spread_stats(t).starts[sh].load();
        }
        require(walks > 0 && (spread > 0) == fused, "mode-specific start totals");
        require(info.find("\r\nscan_walks_started:" + std::to_string(walks) + "\r\n") != std::string::npos &&
                info.find("\r\nscan_spread_walks_started:" + std::to_string(spread) + "\r\n") != std::string::npos,
                "INFO totals match route counters");
        if (!fused) {
            auto expected_distribution = "*" + std::to_string(shards) + "\r\n";
            for (unsigned sh = 0; sh < shards; ++sh) expected_distribution += ":0\r\n";
            require(distribution == expected_distribution, "split has no spread start evidence");
        }
        require(total == spread, "distribution accounts for every spread start");
        // Dense probes hit the slot budget before the home budget. Freeze a
        // real growth rehash too: one cursor increment then charges both tables.
        auto& store = server.shard(0).store();
        store.clear();
        const unsigned capacity = store.rehash_progress().current_capacity;
        unsigned serial = 0;
        for (unsigned i = 0; i < 30;) {
            auto key = "dense-" + std::to_string(serial++);
            auto h = FlatStore::hash_key(sl(key));
            if (mix64(h) & (capacity-1)) continue;
            require(store.insert(h, store.make_set_string(sl(key), Slice("v"))) == FlatStore::InsertResult::Inserted, "dense seed");
            ++i;
        }
        auto compare_budgets = [&] {
            for (bool tagged : {false,true}) for (unsigned count : {3u,7u,31u}) {
                uint64_t cursor = ScanCursor{0,0,0,tagged}.encode();
                do {
                    // From the same cursor: slices of one home and of two give the same page, and
                    // one step gives its beginning (all of it while ten homes per key suffice).
                    scan_test_limit = 1;
                    server.scan_spread_stats(0).sequence = 0;
                    auto expected_step = step(server,cursor,count);
                    scan_test_limit = 2;
                    server.scan_spread_stats(0).sequence = 0;
                    auto actual = step(server,cursor,count);
                    require(actual.cursor == expected_step.cursor && actual.keys == expected_step.keys,
                            "dense/rehash exact step budgets");
                    scan_test_limit = 0;
                    server.scan_spread_stats(0).sequence = 0;
                    auto one = step(server,cursor,count);
                    require(one.keys.size() <= expected_step.keys.size() &&
                            std::equal(one.keys.begin(),one.keys.end(),expected_step.keys.begin()),
                            "one step is the beginning of the sliced page");
                    require(one.keys.size() < expected_step.keys.size() || one.cursor == expected_step.cursor ||
                            one.keys.size() < count, "one step ends early only by its homes");
                    cursor = expected_step.cursor;
                } while (cursor && ScanCursor::decode(cursor).shard == 0);
            }
        };

        compare_budgets();
        for (unsigned i = 0; !store.rehashing() && i < capacity; ++i) {
            auto key = "grow-" + std::to_string(i);
            require(store.insert(FlatStore::hash_key(sl(key)), store.make_set_string(sl(key), Slice("v"))) == FlatStore::InsertResult::Inserted, "rehash seed");
        }
        require(store.rehashing(), "growth rehash exercised");
        compare_budgets();
        command_set_local_context(nullptr, nullptr);
        command_bind_server(nullptr);
    }
    std::puts("PASS scanspread");
}
