// U1/U2/U5: real hash handlers, visitor and cache, no listener or worker threads.
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>
#include "src/core/shard.h"
#include "src/core/config.h"
#include "src/cmd/command.h"
#include "src/cmd/t_hash_readlocal.h"
#include "src/cmd/t_hash_ttl.h"
#include "src/exec/op.h"
#include "src/net/resp.h"

using namespace tomo;
static void require(bool ok, const char* why) {
    if (!ok) { std::fprintf(stderr, "FAIL rlhash: %s\n", why); std::exit(1); }
}
static Slice slice(const std::string& s) { return {s.data(), static_cast<uint32_t>(s.size())}; }
static const CommandSpec* row(const char* name, bool armed) {
    const CommandTable tables[] = {armed ? hash_command_table_read_local() : hash_command_table(),
                                  armed ? hash_ttl_command_table_read_local() : hash_ttl_command_table()};
    for (auto t : tables)
        for (size_t i = 0; i < t.size; ++i)
            if (!std::strcmp(t.specs[i].name, name)) return t.specs + i;
    return command_lookup(Slice(name));
}
static void args(Op& op, const std::vector<std::string>& values, bool armed = true, bool resp3 = false) {
    op.reset<false>();
    for (const auto& a : values) require(op.push_arg(slice(a)), "argument storage");
    op.spec = row(values[0].c_str(), armed);
    require(op.spec != nullptr, "registered row");
    op.hash = FlatStore::hash_key(op.key());
    op.shard = 0;
    if (resp3) op.mark_resp3();
}
struct Fixture {
    struct Retired { void* owner; void* payload; size_t size; ReadLocalRetireSink::ReclaimFn reclaim; };
    KvBlockCache blocks;
    std::vector<Retired> retired;
    Shard shard;
    explicit Fixture(uint32_t slots = 256) {
        shard.init(nullptr, 0, 0, kNumBuckets, 0, TypeLimits{}, StreamLimits{});
        shard.set_cached_now_ms(1000);
        auto& s = shard.store();
        require(s.prepare_read_local(), "prepare store");
        require(s.prepare_read_local_hash_views(slots), "prepare view cache");
        s.configure_read_local(true, {this, [](void* ctx, void* owner, void* payload, size_t size,
                                              ReadLocalRetireSink::ReclaimFn reclaim) {
            auto& f = *static_cast<Fixture*>(ctx);
            for (const auto& old : f.retired) require(old.payload != payload, "unique retire payload");
            f.retired.push_back({owner, payload, size, reclaim});
        }, &blocks});
    }
    void reclaim() {
        for (auto r : retired) r.reclaim(r.owner, r.payload, r.size);
        retired.clear();
    }
    ~Fixture() {
        reclaim();
        // All readers are gone. The store owns live views; deferred views were reclaimed above.
        shard.store().configure_read_local(false, {});
        shard.store().atomic_shutdown_release_records();
        blocks.release_all();
    }
    std::string command(const std::vector<std::string>& values, bool armed = true, bool resp3 = false) {
        Op op; args(op, values, armed, resp3);
        op.spec->handler(shard, op);
        return {op.reply.data(), op.reply.size()};
    }
    HashReadView* view(const std::string& key) { return shard.store().hash_view_acquire(FlatStore::hash_key(slice(key))); }
    HashViewCache& cache() { return *shard.store().hash_view_cache_owner(); }
    uint64_t count(HashViewCounter c) { return static_cast<const HashViewCache&>(cache()).count(c); }
    void warm(const std::string& key) {
        command({"HGETALL", key}); command({"HGETALL", key});
        require(view(key) && view(key)->key_hash == FlatStore::hash_key(slice(key)), "view admission fired");
    }
};

