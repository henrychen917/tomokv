// Production owner/workbench phase fixture; no sockets, workers, or IO rings.
#define main atomic_survivors_unused_main
#include "atomic_survivors_unit.cc"
#undef main
#include "src/cmd/script_allow.h"
#include <set>

namespace {
constexpr int64_t cut = 2000000000123;
std::string bare(Shard& shard, std::vector<std::string> args, const std::string& key) {
    Request r(std::move(args));
    r.op.hash = FlatStore::hash_key(slice(key));
    r.op.shard = shard.id();
    shard.pin_now_ms(cut);
    r.op.spec->handler(shard, r.op);
    require(!r.reply().starts_with("-"), r.reply().c_str());
    return r.reply();
}
void image_equal(Shard& a, Shard& b, const std::string& key) {
    ObjectImage x, y;
    const auto h = FlatStore::hash_key(slice(key));
    require(serialize_object(a.store().find_resident(h, slice(key)), x) &&
            serialize_object(b.store().find_resident(h, slice(key)), y), "serialize state");
    require(x.present == y.present && x.type == y.type && x.expire_at_ms == y.expire_at_ms &&
            x.payload == y.payload && x.entries == y.entries, "bare/script stored state equality");
}
struct Case {
    std::vector<std::string> args;
    std::string family;
};
std::vector<Case> cases() {
    std::vector<Case> out;
    auto add = [&](std::string family, std::initializer_list<const char*> args) {
        Case c{{}, family};
        for (auto* arg : args) c.args.emplace_back(arg);
        out.push_back(std::move(c));
    };
    add("s", {"BITFIELD", "@", "SET", "u8", "0", "7"});
    add("s", {"BITFIELD_RO", "@", "GET", "u8", "0"});
    add("restore", {"RESTORE-ASKING", "@", "10000", "DUMP"});
    add("s", {"SUBSTR", "@", "0", "1"});
    add("s", {"SETEX", "@", "100", "new"});
    add("s", {"PSETEX", "@", "10000", "new"});
    add("s", {"GETEX", "@", "PX", "10000"});
    add("s", {"GETDEL", "@"});
    for (auto* name : {"EXPIRE", "PEXPIRE"}) add("s", {name, "@", "10000"});
    add("s", {"EXPIREAT", "@", "3000000000"});
    add("s", {"PEXPIREAT", "@", "3000000000000"});
    for (auto* name : {"TTL", "PTTL", "EXPIRETIME", "PEXPIRETIME", "DUMP"}) add("s", {name, "@"});
    add("restore", {"RESTORE", "@", "10000", "DUMP"});
    add("h", {"HMSET", "@", "f", "new"});
    add("h", {"HRANDFIELD", "@"});
    add("h", {"HSCAN", "@", "0"});
    for (auto* name : {"HEXPIRE", "HPEXPIRE"}) add("h", {name, "@", "10000", "FIELDS", "1", "f"});
    add("h", {"HEXPIREAT", "@", "3000000000", "FIELDS", "1", "f"});
    add("h", {"HPEXPIREAT", "@", "3000000000000", "FIELDS", "1", "f"});
    for (auto* name : {"HTTL", "HPTTL", "HEXPIRETIME", "HPEXPIRETIME", "HPERSIST"})
        add("h", {name, "@", "FIELDS", "1", "f"});
    add("set", {"SPOP", "@"});
    add("set", {"SRANDMEMBER", "@"});
    add("set", {"SSCAN", "@", "0"});
    add("z", {"ZMSCORE", "@", "m"});
    add("z", {"ZRANDMEMBER", "@"});
    add("z", {"ZSCAN", "@", "0"});
    add("geo", {"GEOADD", "@", "13", "38", "new"});
    add("geo", {"GEOPOS", "@", "m"});
    add("geo", {"GEODIST", "@", "m", "m"});
    add("geo", {"GEOHASH", "@", "m"});
    add("geo", {"GEOSEARCH", "@", "FROMMEMBER", "m", "BYRADIUS", "1", "km"});
    add("stream", {"XADD", "@", "2-0", "f", "new"});
    add("stream", {"XLEN", "@"});
    add("stream", {"XRANGE", "@", "-", "+"});
    add("stream", {"XREVRANGE", "@", "+", "-"});
    add("stream", {"XDEL", "@", "1-0"});
    add("stream", {"XTRIM", "@", "MAXLEN", "0"});
    add("stream", {"XGROUP", "CREATECONSUMER", "@", "g", "new"});
    add("stream", {"XACK", "@", "g", "1-0"});
    add("stream", {"XPENDING", "@", "g"});
    add("stream", {"XCLAIM", "@", "g", "other", "0", "1-0"});
    add("stream", {"XAUTOCLAIM", "@", "g", "other", "0", "0-0"});
    add("stream", {"XSETID", "@", "2-0"});
    add("stream", {"XINFO", "STREAM", "@"});
    add("pf", {"PFCOUNT", "@"});
    add("pf", {"PFDEBUG", "TODENSE", "@"});
    add("s", {"PFSELFTEST"});
    add("s", {"OBJECT", "ENCODING", "@"});
    add("s", {"COMMAND", "COUNT"});
    add("s", {"PING"});
    add("s", {"ECHO", "hello"});
    add("s", {"TIME"});
    add("s", {"LOLWUT"});
    add("s", {"ROLE"});
    add("s", {"LASTSAVE"});
    return out;
}
void seed(Shard& shard, const std::string& key, const std::string& family) {
    bare(shard, {"DEL", key}, key);
    if (family == "s") {
        bare(shard, {"SET", key, "value"}, key);
        bare(shard, {"PEXPIRE", key, "100000"}, key);
    } else if (family == "h") {
        bare(shard, {"HSET", key, "f", "v"}, key);
        bare(shard, {"HPEXPIRE", key, "100000", "FIELDS", "1", "f"}, key);
    } else if (family == "set") bare(shard, {"SADD", key, "m"}, key);
    else if (family == "z") bare(shard, {"ZADD", key, "1", "m"}, key);
    else if (family == "geo") bare(shard, {"GEOADD", key, "13", "38", "m"}, key);
    else if (family == "pf") bare(shard, {"PFADD", key, "m"}, key);
    else if (family == "stream") {
        bare(shard, {"XADD", key, "1-0", "f", "v"}, key);
        bare(shard, {"XGROUP", "CREATE", key, "g", "0"}, key);
        bare(shard, {"XCLAIM", key, "g", "c", "0", "1-0", "FORCE"}, key);
    }
}
std::string body_for(const Case& c, const std::string& dump) {
    std::string body = "return redis.call(";
    for (size_t i = 0; i < c.args.size(); ++i) {
        if (i) body += ',';
        const auto& a = c.args[i];
        if (a == "@") body += "KEYS[1]";
        else if (a == "DUMP" && i) body += "ARGV[1]";
        else body += "'" + a + "'";
    }
    (void)dump;
    return body + ')';
}
std::string eval(Shard& shard, const std::string& body, const std::string& key,
                 const std::string& dump = {}) {
    Request r({"EVAL", body, "1", key, dump});
    shard.pin_now_ms(cut);
    r.op.spec->handler(shard, r.op);
    return r.reply();
}
void cross(Server& server, const std::string& body, const std::string& key,
           const std::string& other, const std::string& dump, const std::string& expected) {
    ScatterRun run(server, {"EVAL", body, "2", key, other, dump});
    // The reused fixture's teardown inspects every owner slot. Production only
    // constructs participating APPLY slots; explicitly construct unused slots in
    // this test-owned arena so a read-only wave cannot inspect recycled bytes.
    for (uint32_t i = 0; i < run.state->owner_slots; ++i)
        new (&run.state->owner_record_refs[i]) OwnerRecordRefs;
    run.state->now_cut_ms = cut;
    run.phase(ScriptPhase::Pin);
    run.state->script_cut = server.atomic_snapshot();
    run.phase(ScriptPhase::Read);
    run.phase(ScriptPhase::Run);
    require(run.request.reply() == expected, run.request.reply().c_str());
    run.state->script_ticket = server.atomic_commit_reserve();
    run.phase(ScriptPhase::Validate);
    require(!run.state->script_conflict.load(), "uncontended validation");
    run.state->script_apply_after_unpin = true;
    run.phase(ScriptPhase::Unpin);
    run.phase(ScriptPhase::Apply);
    require(!run.state->aborted.load() && !run.state->script_conflict.load(), "apply succeeded");
    // Model the owner-completion part of the production continuation, using
    // actual thread IDs rather than treating compact owner slots as thread IDs.
    for (uint32_t i = 0; i < run.state->nsub; ++i)
        complete_owner_record_wave(*run.state,
            server.worker_of_shard(run.state->groups[i].shard));
    run.state->epoch.store(run.state->script_ticket, std::memory_order_release);
    server.atomic_commit_publish();
}
void suite(Server& server) {
    const auto key = key_on(server, 0, "s2c-"), other = key_on(server, 1, "s2c-other-");
    Shard reference;
    reference.init_private(&server, 0, {}, {});
    auto& owner = server.shard(0);
    std::set<std::string> covered;
    for (auto c : cases()) {
        const auto name = c.args[0];
        std::fprintf(stderr, "case %s\n", name.c_str());
        covered.insert(name);
        seed(reference, key, c.family);
        seed(owner, key, c.family);
        std::string dump;
        if (c.family == "restore") {
            bare(reference, {"SET", key, "restored"}, key);
            auto wire = bare(reference, {"DUMP", key}, key);
            auto pos = wire.find("\r\n");
            dump = wire.substr(pos + 2, wire.size() - pos - 4);
            bare(reference, {"DEL", key}, key);
        }
        auto args = c.args;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "@") args[i] = key;
            else if (args[i] == "DUMP") args[i] = dump;
        }
        auto expected = name == "TIME" ? "*2\r\n$10\r\n2000000000\r\n$6\r\n123000\r\n"
                                       : bare(reference, args, key);
        const auto body = body_for(c, dump);
        const auto result = eval(owner, body, key, dump);
        require(result == expected, result.c_str());
        image_equal(reference, owner, key);
        seed(owner, key, c.family);
        cross(server, body, key, other, dump, expected);
        image_equal(reference, owner, key);
    }
    for (uint32_t i = 0; i < command_registry_size(); ++i) {
        const auto* spec = command_registry_at(i);
        if (spec->script_extended()) require(covered.contains(spec->name), spec->name);
    }
    // Safe exclusions, declaration checks, read-only enforcement and no-key forms.
    Request no_keys({"EVAL", "return redis.call('PING')", "0"});
    no_keys.op.spec->handler(owner, no_keys.op);
    require(no_keys.reply() == "+PONG\r\n", "keyless script needs no declaration");
    Request readonly({"EVAL_RO", "return redis.pcall('EXPIRE',KEYS[1],1)", "1", key});
    readonly.op.spec->handler(owner, readonly.op);
    require(readonly.reply().find("Write commands are not allowed") != std::string::npos,
            "new commands respect readonly");
    for (const char* child : {"IDLETIME", "FREQ"}) {
        const auto result = eval(owner,
            std::string("return redis.pcall('OBJECT','") + child + "',KEYS[1])", key);
        if (result.find("not allowed from scripts") == std::string::npos)
            std::fprintf(stderr, "OBJECT %s returned: %s\n", child, result.c_str());
        require(result.find("not allowed from scripts") != std::string::npos,
                "owner-only eviction diagnostics refused");
    }
    require(eval(owner, "return redis.call('XGROUP','HELP')", key).starts_with("*"),
            "subcommand HELP is keyless");
    for (const char* name : {"MGET", "MSET", "PUBLISH", "SORT", "BLPOP", "MULTI", "SELECT"}) {
        std::string body = std::string("return redis.pcall('") + name + "',KEYS[1],'v')";
        require(eval(owner, body, key).starts_with("-ERR"), name);
    }
    require(eval(owner, "return redis.pcall('EXPIRE','undeclared',1)", key).find("undeclared key") != std::string::npos,
            "new keyed commands enforce declarations");
    require(eval(owner, "return redis.call('PING')", key) == "+PONG\r\n", "keyless PING");
    cross(server, "return redis.call('TIME')", key, other, {},
          "*2\r\n$10\r\n2000000000\r\n$6\r\n123000\r\n");
    const auto stats = script_stats();
    require(stats.nested_calls && stats.frozen_time_calls && stats.unlimited_admissions,
            "mechanism counters fired");
}
}
int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.databases = kSingleDatabase ? 1 : 16;
    cfg.shards = 16;
    cfg.even_ifid = 6;
    cfg.even_ex = 2;
    cfg.key_lb = cfg.client_lb = cfg.flip_auto = 0;
    cfg.save.clear();
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "serverless owner fixture");
    command_bind_server(&server);
    std::string acl_error;
    require(acl_initialize(server, cfg, acl_error), "ACL");
    if (argc == 2 && std::string(argv[1]) == "time") {
        const auto key = key_on(server, 0, "s2c-time-");
        require(eval(server.shard(0), "return redis.call('TIME')", key) ==
                "*2\r\n$10\r\n2000000000\r\n$6\r\n123000\r\n", "frozen TIME");
    } else if (argc == 2 && std::string(argv[1]) == "admission") {
        auto& shard = server.shard(0);
        auto before = script_stats().unlimited_admissions;
        require(FunctionMemoryScope::admit(shard, {}), "unlimited owner admitted");
        require(script_stats().unlimited_admissions == before + 1, "explicit unlimited arm ran");
        Shard work;
        work.init_private(&server, 0, {}, {});
        bare(shard, {"SET", "s2c-admit", "value"}, "s2c-admit");
        shard.store().configure_maxmemory(true, 1, MaxmemoryPolicy::NoEviction, 5);
        require(!FunctionMemoryScope::admit(shard, {}) && !FunctionMemoryScope::admit(work, {}),
                "limited workbench must inspect real owner");
        require(script_stats().unlimited_admissions == before + 1, "limited admission did not bypass");
        shard.store().configure_maxmemory(false, 0, MaxmemoryPolicy::NoEviction, 5);
    } else suite(server);
    release_records(server);
    command_bind_server(nullptr);
    std::puts("s2c PASS");
}
