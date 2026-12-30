// U1/U2/U5: real hash handlers, visitor and cache, no listener or worker threads.
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <tuple>
#include <utility>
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
    explicit Fixture(uint32_t slots = 256, uint64_t limit = UINT64_MAX) {
        shard.init(nullptr, 0, 0, kNumBuckets, 0, TypeLimits{}, StreamLimits{});
        shard.set_cached_now_ms(1000);
        auto& s = shard.store();
        require(s.prepare_read_local(), "prepare store");
        require(s.prepare_read_local_hash_views(slots, UINT64_MAX, limit), "prepare view cache");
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
    // Two reads pay for it. A read of all fields in one step may add as many to the view as it has answered.
    unsigned warm(const std::string& key) {
        const unsigned fields = std::stoul(command({"HLEN", key}, false).substr(1));
        unsigned reads = 0;
        for (; !view(key); ++reads) {
            require(reads < 2 + fields / 32, "view admission fired");
            command({"HGETALL", key});
        }
        require(view(key)->key_hash == FlatStore::hash_key(slice(key)), "the view of this key");
        return reads;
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

static std::vector<std::string> hash_of(const std::string& key, unsigned fields, unsigned bytes) {
    std::vector<std::string> put{"HSET", key};
    for (unsigned i = 0; i < fields; ++i) {
        put.push_back("field" + std::to_string(i));
        put.push_back(std::string(bytes, 'v'));
    }
    return put;
}
static uint64_t held(Fixture& f) {
    const auto usage = f.cache().usage();
    return usage.physical + usage.reserved;
}

static void caps() {
    // Neither a number of fields nor a size of its own: a hash is served if its image fits.
    Fixture f(16, 256 * 1024);
    for (auto [fields, bytes] : {std::pair{10u, 100u}, {129u, 0u}, {1000u, 8u}, {1u, 4096u}, {8u, 20000u}}) {
        const auto key = "size-" + std::to_string(fields) + "-" + std::to_string(bytes);
        f.command(hash_of(key, fields, bytes));
        f.warm(key);
        require(f.view(key)->entries == fields, "whole hash in the view");
    }
    // One that cannot fit is refused, and is not looked at again on every read.
    for (auto [key, fields, bytes] : {std::tuple{"huge-value", 1u, 300000u}, {"many-fields", 12000u, 8u}}) {
        f.command(hash_of(key, fields, bytes));
        const auto before = f.count(HashViewCounter::RefusedCap);
        for (unsigned i = 0; i < 1000; ++i) f.command({"HLEN", key});
        const auto refused = f.count(HashViewCounter::RefusedCap) - before;
        require(refused >= 1 && refused <= 11, "1000 reads of a hash that is too large ask a few times");
        require(!f.shard.store().hash_view_present(FlatStore::hash_key(Slice(key))), "too large for the limit");
    }
    // Building never copies more than the owner has sent, however the reads and writes alternate.
    Fixture paid(16);
    paid.command(hash_of("written", 10, 100));
    uint64_t sent = 0;
    for (unsigned i = 0; i < 2000; ++i) {
        paid.command({"HSET", "written", "field1", std::to_string(i)});
        sent += std::max<uint64_t>(64, paid.command({"HGET", "written", "field2"}).size());
    }
    const auto built = paid.count(HashViewCounter::Built);
    require(built && built * 10 * 100 <= sent, "builds are paid for by replies");
    paid.reclaim();
    paid.command(hash_of("long", 200, 100));
    const auto earlier = paid.count(HashViewCounter::Built);
    sent = 0;
    for (unsigned i = 0; i < 40000; ++i) {
        if (i % 1000 == 0) paid.command({"HSET", "long", "field1", std::to_string(i)});
        sent += std::max<uint64_t>(64, paid.command({"HGET", "long", "field2"}).size());
        paid.reclaim();
    }
    const auto longer = paid.count(HashViewCounter::Built) - earlier;
    require(longer && longer * 200 * 100 <= sent, "builds in goes are paid for as well");
    f.command({"HSET", "ttl", "f", "v"}); f.warm("ttl");
    f.command({"HPEXPIRE", "ttl", "100000", "FIELDS", "1", "f"});
    f.command({"HLEN", "ttl"}); f.command({"HLEN", "ttl"});
    require(!f.shard.store().hash_view_present(FlatStore::hash_key(Slice("ttl"))), "field TTL refuses view");
    require(f.count(HashViewCounter::RefusedTtl) > 0, "TTL refusal observed");
#ifdef TOMO_RLHASH_TEST
    for (unsigned fault = 0; fault < 3; ++fault) {
        Fixture broken;
        const unsigned count = fault == 1 ? 129 : 1;
        const std::vector<std::string> read{"HGETALL", "refused-build"};
        std::vector<std::string> put{"HSET", "refused-build"};
        for (unsigned i = 0; i < count; ++i) { put.push_back(std::to_string(i)); put.push_back("v"); }
        broken.command(put); broken.command(read);
        const auto expected = broken.command(read, false);
        hash_view_test_entries = fault == 0 ? 2 : fault == 1 ? 128 : -1;
        hash_view_test_extra_bytes = fault == 2 ? 1 : 0;
        require(broken.command(read) == expected,
                "refusing inconsistent view construction preserves owner reply");
        hash_view_test_entries = -1; hash_view_test_extra_bytes = 0;
        require(broken.count(HashViewCounter::RefusedUnsafe) == 1,
                "inconsistent count, overflow or encoder length counted once");
        require(!broken.cache().live.load() && !broken.cache().bytes.load() && !broken.view("refused-build"),
                "refused build publishes and retains no allocation");
    }
#endif
    std::puts("PASS rlhash U1 caps and TTL refusal");
}

// A build that is longer than one go is spread over the reads, and whatever drops a view drops it.
static void long_builds() {
    const auto read = [](Fixture& f, const std::vector<std::string>& command) {
        Op op; args(op, command);
        const auto* view = f.view(command[1]);
        require(view && read_local_hash_fits(op, *view), "answered from the view");
        read_local_hash_reply(op, view);
        return std::string(op.reply.data(), op.reply.size());
    };
    // Nobody but HLENs: they pay with 64 bytes each and have nothing to answer. Counts those that built something.
    const auto by_short_reads = [](Fixture& f, const std::string& key) {
        unsigned goes = 0;
        for (unsigned reads = 0; !f.view(key); ++reads) {
            require(reads < 20000, "short reads build a view as well");
            f.command({"HLEN", key});
            goes += f.cache().draft || f.view(key);
        }
        return goes;
    };
    for (unsigned fields : {32u, 33u, 1000u, 2300u, 8192u}) {
        Fixture f(16);
        const auto put = hash_of("many", fields, 8);
        for (size_t at = 2; at < put.size(); at += 1000) {
            std::vector<std::string> some{"HSET", "many"};
            some.insert(some.end(), put.begin() + at, put.begin() + std::min(put.size(), at + 1000));
            f.command(some);
        }
        require(by_short_reads(f, "many") == (fields + 31) / 32, "a short read does one go, here a gather of rows");
        f.command({"HSET", "many", "field5", "changed"});
        require(f.warm("many") <= 3, "a read of all fields does all of it");
        for (unsigned i = 0; i < fields; ++i) {
            const auto name = "field" + std::to_string(i);
            require(read(f, {"HGET", "many", name}) == f.command({"HGET", "many", name}, false), "every field is found");
            require(!f.view("many")->find(slice("no" + name)), "and no other");
        }
        Op op; args(op, {"HGETALL", "many"});
        const bool whole = read_local_hash_fits(op, *f.view("many"));
        require(whole == (fields <= 1000), "a reader copies what it may copy in one go");
        if (whole) {
            require(read(f, {"HGETALL", "many"}).size() == f.command({"HGETALL", "many"}, false).size(), "the whole hash");
            require(read(f, {"HKEYS", "many"}).size() == f.command({"HKEYS", "many"}, false).size(), "its names");
        }
        f.reclaim();
        require(held(f) == f.cache().directory.load() + f.cache().bytes.load() && !f.cache().usage().reserved, "charged once");
    }
    // What may happen in the middle. Nothing stays reserved, and what is built afterwards is right.
    const std::vector<std::pair<const char*, void (*)(Fixture&)>> events{
        {"a field is written", [](Fixture& f) { f.command({"HSET", "h", "field7", "new"}); }},
        {"a field is added", [](Fixture& f) { f.command({"HSET", "h", "more", "new"}); }},
        {"a field goes", [](Fixture& f) { f.command({"HDEL", "h", "field9"}); }},
        {"the hash is replaced", [](Fixture& f) { f.command({"DEL", "h"}); f.command(hash_of("h", 300, 5)); }},
        {"everything goes", [](Fixture& f) { f.shard.store().hash_view_clear_all(); }},
        {"memory is short", [](Fixture& f) { require(f.shard.store().hash_view_shed(), "there was something to give"); f.cache().draining = false; }},
        {"a transaction", [](Fixture& f) { f.shard.store().hash_view_drop(FlatStore::hash_key(Slice("h")), HashViewDrop::Atomic); }}};
    for (const auto& [name, event] : events)
        for (unsigned goes : {0u, 1u, 5u}) {
            Fixture f(16);
            f.command(hash_of("h", 700, 12));
            unsigned reads = 0;
            while (!f.cache().draft) { f.command({"HLEN", "h"}); require(++reads < 1000, "a build begins"); }
            for (unsigned i = 0; i < goes; ++i) f.command({"HGET", "h", "field3"});
            require(f.cache().draft && f.cache().usage().reserved, "under way");
            event(f);
            require(!f.cache().draft && !f.cache().usage().reserved && !f.view("h"), name);
            f.warm("h");
            for (const char* field : {"field7", "more", "field9", "field3", "field299", "field699"})
                require(read(f, {"HGET", "h", field}) == f.command({"HGET", "h", field}, false), name);
            f.reclaim();
        }
    // A hash that is due helps to finish the build that stands in its way, also if nobody reads that one any more.
    Fixture two(16);
    two.command(hash_of("a", 700, 12));
    two.command(hash_of("b", 700, 12));
    while (!two.cache().draft) two.command({"HLEN", "a"});
    (void)by_short_reads(two, "b");
    require(two.view("a") && !two.cache().draft, "and the first is finished");
    // One value that is too long to be copied at once goes to the owner, the others do not.
    Fixture wide(16);
    wide.command({"HSET", "w", "large", std::string(70000, 'l'), "small", "s"});
    wide.warm("w");
    for (auto [command, fits] : {std::pair{std::vector<std::string>{"HGET", "w", "large"}, false}, {{"HGET", "w", "small"}, true},
                                 {{"HMGET", "w", "small", "large"}, false}, {{"HMGET", "w", "small", "none"}, true}, {{"HLEN", "w"}, true},
                                 {{"HGETALL", "w"}, false}, {{"HSTRLEN", "w", "large"}, true}}) {
        Op op; args(op, command);
        require(read_local_hash_fits(op, *wide.view("w")) == fits, "what a reader copies in one go");
    }
    std::puts("PASS rlhash U1 long builds go by go, their ends in the middle, and what a reader answers");
}

static void cache_tests() {
    // Room for nine small views, not for a larger directory.
    Fixture f(16, FlatStore::hash_view_directory_bytes(16) + 9 * good_size(80) + 200);
    f.command({"HSET", "door", "f", "old"});
    f.command({"HGET", "door", "f"}); require(!f.view("door"), "first owner read never admits");
    f.command({"HGET", "door", "f"}); require(f.view("door"), "second owner read admits");
    auto* old = f.view("door"); f.cache().mark_used(f.cache().index(old->key_hash), true);
    f.command({"HSET", "door", "f", "new"});
    require(!f.view("door") && f.count(HashViewCounter::DroppedWrite) == 1, "a write drops the view");
    require(old->find(Slice("f")) && std::string(old->items(), old->items_bytes).find("old") != std::string::npos,
            "retired view retained until explicit grace");
    f.command({"HGET", "door", "f"});
    require(f.view("door") && f.count(HashViewCounter::Built) == 2, "the next owner read builds a new one");
    // Hashes on the same line live side by side. For one more than it holds a view that was read since
    // the last look stays, once; exact source identity is still required.
    const uint64_t h = FlatStore::hash_key(Slice("door"));
    std::vector<std::string> same;
    for (unsigned i = 0; i < 1000000 && same.size() < HashViewCache::kWays; ++i) {
        auto key = "collision-" + std::to_string(i);
        if ((f.cache().index(FlatStore::hash_key(slice(key))) ^ f.cache().index(h)) < HashViewCache::kWays)
            same.push_back(key);
    }
    require(same.size() == HashViewCache::kWays, "collisions found, no skip");
    for (const auto& key : same) f.command({"HSET", key, "f", "other"});
    const std::string collision = same.back();
    same.back() = "door";
    f.reclaim();
    for (const auto& key : same) if (!f.view(key)) f.warm(key);
    for (const auto& key : same) require(f.view(key), "hashes share a line");
    for (const auto& key : same)
        f.cache().mark_used(f.cache().find(FlatStore::hash_key(slice(key))), true);
    unsigned reads = 0;
    bool spared = false;
    while (!f.view(collision) && reads < 12) {
        f.command({"HLEN", collision}); ++reads;
        spared |= !f.view(collision) && f.view("door") && !f.cache().used(f.cache().find(h));
    }
    require(spared, "CLOCK second chance fired");
    require(f.view(collision) && f.count(HashViewCounter::EvictedClock) == 1 && f.cache().live.load() == HashViewCache::kWays,
            "CLOCK replacement fired");
    for (const auto& key : same)
        f.shard.store().hash_view_drop(FlatStore::hash_key(slice(key)), HashViewDrop::Write);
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
    // One limit for everything. The directory grows with the views, up to the limit and no further.
    constexpr uint64_t limit = 512 * 1024;
    Fixture budget(kHashViewFirstSlots, limit);
    auto name = [](unsigned i) { return "budget-" + std::to_string(i); };
    constexpr unsigned total = 1000;
    for (unsigned i = 0; i < total; ++i) budget.command(hash_of(name(i), 10, 100));
    auto read = [&](unsigned i) {
        const auto key = name(i);
        if (auto* view = budget.view(key)) { view->note_used(); return true; }
        budget.command({"HGETALL", key});
        require(held(budget) <= limit, "never over the limit");
        budget.reclaim();
        return false;
    };
    for (unsigned round = 0; round < 3; ++round)
        for (unsigned i = 0; i < 200; ++i) read(i);
    unsigned fit = 0;
    for (unsigned i = 0; i < 200; ++i) fit += read(i);
    require(fit >= 196, "200 hashes of ten fields fit");
    require(budget.cache().view_directory().mask >= 2 * 200 - 1, "directory grew with the views");
    for (unsigned round = 0; round < 3; ++round)
        for (unsigned i = 200; i < total; ++i) read(i);
    require(budget.cache().live.load() > 250 && budget.count(HashViewCounter::EvictedClock) > 0,
            "limit reached and in use");
    // Those that nobody reads any more give way to those that are read now.
    for (unsigned round = 0; round < 40; ++round)
        for (unsigned i = 0; i < 100; ++i) read(i);
    unsigned served = 0;
    for (unsigned i = 0; i < 100; ++i) served += read(i);
    require(served >= 95, "cold views do not hold the limit");
    budget.shard.store().hash_view_clear_all();
    require(!budget.cache().live.load() && !budget.cache().bytes.load(), "clear balances gauges");
    // More hashes than fit, all read alike: no view is better than another, so taking each other's
    // places must die down. It must not keep out hashes that are then read more than the others.
    Fixture even(kHashViewFirstSlots, limit);
    for (unsigned i = 0; i < 4 * total; ++i) even.command(hash_of(name(i), 10, 100));
    unsigned seed = 1;
    auto visit = [&](unsigned among) {
        seed = seed * 1664525 + 1013904223;
        const auto key = name((seed >> 8) % among);
        if (auto* view = even.view(key)) { view->note_used(); return true; }
        even.command({"HGETALL", key});
        even.reclaim();
        return false;
    };
    for (unsigned among : {2 * total / 3, 4 * total}) {
        for (unsigned i = 0; i < 40000; ++i) visit(among);
        const auto before = even.count(HashViewCounter::Built);
        for (unsigned i = 0; i < 40000; ++i) visit(among);
        const auto built = even.count(HashViewCounter::Built) - before;
        std::printf("even reads of %u hashes: %llu views built in 40000 reads\n", among, (unsigned long long)built);
        require(built < 40000 / 10, "hashes that are read alike leave each other's views alone");
    }
    for (unsigned i = 0; i < 20000; ++i) visit(100);
    unsigned local = 0;
    for (unsigned i = 0; i < 1000; ++i) local += visit(100);
    require(local >= 950, "hashes that are read more than others get their views");
    // Many hashes, each read field by field and none again before all the others: the notes about
    // them must outlast one round, or no view is ever built.
    Fixture round_robin(kHashViewFirstSlots, 1024 * 1024);
    for (unsigned i = 0; i < 1500; ++i) round_robin.command(hash_of(name(i), 1, 10));
    for (unsigned round = 0; round < 4; ++round)
        for (unsigned i = 0; i < 1500; ++i)
            if (!round_robin.view(name(i))) round_robin.command({"HGET", name(i), "field0"});
    require(round_robin.cache().live.load() > 1450, "notes grow with the hashes that are read");
    Fixture scanned(kHashViewFirstSlots, 256 * 1024);
    for (unsigned i = 0; i < 20000; ++i) {
        scanned.command({"HSET", name(i), "field0", "v"});
        scanned.command({"HGET", name(i), "field0"});
    }
    require(scanned.cache().directory.load() <= 256 * 1024 / 3, "notes leave most of the limit to views");
    std::puts("PASS rlhash U2 one limit, growth, replacement and clear");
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
                shard.store().prepare_read_local_hash_views(kHashViewFirstSlots) &&
                shard.store().hash_view_cache_owner(), "armed lane prepares its automatic hash cache");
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
    if (mode == "all" || mode == "view") { replies(); caps(); long_builds(); }
    if (mode == "all" || mode == "cache") cache_tests();
    return 0;
}
