// Rebased from 0eb63acb5628 tests/v13_children_unit.cc, fused only, always run the sweep.
// In-process requests, no workers, sockets or persistence. Probe the EXEC path
// on both sides of its same-shard lowering. Nonzero exit on any broken case.
#define main atomic_survivors_unused_main
#include "tests/atomic_survivors_unit.cc"
#undef main
#include "v13_children_owner.h"
#include <sys/wait.h>
#include <unistd.h>
#include <cstdlib>

namespace {
using Args = std::vector<std::string>;
// The shared driver drops its records through the shutdown path. That also frees
// the sidecar a strict store owns from boot, so allocate it again for the next step.
void revive(Server& s) {
#if TOMO_STRICT_BUILD
    for (unsigned i = 0; i < s.nshards(); ++i) {
        auto& store = s.shard(i).store();
        require(store.atomic_script_pin(0, Slice{}), "strict sidecar");
        store.atomic_script_unpin(0, Slice{});
    }
#else
    (void)s;
#endif
}
std::string drive(Server& s, Client& c, Args args) {
    auto reply = multi_io(s, c, std::move(args));
    revive(s);
    return reply;
}
std::string one(Server& s, Args args) {
    static uint64_t id = 800;
    Client c{-1};
    c.set_id(++id);
    require(drive(s,c, {"MULTI"}) == "+OK\r\n", "MULTI");
    require(drive(s,c, std::move(args)) == "+QUEUED\r\n", "child queued");
    const auto r = drive(s,c, {"EXEC"});
    require(r.starts_with("*1\r\n"), "one EXEC child");
    return r.substr(4);
}
unsigned failures = 0;
void check(bool ok, const std::string& name, const std::string& reply) {
    failures += !ok;
    std::printf("%s %s -> ", ok ? "PASS" : "FAIL", name.c_str());
    for (char ch : reply)
        if (ch != '\r') std::putchar(ch == '\n' ? ' ' : ch);
    std::puts("");
}
void moves(Server& s, bool split) {
    const std::string shape = split ? " cross" : " local";
    const auto a = key_on(s, 0, "from"), b = key_on(s, split ? 1 : 0, "to");
    for (Args args : {Args{"BLMOVE", a, b, "LEFT", "RIGHT", "-1"},
                      Args{"BRPOPLPUSH", a, b, "-1"},
                      Args{"LMOVE", a, b, "SIDEWAYS", "RIGHT"}}) {
        local(s, {"DEL", a});
        local(s, {"DEL", b});
        require(local(s, {"LPUSH", a, "v"}) == ":1\r\n", "source seeded");
        const auto reply = one(s, args);
        const auto from = local(s, {"LLEN", a}), to = local(s, {"LLEN", b});
        check(reply.starts_with("-ERR ") && from == ":1\r\n" && to == ":0\r\n",
              args[0] + shape, reply + " LLEN " + from + to);
    }
}
void streams(Server& s, bool split) {
    const std::string shape = split ? " cross" : " local";
    const int home = sid(s, "STREAMS"), other = split ? (home + 1) % s.nshards() : home;
    const auto a = key_on(s, home, split ? "u" : "x"), b = key_on(s, other, split ? "v" : "y");
    for (const auto& k : {a, b})
        require(one(s, {"XADD", k, "1-0", "f", "v"}) == "$3\r\n1-0\r\n", "stream seeded");
    const auto r = one(s, {"XREAD", "STREAMS", a, b, "0", "0"});
    check(r.starts_with("*2\r\n") && r.find(a) < r.find(b) && r.find(b) != std::string::npos,
          "XREAD" + shape, r);
    for (std::string group : {"normal", "streams"}) {
        require(one(s, {"XGROUP", "CREATE", b, group, "0"}) == "+OK\r\n", "group created");
        const Args child{"XREADGROUP", "GROUP", group, key_on(s, home, "consumer"),
                         "STREAMS", b, ">"};
        // Check the declaration before execution. Incorrect participants make
        // the owner step invalid even when a lucky lookup would find the key.
        Client c{-1};
        c.set_id(split ? 701 : 700);
        require(drive(s,c, {"MULTI"}) == "+OK\r\n", "MULTI");
        require(drive(s,c, child) == "+QUEUED\r\n", "XREADGROUP queued");
        Request request({"EXEC"});
        MultiExecState* state = nullptr;
        require(multi_handle_io(s, c, request.op, 0, state) == MultiIoAction::Dispatch && state,
                "prepared owner declarations");
        std::string keys;
        for (const auto& w : state->write_keys)
            keys += std::string(w.key) + "@" + std::to_string(w.shard) + " ";
        const bool declared = state->write_keys.size() == 1 &&
                              state->write_keys.front().key == b &&
                              state->write_keys.front().shard == other &&
                              state->shards.size() == 1 && state->shards.front() == other;
        check(declared, "XREADGROUP " + group + shape + " expects " + b + "@" +
                            std::to_string(other), keys);
        require(c.multi_session()->pending == state, "unpublished EXEC");
        c.multi_session()->pending = nullptr;
        multi_abandon_unpublished(state);
        if (!declared) continue;
        const auto read = one(s, child);
        const auto pending = one(s, {"XPENDING", b, group});
        check(read.starts_with("*1\r\n") && read.find("1-0") != std::string::npos &&
                  pending.starts_with("*4\r\n:1\r\n"),
              "XREADGROUP " + group + shape, read + " XPENDING " + pending);
    }
}
// Differential sweep for the C02/C03 class: a child that Redis rejects (or that
// the ordinary dispatch path rejects) must not change data when lowered by EXEC.
// Each probe runs in a forked child so one owner abort cannot hide the rest.
struct Probe {
    const char* name;
    std::vector<Args> seeds;  // $A, $B, $D are replaced by shard-selected keys
    Args child;
};
std::string subst(const std::string& word, const std::string& a, const std::string& b,
                  const std::string& d) {
    if (word == "$A") return a;
    if (word == "$B") return b;
    if (word == "$D") return d;
    return word;
}
std::string fingerprint(Server& s, const std::vector<std::string>& keys) {
    std::string out;
    for (const auto& k : keys) out += local(s, {"DUMP", k}) + "|";
    return out;
}
void sweep_one(Server& s, const Probe& p, unsigned index, bool split) {
    const std::string tag = "w" + std::to_string(index) + (split ? "x" : "l");
    const auto a = key_on(s, 2, (tag + "a").c_str());
    const auto b = key_on(s, split ? 3 : 2, (tag + "b").c_str());
    const auto d = key_on(s, split ? 4 : 2, (tag + "d").c_str());
    for (const Args& seed : p.seeds) {
        Args args;
        for (const auto& w : seed) args.push_back(subst(w, a, b, d));
        local(s, std::move(args));
    }
    const auto before = fingerprint(s, {a, b, d});
    Args child;
    for (const auto& w : p.child) child.push_back(subst(w, a, b, d));
    static uint64_t id = 900;
    Client c{-1};
    c.set_id(++id);
    require(drive(s,c, {"MULTI"}) == "+OK\r\n", "MULTI");
    const auto queued = drive(s,c, child);
    const auto exec = drive(s,c, {"EXEC"});
    const auto after = fingerprint(s, {a, b, d});
    const bool rejected = queued != "+QUEUED\r\n" || exec.starts_with("-") ||
                          exec.starts_with("*1\r\n-");
    const bool changed = before != after;
    check(rejected && !changed,
          std::string("sweep ") + p.name + (split ? " cross" : " local") +
              (changed ? " MUTATED" : ""),
          (queued == "+QUEUED\r\n" ? exec : "queue: " + queued));
}
void sweep(Server& s) {
    const std::vector<Probe> probes = {
        {"BLMPOP negative timeout", {{"RPUSH", "$A", "v"}}, {"BLMPOP", "-1", "1", "$A", "LEFT"}},
        {"BLMPOP count 0", {{"RPUSH", "$A", "v"}}, {"BLMPOP", "0", "1", "$A", "LEFT", "COUNT", "0"}},
        {"LMPOP count 0", {{"RPUSH", "$A", "v"}}, {"LMPOP", "1", "$A", "LEFT", "COUNT", "0"}},
        {"LMPOP numkeys 2 one key", {{"RPUSH", "$A", "v"}}, {"LMPOP", "2", "$A", "LEFT"}},
        {"BZPOPMIN negative timeout", {{"ZADD", "$A", "1", "m"}}, {"BZPOPMIN", "$A", "-1"}},
        {"BZMPOP negative timeout", {{"ZADD", "$A", "1", "m"}}, {"BZMPOP", "-1", "1", "$A", "MIN"}},
        {"ZMPOP bad direction", {{"ZADD", "$A", "1", "m"}}, {"ZMPOP", "1", "$A", "SIDEWAYS"}},
        {"XREAD BLOCK negative", {{"XADD", "$A", "1-0", "f", "v"}},
         {"XREAD", "BLOCK", "-1", "STREAMS", "$A", "0"}},
        {"LMOVE bad destination side", {{"RPUSH", "$A", "v"}}, {"LMOVE", "$A", "$B", "LEFT", "SIDEWAYS"}},
        {"BLMOVE bad source side", {{"RPUSH", "$A", "v"}},
         {"BLMOVE", "$A", "$B", "SIDEWAYS", "RIGHT", "0"}},
        {"BLMOVE non-numeric timeout", {{"RPUSH", "$A", "v"}},
         {"BLMOVE", "$A", "$B", "LEFT", "RIGHT", "soon"}},
        {"SMOVE wrong type dest", {{"SADD", "$A", "m"}, {"SET", "$B", "x"}}, {"SMOVE", "$A", "$B", "m"}},
        {"SINTERCARD negative limit", {{"SADD", "$A", "m"}, {"SADD", "$B", "m"}},
         {"SINTERCARD", "2", "$A", "$B", "LIMIT", "-1"}},
        {"SINTERSTORE wrong type src", {{"SADD", "$A", "m"}, {"SET", "$B", "x"}},
         {"SINTERSTORE", "$D", "$A", "$B"}},
        {"ZUNIONSTORE short weights", {{"ZADD", "$A", "1", "m"}, {"ZADD", "$B", "2", "n"}},
         {"ZUNIONSTORE", "$D", "2", "$A", "$B", "WEIGHTS", "1"}},
        {"ZUNIONSTORE bad aggregate", {{"ZADD", "$A", "1", "m"}, {"ZADD", "$B", "2", "n"}},
         {"ZUNIONSTORE", "$D", "2", "$A", "$B", "AGGREGATE", "AVG"}},
        {"ZRANGESTORE bad lex", {{"ZADD", "$A", "0", "m"}}, {"ZRANGESTORE", "$D", "$A", "0", "-1", "BYLEX"}},
        {"BITOP NOT two sources", {{"SET", "$A", "x"}, {"SET", "$B", "y"}}, {"BITOP", "NOT", "$D", "$A", "$B"}},
        {"BITOP bad op", {{"SET", "$A", "x"}, {"SET", "$B", "y"}}, {"BITOP", "NAND", "$D", "$A", "$B"}},
        {"COPY db out of range", {{"SET", "$A", "x"}}, {"COPY", "$A", "$B", "DB", "99"}},
        {"COPY db not integer", {{"SET", "$A", "x"}}, {"COPY", "$A", "$B", "DB", "x"}},
        {"COPY bad option", {{"SET", "$A", "x"}}, {"COPY", "$A", "$B", "NOPE"}},
        {"RENAME missing source", {{"SET", "$B", "x"}}, {"RENAME", "$A", "$B"}},
        {"MOVE db out of range", {{"SET", "$A", "x"}}, {"MOVE", "$A", "99"}},
        {"MOVE db not integer", {{"SET", "$A", "x"}}, {"MOVE", "$A", "x"}},
        {"MOVE same db", {{"SET", "$A", "x"}}, {"MOVE", "$A", "0"}},
        {"GEOSEARCHSTORE negative radius", {{"GEOADD", "$A", "13.36", "38.11", "m"}},
         {"GEOSEARCHSTORE", "$D", "$A", "FROMMEMBER", "m", "BYRADIUS", "-1", "m", "ASC"}},
        {"SORT STORE bad limit", {{"RPUSH", "$A", "3", "1"}},
         {"SORT", "$A", "LIMIT", "0", "x", "STORE", "$D"}},
        {"MSETNX odd pairs", {}, {"MSETNX", "$A", "1", "$B"}},
        {"LCS bad option", {{"SET", "$A", "x"}, {"SET", "$B", "y"}}, {"LCS", "$A", "$B", "NOPE"}},
        {"SUNIONSTORE wrong type src", {{"SADD", "$A", "m"}, {"RPUSH", "$B", "x"}},
         {"SUNIONSTORE", "$D", "$A", "$B"}},
        {"ZINTERCARD negative limit", {{"ZADD", "$A", "1", "m"}, {"ZADD", "$B", "1", "m"}},
         {"ZINTERCARD", "2", "$A", "$B", "LIMIT", "-1"}},
    };
    // Valid COPY options on one shard: the copy must honour REPLACE and must not land in the
    // caller's database when DB names another one (the fixture client is in database 0).
    for (bool split : {false, true}) {
        const std::string shape = split ? " cross" : " local";
        const auto a = key_on(s, 5, split ? "cra" : "cla");
        const auto b = key_on(s, split ? 6 : 5, split ? "crb" : "clb");
        local(s, {"SET", a, "new"});
        local(s, {"SET", b, "old"});
        const auto replaced = one(s, {"COPY", a, b, "REPLACE"});
        const auto value = local(s, {"GET", b});
        check(replaced == ":1\r\n" && value == "$3\r\nnew\r\n", "COPY REPLACE" + shape,
              replaced + " GET " + value);
        local(s, {"DEL", b});
        const auto other = one(s, {"COPY", a, b, "DB", "1"});
        const auto here = local(s, {"EXISTS", b});
        check(other == ":1\r\n" && here == ":0\r\n", "COPY DB 1 leaves db0" + shape,
              other + " EXISTS(db0) " + here);
        if (split) continue;
        const auto m = key_on(s, 7, "mva");
        local(s, {"SET", m, "x"});
        const auto moved = one(s, {"MOVE", m, "1"});
        const auto left = local(s, {"EXISTS", m});
        check(moved == ":1\r\n" && left == ":0\r\n", "MOVE 1 removes from db0",
              moved + " EXISTS(db0) " + left);
    }
    for (unsigned i = 0; i < probes.size(); ++i)
        for (bool split : {false, true}) {
            std::fflush(stdout);
            const pid_t pid = fork();
            require(pid >= 0, "fork");
            if (pid == 0) {
                failures = 0;
                sweep_one(s, probes[i], i, split);
                std::fflush(stdout);
                _exit(failures ? 1 : 0);
            }
            int status = 0;
            require(waitpid(pid, &status, 0) == pid, "waitpid");
            if (WIFSIGNALED(status)) {
                ++failures;
                std::printf("FAIL sweep %s %s -> CRASH signal %d\n", probes[i].name,
                            split ? "cross" : "local", WTERMSIG(status));
            } else if (WEXITSTATUS(status)) {
                ++failures;
            }
        }
}
// Inspect an actual unpublished EXEC and release through the abort path. A child
// error must leave no inputs to claims, WATCH signalling or the AOF write set.
template <class Check>
void inspect_child(Server& s, const Args& args, Check inspect) {
    Client c{-1};
    c.set_id(720);
    require(drive(s,c, {"MULTI"}) == "+OK\r\n", "inspect MULTI");
    require(drive(s,c, args) == "+QUEUED\r\n", "inspect queue");
    Request exec({"EXEC"});
    MultiExecState* state = nullptr;
    require(multi_handle_io(s, c, exec.op, 0, state) == MultiIoAction::Dispatch && state &&
                c.multi_session()->pending == state && state->commands.size() == 1,
            "inspect EXEC");
    inspect(*state, *state->commands[0]);
    c.multi_session()->pending = nullptr;
    multi_abandon_unpublished(state);
}

std::string ordinary_error(Server& s, Args args) {
    Request request(std::move(args));
    BlockingState block;
    if (blocking_classify(request.op, block.kind)) {
        uint32_t first, count, timeout;
        require(!blocking_validate(request.op, block, first, count, timeout), "blocking rejection");
    } else {
        ScatterDispatch dispatch;
        ScatterArenaPool pool;
        require(xshard_prepare(s, request.op, pool, 0, 710, dispatch, false) ==
                    ScatterPrepare::Error, "ordinary rejection");
    }
    require(request.reply().starts_with("-ERR "), "ordinary error bytes");
    return request.reply();
}

void pel_before_decision(Server& s) {
    const auto key = key_on(s, 0, "pending");
    const auto other = key_on(s, 1, "pending-peer");
    require(s.worker_of_shard(0) != s.worker_of_shard(1), "distinct owners");
    require(one(s, {"XADD", key, "1-0", "f", "v"}) == "$3\r\n1-0\r\n", "PEL seed");
    require(one(s, {"XGROUP", "CREATE", key, "streams", "0"}) == "+OK\r\n", "PEL group");
    const Args read{"XREADGROUP", "GROUP", "streams", "consumer", "STREAMS", key, ">"};
    bool declared = false;
    inspect_child(s, read, [&](const MultiExecState& state, const MultiCommand&) {
        declared = state.write_keys.size() == 1 && state.write_keys[0].key == key;
    });
    if (!declared) {
        check(false, "pre-decision PEL", "unclaimed stream");
        return;
    }
    for (unsigned i = 0; i < s.nthreads(); ++i)
        require(s.thread(i).init_task_inbox_local_fused(), "owner inbox");
    PublishedExec exec(s, {read, {"SET", other, "peer"}});
    auto& state = *exec.state;
    state.debug_fanout_lead = 0;
    state.debug_fanout_deadline = UINT64_MAX;
    for (size_t turn = 0; !state.commands.front()->finished && turn <= exec.tasks.size(); ++turn)
        exec.step();
    require(state.commands.front()->finished && !state.decision.epoch.load() &&
                !state.decision.aborted.load(), "XREADGROUP ran before decision");
    const auto before = local(s, {"XPENDING", key, "streams"});
    const auto result = exec.finish();
    revive(s);
    const auto after = one(s, {"XPENDING", key, "streams"});
    check(before.starts_with("*4\r\n:0\r\n") && after.starts_with("*4\r\n:1\r\n") &&
              result.starts_with("*2\r\n*1\r\n") && result.ends_with("+OK\r\n"),
          "pre-decision PEL", before + after);
}
std::string ordinary(Server& s, const Args& args);
void errors(Server& s, bool split) {
    const auto a = key_on(s, 2, "err-from"), b = key_on(s, split ? 3 : 2, "err-to");
    const auto sibling = key_on(s, 4, "sibling");
    const auto shape = split ? " cross" : " local";
    for (const auto& args : std::vector<Args>{
             {"BLMOVE", a, b, "LEFT", "RIGHT", "-1"},
             {"BLMOVE", a, b, "LEFT", "RIGHT", "soon"},
             {"BRPOPLPUSH", a, b, "-1"}, {"BRPOPLPUSH", a, b, "soon"},
             {"BRPOPLPUSH", a, b, "1e100"},
             {"BLMOVE", a, b, "bad", "RIGHT", "-1"},
             {"LMOVE", a, b, "LEFT", "bad"}, {"LMOVE", a, b, "bad", "LEFT"},
             {"COPY", a, b, "DB", "2147483648"}, {"COPY", a, b, "DB", "-1"},
             {"COPY", a, b, "REPLACE", "DB", "invalid"}, {"COPY", a, b, "DB"},
             {"BITOP", "NOT", b, a, a}, {"BITOP", "NAND", b, a},
             {"XREADGROUP", "GROUP", "STREAMS", "x", "COUNT", "bad", "STREAMS", a, ">"},
             {"XREADGROUP", "GROUP", "STREAMS", "x", "STREAMS", a, "invalid"},
             {"XREAD", "STREAMS", a, b, "0", "invalid"}}) {
        local(s, {"DEL", a});
        local(s, {"DEL", b});
        local(s, {"DEL", sibling});
        if (args[0] == "BITOP" || args[0] == "COPY")
            require(local(s, {"SET", a, "source"}) == "+OK\r\n", "string seed");
        else
            require(local(s, {"LPUSH", a, "v"}) == ":1\r\n", "list seed");
        // XREADGROUP checks the key and group before its cursor. A bad option still fails at
        // parse time, but a bad cursor reaches the owner and finds the list seeded above.
        const bool owner_error = args[0] == "XREADGROUP" && args.back() == "invalid";
        const std::string expected = owner_error ? ordinary(s, args) : ordinary_error(s, args);
        if (owner_error) require(expected.starts_with("-WRONGTYPE "), "type before cursor");
        bool declared = false;
        inspect_child(s, args, [&](const MultiExecState& state, const MultiCommand& child) {
            if (owner_error) {
                declared = child.kind != MultiCommandKind::Prebuilt && child.key_args.size() == 1 &&
                           state.write_keys.size() == 1 && state.write_keys[0].key == a;
                return;
            }
            declared = child.kind == MultiCommandKind::Prebuilt && !child.scatter &&
                        child.key_args.empty() && child.key_shards.empty() &&
                        state.write_keys.empty() &&
                        std::all_of(state.claims.begin(), state.claims.end(),
                                    [](const auto& claims) { return claims.empty(); });
        });
        const auto before = fingerprint(s, {a, b});
        Client watcher{-1}, client{-1};
        watcher.set_id(711);
        client.set_id(712);
        for (const auto& key : {a, b})
            require(s.shard(sid(s, key)).watch_add(slice(key), &watcher, watcher.watch_generation()),
                    "watch both endpoints");
        require(drive(s,client, {"MULTI"}) == "+OK\r\n", "sibling MULTI");
        require(drive(s,client, args) == "+QUEUED\r\n", "bad child queued");
        require(drive(s,client, {"SET", sibling, "ok"}) == "+QUEUED\r\n", "sibling queued");
        const auto reply = drive(s,client, {"EXEC"});
        check(declared && !watcher.watch_dirty() && fingerprint(s, {a, b}) == before &&
                  reply == "*2\r\n" + expected + "+OK\r\n" &&
                  local(s, {"GET", sibling}) == "$2\r\nok\r\n",
              args[0] + shape + " child isolation", reply);
        for (const auto& key : {a, b})
            s.shard(sid(s, key)).watch_remove(slice(key), &watcher, watcher.watch_generation());
    }
}

// The audit sweep above only asks for a rejection. This one asks for the exact
// ordinary answer: every malformed multi-key child must return, on both
// placements, the bytes the same command returns outside MULTI. The expected
// text comes from the ordinary dispatch path itself, never from this table.
// Each probe runs in a forked child: some of these index past argv on the base.
std::string ordinary(Server& s, const Args& args) {
    Request request(args);
    BlockingState block;
    if (blocking_classify(request.op, block.kind) && !name_is(request.op, "XREAD") &&
        !name_is(request.op, "XREADGROUP")) {
        uint32_t first, count, timeout;
        require(!blocking_validate(request.op, block, first, count, timeout), "blocking rejection");
        return request.reply();
    }
    ScatterDispatch dispatch;
    ScatterArenaPool pool;
    Client client{-1};
    client.set_id(714);
    const auto prepared =
        xshard_prepare(s, request.op, pool, 0, client.id(), dispatch, false, &client);
    if (prepared == ScatterPrepare::Error) return request.reply();
    if (prepared == ScatterPrepare::Ready) {
        // Refused by an owner, not by the parser. EXEC lowers that shape into
        // this same gather, so only its one-shard form can disagree.
        xshard_abandon_unpublished(dispatch.state, pool, 0);
        return {};
    }
    require(prepared == ScatterPrepare::NotScatter, "ordinary preparation");
    require(request.op.shard >= 0, "local fast path names its owner");
    Shard& shard = s.shard(request.op.shard);
    shard.set_cached_now_ms(now_realtime_ms());
    request.op.spec->handler(shard, request.op);
    return request.reply();
}
void parity(Server& s) {
    struct Case {
        Args seed_a, seed_b, child;
    };
    const Args str_a{"SET", "$A", "x"}, str_b{"SET", "$B", "y"};
    const Args set_a{"SADD", "$A", "m"}, set_b{"SADD", "$B", "m"};
    const Args zset_a{"ZADD", "$A", "1", "m"}, zset_b{"ZADD", "$B", "1", "m"};
    const Args list_a{"RPUSH", "$A", "v"};
    const Args geo_a{"GEOADD", "$A", "13.36", "38.11", "m"};
    const std::vector<Case> cases = {
        {set_a, set_b, {"SINTERCARD", "0", "$A", "$B"}},
        {set_a, set_b, {"SINTERCARD", "-1", "$A", "$B"}},
        {set_a, set_b, {"SINTERCARD", "two", "$A", "$B"}},
        {set_a, set_b, {"SINTERCARD", "5", "$A", "$B"}},
        {set_a, set_b, {"SINTERCARD", "4294967298", "$A", "$B"}},
        {set_a, set_b, {"SINTERCARD", "2", "$A", "$B", "$A"}},
        {set_a, set_b, {"SINTERCARD", "2", "$A", "$B", "LIMIT"}},
        {set_a, set_b, {"SINTERCARD", "2", "$A", "$B", "LIMIT", "-1"}},
        {set_a, set_b, {"SINTERCARD", "2", "$A", "$B", "LIMIT", "x"}},
        {set_a, set_b, {"SINTERCARD", "2", "$A", "$B", "LIMIT", "1", "$A"}},
        {zset_a, zset_b, {"ZINTERCARD", "0", "$A", "$B"}},
        {zset_a, zset_b, {"ZINTERCARD", "5", "$A", "$B"}},
        {zset_a, zset_b, {"ZINTERCARD", "2", "$A", "$B", "LIMIT", "-1"}},
        {zset_a, zset_b, {"ZUNION", "5", "$A", "$B"}},
        {zset_a, zset_b, {"ZUNION", "2", "$A", "$B", "WEIGHTS", "1"}},
        {zset_a, zset_b, {"ZUNION", "2", "$A", "$B", "WEIGHTS", "1", "x"}},
        {zset_a, zset_b, {"ZUNION", "2", "$A", "$B", "AGGREGATE", "AVG"}},
        {zset_a, zset_b, {"ZDIFF", "2", "$A", "$B", "WEIGHTS", "1", "1"}},
        {zset_a, zset_b, {"ZUNIONSTORE", "$D", "0", "$A", "$B"}},
        {zset_a, zset_b, {"ZUNIONSTORE", "$D", "5", "$A", "$B"}},
        {zset_a, zset_b, {"ZUNIONSTORE", "$D", "2", "$A", "$B", "WITHSCORES"}},
        {zset_a, zset_b, {"ZDIFFSTORE", "$D", "2", "$A", "$B", "AGGREGATE", "MIN"}},
        {list_a, {}, {"LMPOP", "0", "$A", "LEFT"}},
        {list_a, {}, {"LMPOP", "9", "$A", "LEFT"}},
        {list_a, {}, {"LMPOP", "1", "$A", "MIDDLE"}},
        {list_a, {}, {"LMPOP", "1", "$A", "LEFT", "COUNT"}},
        {list_a, {}, {"LMPOP", "1", "$A", "LEFT", "COUNT", "0"}},
        {list_a, {}, {"LMPOP", "1", "$A", "LEFT", "COUNT", "1", "COUNT", "1"}},
        {zset_a, {}, {"ZMPOP", "0", "$A", "MIN"}},
        {zset_a, {}, {"ZMPOP", "1", "$A", "MIN", "COUNT", "-1"}},
        {zset_a, {}, {"ZRANGESTORE", "$D", "$A", "0", "-1", "LIMIT", "0", "1"}},
        {zset_a, {}, {"ZRANGESTORE", "$D", "$A", "x", "-1"}},
        {zset_a, {}, {"ZRANGESTORE", "$D", "$A", "x", "1", "BYSCORE"}},
        {zset_a, {}, {"ZRANGESTORE", "$D", "$A", "0", "-1", "NOPE"}},
        {geo_a, {}, {"GEOSEARCHSTORE", "$D", "$A", "FROMMEMBER", "m", "BYRADIUS", "-1", "m"}},
        {geo_a, {}, {"GEOSEARCHSTORE", "$D", "$A", "FROMMEMBER", "m", "BYBOX", "1", "m"}},
        {geo_a, {}, {"GEOSEARCHSTORE", "$D", "$A", "FROMMEMBER", "m", "BYRADIUS", "1", "q"}},
        {geo_a, {}, {"GEOSEARCHSTORE", "$D", "$A", "FROMMEMBER", "gone", "BYRADIUS", "1", "m"}},
        {geo_a, {}, {"GEOSEARCHSTORE", "$D", "$A", "FROMMEMBER", "m", "BYRADIUS", "1", "m", "WITHDIST"}},
        {geo_a, {}, {"GEORADIUSBYMEMBER", "$A", "m", "1", "m", "STORE"}},
        {geo_a, {}, {"GEORADIUSBYMEMBER", "$A", "m", "1", "q", "STORE", "$D"}},
        {geo_a, {}, {"GEORADIUSBYMEMBER", "$A", "m", "1", "m", "WITHDIST", "STORE", "$D"}},
        {geo_a, {}, {"GEORADIUS", "$A", "13", "x", "1", "m", "STORE", "$D"}},
        {geo_a, {}, {"GEORADIUS", "$A", "13", "38", "1", "m", "COUNT", "0", "STORE", "$D"}},
        {str_a, str_b, {"LCS", "$A", "$B", "LEN", "IDX"}},
        {str_a, str_b, {"LCS", "$A", "$B", "MINMATCHLEN", "x"}},
        {str_a, str_b, {"LCS", "$A", "$B", "IDX", "MINMATCHLEN"}},
        {str_a, str_b, {"BITOP", "NOT", "$D", "$A", "$B"}},
        {str_a, str_b, {"BITOP", "NAND", "$D", "$A", "$B"}},
        {str_a, str_b, {"COPY", "$A", "$B", "DB"}},
        {str_a, str_b, {"COPY", "$A", "$B", "REPLACE", "REPLACE", "NOPE"}},
        {str_a, str_b, {"COPY", "$A", "$B", "REPLACE", "DB", "16"}},
        {str_a, str_b, {"COPY", "$A", "$B", "REPLACE", "DB", "-1"}},
        {str_a, str_b, {"COPY", "$A", "$B", "REPLACE", "DB", "2147483648"}},
        {str_a, str_b, {"COPY", "$A", "$B", "REPLACE", "DB", "x"}},
        {str_a, str_b, {"MSET", "$A", "1", "$B"}},
        {str_a, str_b, {"MSETNX", "$A", "1", "$B"}},
        {list_a, {}, {"LMOVE", "$A", "$B", "UP", "DOWN"}},
        {list_a, {}, {"LMOVE", "$A", "$B", "LEFT", "DOWN"}},
        {list_a, {}, {"BLMOVE", "$A", "$B", "UP", "RIGHT", "-1"}},
        {list_a, {}, {"BLMOVE", "$A", "$B", "LEFT", "RIGHT", "-1"}},
        {list_a, {}, {"BLMOVE", "$A", "$B", "LEFT", "RIGHT", "nan"}},
        {list_a, {}, {"BLMOVE", "$A", "$B", "LEFT", "RIGHT", "1e100"}},
        {list_a, {}, {"BRPOPLPUSH", "$A", "$B", "-0.5"}},
        {list_a, {}, {"BRPOPLPUSH", "$A", "$B", "soon"}},
        {list_a, {}, {"SORT", "$A", "LIMIT", "0", "STORE", "$D"}},
        {list_a, {}, {"SORT", "$A", "BY", "STORE", "$D"}},
        {list_a, {}, {"SORT", "$A", "ALPHA", "STORE"}},
        {list_a, {}, {"SORT_RO", "$A", "STORE", "$D"}},
        {{}, {}, {"XREAD", "STREAMS", "$A", "$B", "0"}},
        {{}, {}, {"XREAD", "STREAMS", "$A", "$B", "0", "bad"}},
        {{}, {}, {"XREAD", "COUNT", "x", "STREAMS", "$A", "0"}},
        {{}, {}, {"XREAD", "BLOCK", "-1", "STREAMS", "$A", "0"}},
        {{}, {}, {"XREADGROUP", "GROUP", "streams", "c", "STREAMS", "$A"}},
        {{}, {}, {"XREADGROUP", "GROUP", "g", "streams", "STREAMS", "$A", "bad"}},
        {{}, {}, {"XREADGROUP", "GROUP", "g", "c", "COUNT", "x", "STREAMS", "$A", ">"}},
        {{}, {}, {"XREADGROUP", "GROUP", "g", "c", "STREAMS", "$A", "$B", ">", ">"}},
        {{}, {}, {"XREADGROUP", "GRUOP", "g", "c", "STREAMS", "$A", ">"}},
    };
    for (unsigned i = 0; i < cases.size(); ++i)
        for (bool split : {false, true}) {
            const std::string tag = "p" + std::to_string(i) + (split ? "x" : "l");
            const auto a = key_on(s, 9, (tag + "a").c_str());
            const auto b = key_on(s, split ? 10 : 9, (tag + "b").c_str());
            const auto d = key_on(s, split ? 11 : 9, (tag + "d").c_str());
            Args child;
            for (const auto& w : cases[i].child) child.push_back(subst(w, a, b, d));
            std::string name = "parity";
            for (const auto& w : cases[i].child) name += " " + w;
            name += split ? " cross" : " local";
            std::fflush(stdout);
            const pid_t pid = fork();
            require(pid >= 0, "fork");
            if (pid == 0) {
                failures = 0;
                for (const Args& seed : {cases[i].seed_a, cases[i].seed_b}) {
                    if (seed.empty()) continue;
                    Args args;
                    for (const auto& w : seed) args.push_back(subst(w, a, b, d));
                    require(!local(s, std::move(args)).starts_with("-"), "parity seed");
                }
                const auto before = fingerprint(s, {a, b, d});
                const auto expected = ordinary(s, child);
                if (expected.empty()) {
                    require(split, "one shard never gathers a malformed command");
                    std::printf("OWNER %s\n", name.c_str());
                    std::fflush(stdout);
                    _exit(0);
                }
                require(expected.starts_with("-"), "the ordinary path rejects this probe");
                Client client{-1};
                client.set_id(716);
                require(drive(s,client, {"MULTI"}) == "+OK\r\n", "parity MULTI");
                const auto queued = drive(s,client, child);
                const auto reply = drive(s,client, {"EXEC"});
                // A queue-time refusal (arity) is Redis's own EXECABORT contract.
                const bool refused = queued.starts_with("-") && reply.starts_with("-EXECABORT");
                const bool same = refused || reply == "*1\r\n" + expected;
                check(same && before == fingerprint(s, {a, b, d}), name,
                      same ? reply : reply + " expected " + expected);
                std::fflush(stdout);
                _exit(failures ? 1 : 0);
            }
            int status = 0;
            require(waitpid(pid, &status, 0) == pid, "waitpid");
            if (WIFSIGNALED(status)) {
                ++failures;
                std::printf("FAIL %s -> CRASH signal %d\n", name.c_str(), WTERMSIG(status));
            } else if (WEXITSTATUS(status))
                ++failures;
        }
}

void stream_edges(Server& s, bool split) {
    const int home = sid(s, "STREAMS"), other = split ? (home + 1) % s.nshards() : home;
    const auto a = key_on(s, home, split ? "sa" : "la"), b = key_on(s, other, split ? "sb" : "lb");
    const std::string shape = split ? " cross" : " local";
    for (const auto& k : {a, b})
        require(one(s, {"XADD", k, "1-0", "f", "v"}) == "$3\r\n1-0\r\n", "stream seed");
    for (auto [group, consumer] : {std::pair{"StReAmS", "consumer"}, {"ordinary", "STREAMS"},
                                    {"STREAMS", "sTrEaMs"}}) {
        const Args child{"xreadgroup", "group", group, consumer, "COUNT", "1", "sTrEaMs", b, ">"};
        require(one(s, {"XGROUP", "CREATE", b, group, "0"}) == "+OK\r\n", "group seed");
        bool declared = false;
        inspect_child(s, child, [&](const MultiExecState& state, const MultiCommand& cmd) {
            declared = cmd.key_args == std::vector<uint32_t>{7} &&
                       cmd.key_shards == std::vector<int32_t>{other} &&
                       state.write_keys.size() == 1 && state.write_keys[0].key == b &&
                       state.write_keys[0].shard == other && state.shards.size() == 1 &&
                       state.shards.front() == other && state.claims.size() == 1 &&
                       state.claims.front().size() == 1 && state.claims.front()[0].key.slice().sv() == b;
        });
        check(declared, "XREADGROUP" + shape + " identity", std::string(group) + "/" + consumer);
        if (!declared) continue;  // already red, never issue an undeclared write
        const auto result = one(s, child);
        const auto pending = one(s, {"XPENDING", b, group});
        check(result.starts_with("*1\r\n") && pending.starts_with("*4\r\n:1\r\n") &&
                  pending.find(consumer) != std::string::npos, "PEL" + shape, pending);
    }
    for (bool resp3 : {false, true}) {
        auto read = [&](Args args) {
            Client c{-1};
            c.set_id(715);
            c.set_resp3(resp3);
            require(drive(s,c, {"MULTI"}) == "+OK\r\n", "stream MULTI");
            require(drive(s,c, args) == "+QUEUED\r\n", "stream queued");
            return drive(s,c, {"EXEC"});
        };
        const std::string header = resp3 ? "*1\r\n%2\r\n" : "*1\r\n*2\r\n";
        const auto ready = read({"XREAD", "BLOCK", "0", "STREAMS", b, a, "0", "0"});
        check(ready.starts_with(header) && ready.find(b) < ready.find(a) &&
                  ready.find(a) != std::string::npos, "XREAD BLOCK" + shape, ready);
        const auto dup = read({"XREAD", "STREAMS", a, a, "0", "0"});
        check(dup.starts_with(header) && dup.find(a) != dup.rfind(a), "XREAD duplicate" + shape, dup);
        const auto nil = read({"XREAD", "BLOCK", "0", "STREAMS", a, b, "1-0", "1-0"});
        check(nil == (resp3 ? "*1\r\n_\r\n" : "*1\r\n*-1\r\n"), "XREAD nil" + shape, nil);
    }
}
}

int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.databases = 16;
    cfg.shards = 16;
    cfg.key_lb = cfg.client_lb = 0;
#if TOMO_STRICT_BUILD
    cfg.strict_order = true;
#endif
    Server s;
    require(s.prepare_boot(cfg) && s.init(cfg), "owner state");
    command_bind_server(&s);
    std::string error;
    require(acl_initialize(s, cfg, error), "default ACL");
    if (argc == 2 && std::string_view(argv[1]) == "edges") {
        pel_before_decision(s);
        for (bool split : {false, true}) {
            errors(s, split);
            stream_edges(s, split);
        }
        release_records(s);
        std::printf("%u failed assertions\n", failures);
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "parity") {
        parity(s);
        std::printf("%u failed assertions\n", failures);
        return failures ? 1 : 0;
    }
    require(argc == 1, "expected no arguments, edges or parity");
    for (bool split : {false, true}) moves(s, split);
    for (bool split : {false, true}) streams(s, split);
    release_records(s);
    revive(s);
    sweep(s);
    std::printf("%u failed assertions\n", failures);
    return failures ? 1 : 0;
}