static void replies() {
    unsigned checks = 0;
    for (unsigned encoding = 0; encoding < 3; ++encoding) {
        Fixture f;
        const std::string key = "encoding-" + std::to_string(encoding);
        std::vector<std::string> put{"HSET", key, "", "", std::string("f\0\r\n", 4), std::string("v\0\r\n", 4)};
        const unsigned count = encoding == 0 ? 2 : 8;
        for (unsigned i = 0; i < count; ++i) {
            put.push_back("field" + std::to_string(i));
            put.push_back(std::string(encoding == 0 ? 3 : encoding == 1 ? 32 : 100, 'a' + i));
        }
        f.command(put);
        f.warm(key);
        const auto* v = f.view(key);
        const KvObj* source = v->source;
        require(encoding ? source->encoding() == Enc::Extern : source->encoding() == Enc::Compact,
                "requested embedded/external representation exists");
        if (encoding)
            require(static_cast<const HashVal*>(source->external_ptr())->encoding() ==
                        (encoding == 1 ? CollectionEncoding::Compact : CollectionEncoding::Hashtable),
                    "requested compact/hashtable representation exists");
        const std::vector<std::vector<std::string>> commands{
            {"HGETALL", key}, {"HKEYS", key}, {"HVALS", key}, {"HLEN", key},
            {"HGET", key, "field0"}, {"HGET", key, "absent"}, {"HGET", key, ""},
            {"HGET", key, std::string("f\0\r\n", 4)},
            {"HMGET", key, "field0", "absent", "field0", ""},
            {"HEXISTS", key, "field0"}, {"HEXISTS", key, "absent"},
            {"HSTRLEN", key, "field0"}, {"HSTRLEN", key, "absent"}};
        for (bool resp3 : {false, true})
            for (auto command : commands) {
                const auto owner = f.command(command, false, resp3);
                Op local; args(local, command, true, resp3);
                read_local_hash_reply(local, v);
                require(owner == std::string(local.reply.data(), local.reply.size()), "owner/view RESP bytes identical");
                command[1] = "not-present";
                const auto missing = f.command(command, false, resp3);
                args(local, command, true, resp3);
                read_local_hash_reply(local, nullptr);
                require(missing == std::string(local.reply.data(), local.reply.size()), "missing reply bytes identical");
                checks += 2;
            }
        // Both representation changes must invalidate through the production wrapped row.
        f.command({"HSET", key, "promote", std::string(150, 'p')});
        f.warm(key);
        require(f.view(key)->find(Slice("promote"))->value_len == 150, "promotion rebuilt current content");
    }
    std::printf("PASS rlhash U1 replies %u exact owner/view comparisons\n", checks);
}

static void caps() {
    Fixture f;
    for (unsigned fields : {128u, 129u}) {
        const auto key = "cap-" + std::to_string(fields);
        std::vector<std::string> put{"HSET", key};
        for (unsigned i = 0; i < fields; ++i) { put.push_back(std::to_string(i)); put.push_back(""); }
        f.command(put); f.command({"HGETALL", key}); f.command({"HGETALL", key});
        require(bool(f.view(key) && f.view(key)->key_hash == FlatStore::hash_key(slice(key))) == (fields == 128),
                "entry cap is exact");
    }
    f.command({"HSET", "wide", "f", std::string(4096, 'x')});
    f.command({"HGETALL", "wide"}); f.command({"HGETALL", "wide"});
    require(!f.shard.store().hash_view_present(FlatStore::hash_key(Slice("wide"))), "byte cap refused");
    require(f.count(HashViewCounter::RefusedCap) >= 2, "cap refusals observed");
    f.command({"HSET", "ttl", "f", "v"}); f.warm("ttl");
    f.command({"HPEXPIRE", "ttl", "100000", "FIELDS", "1", "f"});
    f.command({"HLEN", "ttl"}); f.command({"HLEN", "ttl"});
    require(!f.shard.store().hash_view_present(FlatStore::hash_key(Slice("ttl"))), "field TTL refuses view");
    require(f.count(HashViewCounter::RefusedTtl) > 0, "TTL refusal observed");
#ifdef TOMO_RLHASH_TEST
    for (unsigned fault = 0; fault < 3; ++fault) {
        Fixture broken;
        const unsigned count = fault == 1 ? 129 : 1;
        std::vector<std::string> put{"HSET", "refused-build"};
        for (unsigned i = 0; i < count; ++i) { put.push_back(std::to_string(i)); put.push_back("v"); }
        broken.command(put); broken.command({"HLEN", "refused-build"});
        hash_view_test_entries = fault == 0 ? 2 : fault == 1 ? 128 : -1;
        hash_view_test_extra_bytes = fault == 2 ? 1 : 0;
        require(broken.command({"HLEN", "refused-build"}) == ":" + std::to_string(count) + "\r\n",
                "refusing inconsistent view construction preserves owner reply");
        hash_view_test_entries = -1; hash_view_test_extra_bytes = 0;
        require(broken.count(fault == 1 ? HashViewCounter::RefusedCap : HashViewCounter::RefusedUnsafe) == 1,
                "inconsistent count, overflow or encoder length counted once");
        require(!broken.cache().live.load() && !broken.cache().bytes.load() && !broken.view("refused-build"),
                "refused build publishes and retains no allocation");
    }
#endif
    std::puts("PASS rlhash U1 caps and TTL refusal");
}

static void cache_tests() {
    Fixture f(16);
    f.command({"HSET", "door", "f", "old"});
    f.command({"HGET", "door", "f"}); require(!f.view("door"), "first owner read never admits");
    f.command({"HGET", "door", "f"}); require(f.view("door"), "second owner read admits");
    auto* old = f.view("door"); old->used.store(1);
    f.command({"HSET", "door", "f", "new"});
    require(f.view("door") && f.view("door") != old && f.count(HashViewCounter::Rebuilt) == 1,
            "used view replaced after write");
    require(old->find(Slice("f")) && std::string(old->items(), old->items_bytes).find("old") != std::string::npos,
            "retired view retained until explicit grace");
    // A colliding key receives a CLOCK second chance; exact source identity is still required.
    const uint64_t h = FlatStore::hash_key(Slice("door"));
    std::string collision;
    for (unsigned i = 0; i < 100000; ++i) {
        auto key = "collision-" + std::to_string(i);
        if (f.cache().index(FlatStore::hash_key(slice(key))) == f.cache().index(h)) { collision = key; break; }
    }
    require(!collision.empty(), "collision found, no skip");
    f.view("door")->used.store(1);
    f.command({"HSET", collision, "f", "other"});
    f.command({"HLEN", collision}); f.command({"HLEN", collision});
    require(f.view("door")->key_hash == h && !f.view("door")->used.load(), "CLOCK second chance fired");
    f.command({"HLEN", collision});
    require(f.view(collision)->key_hash != h && f.count(HashViewCounter::EvictedClock) == 1,
            "CLOCK replacement fired");
    require(f.cache().live.load() == 1, "collision live accounting");
    f.shard.store().hash_view_drop(FlatStore::hash_key(slice(collision)), HashViewDrop::Write);
    require(f.cache().bytes.load() == 0 && f.cache().live.load() == 0, "drop accounting balanced");
#ifdef TOMO_RLHASH_TEST
    f.command({"HSET", "oom", "f", "v"}); f.command({"HLEN", "oom"});
    hash_view_fail_allocations = 1;
    require(f.command({"HLEN", "oom"}) == ":1\r\n", "OOM cannot alter command result");
    require(hash_view_fail_allocations == 0 && f.count(HashViewCounter::RefusedOom) == 1,
            "allocation fault consumed");
    require(!f.shard.store().hash_view_present(FlatStore::hash_key(Slice("oom"))), "OOM published nothing");
#endif
    f.reclaim();
    std::puts("PASS rlhash U2 doorkeeper CLOCK collisions OOM and QSBR payload ownership");
    Fixture budget(4096);
    for (unsigned i = 0; i < 300; ++i) {
        auto key = "budget-" + std::to_string(i);
        budget.command({"HSET", key, "f", std::string(3800, 'v')});
        budget.command({"HLEN", key}); budget.command({"HLEN", key});
    }
    require(budget.cache().bytes.load() <= kHashViewStoreBudget &&
                budget.count(HashViewCounter::RefusedBudget) > 0, "per-store byte budget fired");
    budget.shard.store().hash_view_clear_all();
    require(!budget.cache().live.load() && !budget.cache().bytes.load(), "clear balances gauges");
    std::puts("PASS rlhash U2 per-store budget and clear");
}

static void config() {
    for (const char* value : {"0", "1"}) {
        Config cfg; cfg.thread_mode = ThreadMode::Fused; ConfigParseState st;
        require(parse_config_args({"--read-local", value}, cfg, st, 2, "rlhash") == 0 &&
                    validate_config(cfg) == 0, "read-local boot grammar");
        require(cfg.read_local == static_cast<uint32_t>(std::atoi(value)), "lane value preserved");
    }
    for (const char* retired : {"--read-local-hash", "--read-local-order"}) {
        Config cfg; ConfigParseState st;
        require(parse_config_args({retired, "0"}, cfg, st, 2, "rlhash") != 0,
                "retired read-local knob rejected");
    }
    Config cfg;
    require(cfg.read_local == 0 && sizeof(Config) == 624, "disarmed default and Config layout");
    Shard shard;
    shard.init(nullptr, 0, 0, kNumBuckets, 0, TypeLimits{}, StreamLimits{});
    require(!shard.store().hash_view_cache_owner(), "disarmed store allocates no hash cache");
    require(shard.store().prepare_read_local() &&
                shard.store().prepare_read_local_hash_views(kHashViewAutoSlots) &&
                shard.store().hash_view_cache_owner(), "armed lane prepares its automatic hash cache");
    static_assert(kHashViewAutoSlots == 256);
    std::puts("PASS rlhash U5 integrated read-local grammar, layout and cache allocation");
}

static void registry(bool armed) {
    require(command_registry_init(false, true, armed), "registry initialization");
    unsigned checked = 0, reads = 0, writes = 0;
    const CommandTable originals[] = {hash_command_table(), hash_ttl_command_table()};
    const CommandTable selected[] = {hash_command_table_read_local(), hash_ttl_command_table_read_local()};
    for (unsigned family = 0; family < 2; ++family) {
        require(originals[family].size == selected[family].size, "family length identical");
        for (size_t i = 0; i < originals[family].size; ++i) {
            const auto& a = originals[family].specs[i]; const auto& b = selected[family].specs[i];
            require(!std::strcmp(a.name,b.name) && a.min_arity==b.min_arity && a.max_arity==b.max_arity &&
                        a.flags==(b.flags & ~uint64_t(CmdFlags::ReadLocalHash)) && a.first_key==b.first_key &&
                        a.last_key==b.last_key && a.key_step==b.key_step && a.id==b.id,
                    "family rows equivalent");
            const auto* live = command_lookup(Slice(a.name));
            require(live && uint32_t(live->flags) == uint32_t(armed ? b.flags : a.flags),
                    "exact registry command flags (excluding boot metadata)");
            require(live->handler == (armed ? b.handler : a.handler) &&
                        live->handler_notify == (armed ? b.handler_notify : a.handler_notify),
                    "exact boot-selected handler pair");
            require(!(b.flags & CmdFlags::ReadLocalEligible), "hash never impersonates GET");
            if (a.flags & CmdFlags::Write) {
                require(a.handler != b.handler && a.handler_notify != b.handler_notify, "every write pair wrapped");
                ++writes;
            }
            if (b.flags & CmdFlags::ReadLocalHash) {
                require(a.handler != b.handler && a.handler_notify != b.handler_notify, "every read pair wrapped");
                require(command_is_read_local_special(b), "hash is special"); ++reads;
            }
            ++checked;
        }
    }
    require(reads == 8 && writes == 11, "complete read/write coverage");
    unsigned all = 0;
    for (; const auto* live = command_registry_at(all); ++all)
        require(command_hash_view_row_valid(*live, command_acl_category_mask(*live), armed),
                "aggregate registry validates every family");
    require(all > checked, "aggregate validation extends beyond the two hash families");
    const auto* hset = command_lookup(Slice("HSET"));
    CommandSpec broken = *hset;
    const auto mask = command_acl_category_mask(*hset);
    broken.name = "FUTURE-HASH-MUTATOR";
    require(!command_hash_view_row_valid(broken, mask, armed),
            "hash mutator in another family cannot bypass wrapping");
    broken = *hset;
    broken.handler = row("HSET", !armed)->handler;
    require(!command_hash_view_row_valid(broken, mask, armed), "wrong ordinary wrapper rejected");
    broken = *hset;
    broken.handler_notify = row("HSET", !armed)->handler_notify;
    require(!command_hash_view_row_valid(broken, mask, armed), "wrong notification wrapper rejected");
    require(!command_is_read_local_special(*command_lookup(Slice("GET"))) &&
                command_is_read_local_special(*command_lookup(Slice("MGET"))), "GET/MGET classification unchanged");
    std::printf("PASS rlhash U5 registry armed=%u rows=%u reads=%u writes=%u\n",armed,checked,reads,writes);
}

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "all";
    if (mode == "registry0" || mode == "registry1") { config(); registry(mode == "registry1"); return 0; }
    require(command_registry_init(false), "baseline registry");
    if (mode == "all" || mode == "view") { replies(); caps(); }
    if (mode == "all" || mode == "cache") cache_tests();
    return 0;
}
