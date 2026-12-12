// STRICT11INFO forced checks (atomic-unit, strict builds; no server boots). Real Server, real
// store; version records are made by SETs and DELs of script-pinned keys while M is held
// (atomic_commit_reserve), so every record stays linked.
//   strict11info-unique   the linear distinct-key walk (FlatStore::atomic_unique_occurrences)
//                         reports exactly the former pairwise walk's occurrences, in the same order:
//                         every key, and a SCAN-style range filter; lists with repeated keys, one
//                         small enough for the stack table and one that needs the heap table
//   strict11info-census   the census identity behind the counter census (multidb_size and
//                         multi_database_stats): at several cuts, the table walk (every physical key
//                         resolved at the cut, plus the record-only keys) equals the database's owner
//                         key count (owner_database_keys; the fixtures are the multi-database image)
//                         minus each record-named key's physical object plus its visible version
//                         (atomic_census_records), with pending creates, overwrites and deletes
//   strict11info-time     the walk's time against the number of linked occurrences (2^10 .. 2^16),
//                         linear and pairwise (pairwise up to 2^14); bound: 2^16 occurrences in at
//                         most 100 ms (1000 ms on sanitizer images). negative-control TOMO_STRICT11INFO_NC_PAIRWISE (the census
//                         walk is the pairwise one again) must fail it.
#if TOMO_STRICT_BUILD
namespace info11 {
static uint64_t h(const std::string& key) { return FlatStore::hash_key(slice(key)); }
// Pins `count` keys of shard 0 (prefix + index) so each write leaves a version record.
static std::vector<std::string> pinned_keys(Server& server, unsigned count, const char* prefix) {
    auto& store = server.shard(0).store();
    std::vector<std::string> keys;
    for (unsigned i = 0; keys.size() < count && i < 50000000; ++i) {
        std::string key = std::string(prefix) + std::to_string(i);
        if (sid(server, key) != 0) continue;
        require(store.atomic_script_pin(h(key), slice(key)), "pin a key (versions retained)");
        keys.push_back(std::move(key));
    }
    require(keys.size() == count, "enough shard-0 keys");
    return keys;
}
static void unpin(Server& server, const std::vector<std::string>& keys) {
    auto& store = server.shard(0).store();
    for (const auto& key : keys) store.atomic_script_unpin(h(key), slice(key));
}
struct Report {
    std::vector<std::pair<uint64_t, std::string>> seen;
};
template <typename Want>
static void same_reports(FlatStore& store, Want want, const char* what) {
    Report linear, pairwise;
    store.atomic_unique_occurrences(want, [&](uint64_t hash, Slice key) {
        linear.seen.emplace_back(hash, std::string(key.p, key.n));
    });
    store.atomic_unique_pairwise(want, [&](uint64_t hash, Slice key) {
        pairwise.seen.emplace_back(hash, std::string(key.p, key.n));
    });
    std::fflush(stdout);
    std::printf("ARMED strict11info-unique %s: %zu reports (linear) %zu (pairwise) of %llu records\n",
                what, linear.seen.size(), pairwise.seen.size(),
                static_cast<unsigned long long>(store.atomic_pending_entries()));
    require(!linear.seen.empty(), "the walk reports keys ARMED");
    require(linear.seen == pairwise.seen,
            "the linear walk MUST report exactly the pairwise walk's keys, in its order");
    auto distinct = linear.seen;
    std::sort(distinct.begin(), distinct.end());
    require(std::adjacent_find(distinct.begin(), distinct.end()) == distinct.end(),
            "each key is reported once");
}
static void unique(Server& server) {
    auto& store = server.shard(0).store();
    const uint64_t held = server.atomic_commit_reserve();  // M stays below every record
    (void)held;
    // A small list (stack table): 7 keys, 19 records, repeats spread over the list.
    auto keys = pinned_keys(server, 7, "info11-u-");
    for (unsigned i = 0; i < 19; ++i)
        require(local(server, {"SET", keys[(i * 3) % keys.size()], std::to_string(i)}) == "+OK\r\n", "SET");
    same_reports(store, [](uint64_t) { return true; }, "small/all");
    same_reports(store, [](uint64_t hash) { return (hash >> 7) & 1; }, "small/range");
    // A large list (heap table): 1500 keys, 6000 records, deletes and re-creates among them.
    auto more = pinned_keys(server, 1500, "info11-U-");
    for (unsigned i = 0; i < 6000; ++i) {
        const auto& key = more[(i * 7919u) % more.size()];
        const std::string reply = i % 5 == 4 ? local(server, {"DEL", key}) : local(server, {"SET", key, "v"});
        require(reply == "+OK\r\n" || reply == ":1\r\n" || reply == ":0\r\n", "SET/DEL");
    }
    same_reports(store, [](uint64_t) { return true; }, "large/all");
    same_reports(store, [](uint64_t hash) { return (hash >> 11) % 3 == 1; }, "large/range");
    unpin(server, keys);
    unpin(server, more);
    std::puts("ARMED strict11info-unique linear walk == pairwise walk (order and occurrence) PASS");
}
// The census walks' count at `cut` (multidb_size's walk, namespace 0), with the pairwise side keys.
static uint64_t walk_count(FlatStore& store, uint64_t cut) {
    uint64_t count = 0;
    store.for_each([&](KvObj* object) {
        const Slice key = object->key();
        if (store.atomic_physical_key_visible(FlatStore::hash_key(key), key, cut)) ++count;
    });
    store.atomic_unique_pairwise([](uint64_t) { return true; }, [&](uint64_t hash, Slice key) {
        if (!store.atomic_has_physical(hash, key) && store.atomic_resolve(hash, key, cut)) ++count;
    });
    return count;
}
static void census(Server& server) {
    auto& store = server.shard(0).store();
    // Plain keys (no records), then pinned keys: overwrites, deletes, re-creates and new keys.
    for (unsigned i = 0; i < 300; ++i)
        require(local(server, {"SET", key_on(server, 0, ("info11-c-plain-" + std::to_string(i) + "-").c_str()),
                               "p"}) == "+OK\r\n", "plain key");
    auto keys = pinned_keys(server, 200, "info11-c-");
    for (unsigned i = 0; i < 100; ++i) require(local(server, {"SET", keys[i], "base"}) == "+OK\r\n", "base");
    std::vector<uint64_t> cuts{server.atomic_snapshot()};
    const uint64_t held = server.atomic_commit_reserve();
    (void)held;
    for (unsigned round = 0; round < 3; ++round) {
        for (unsigned i = 0; i < 200; ++i) {
            const auto& key = keys[(i * 37 + round * 11) % keys.size()];
            if ((i + round) % 4 == 0)
                (void)local(server, {"DEL", key});
            else
                require(local(server, {"SET", key, "r" + std::to_string(round)}) == "+OK\r\n", "SET");
        }
        cuts.push_back(server.atomic_snapshot());
    }
    cuts.push_back(UINT64_MAX);
    for (uint64_t cut : {cuts.front(), cuts.front() ? cuts.front() - 1 : 0}) cuts.push_back(cut);
    std::printf("ARMED strict11info-census %llu records, %u physical keys\n",
                static_cast<unsigned long long>(store.atomic_pending_entries()), store.size());
    require(store.atomic_pending_entries() > 400, "records linked ARMED");
    const uint64_t saved_cut = store.atomic_read_epoch();
    const uint64_t saved_origin = store.atomic_read_origin_conn_id();
    for (uint64_t cut : cuts) {
        uint64_t dropped = 0, kept = 0;
        order::LookupReadScope reads;
        store.atomic_set_read_context(cut, 0);
        const bool counted = store.atomic_census_records(cut, [&](KvObj*) { ++dropped; },
                                                         [&](KvObj*) { ++kept; });
        const uint64_t walk = walk_count(store, cut);
        const uint64_t owner_keys = store.owner_database_keys(0);
        std::printf("ARMED strict11info-census cut=%llu walk=%llu counters=%llu (database 0: %llu - %llu + %llu;"
                    " size %u)\n",
                    static_cast<unsigned long long>(cut), static_cast<unsigned long long>(walk),
                    static_cast<unsigned long long>(owner_keys - dropped + kept),
                    static_cast<unsigned long long>(owner_keys), static_cast<unsigned long long>(dropped),
                    static_cast<unsigned long long>(kept), store.size());
        require(counted, "no range record: the counter census applies");
        require(owner_keys == store.size(), "one database: its owner row counts every physical key");
        require(owner_keys - dropped + kept == walk,
                "the counter census MUST equal the table walk at every cut");
    }
    store.atomic_set_read_context(saved_cut, saved_origin);
    unpin(server, keys);
    std::puts("ARMED strict11info-census counter census == table walk at every cut PASS");
}
static double walk_ms(FlatStore& store, bool linear) {
    uint64_t reported = 0;
    const auto start = std::chrono::steady_clock::now();
    if (linear)
        store.atomic_unique_occurrences([](uint64_t) { return true; }, [&](uint64_t, Slice) { ++reported; });
    else
        store.atomic_unique_pairwise([](uint64_t) { return true; }, [&](uint64_t, Slice) { ++reported; });
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    require(reported > 0, "the walk reports keys");
    return ms;
}
static void timing(Server& server) {
    auto& store = server.shard(0).store();
    const uint64_t held = server.atomic_commit_reserve();
    (void)held;
    // 4096 keys rewritten round-robin: a record's later occurrence of its key sits 4096 records on, so
    // the pairwise walk costs records x 4096 here (records^2 when, as under a uniform load over a large
    // keyspace, most keys occur once).
    auto keys = pinned_keys(server, 4096, "info11-t-");
    uint64_t records = 0;
    double bound_ms = 0;
    for (unsigned exponent = 10; exponent <= 16; ++exponent) {
        const uint64_t target = uint64_t{1} << exponent;
        while (records < target) {
            const auto& key = keys[(records * 2654435761u) % keys.size()];
            require(local(server, {"SET", key, "t"}) == "+OK\r\n", "SET");
            ++records;
        }
        const double linear = walk_ms(store, true);
        const double pairwise = exponent <= 14 ? walk_ms(store, false) : -1;
        std::printf("ARMED strict11info-time occurrences=%llu census_walk_ms=%.3f pairwise_ms=%.3f\n",
                    static_cast<unsigned long long>(store.atomic_pending_entries()), linear, pairwise);
        bound_ms = linear;
    }
    require(store.atomic_pending_entries() >= (uint64_t{1} << 16), "2^16 records linked ARMED");
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    const double limit_ms = 1000.0;  // instrumented images
#else
    const double limit_ms = 100.0;
#endif
    std::printf("ARMED strict11info-time bound %.0f ms, 2^16 occurrences took %.3f ms\n", limit_ms, bound_ms);
    std::fflush(stdout);  // a failing bound _Exits: keep the table
    require(bound_ms <= limit_ms, "the census walk over 2^16 occurrences MUST finish within its bound");
    unpin(server, keys);
    std::puts("ARMED strict11info-time census walk linear in the records PASS");
}
}  // namespace info11

static void strict11info_checks(Server& server, const std::string& name) {
    if (name == "strict11info-unique") info11::unique(server);
    else if (name == "strict11info-census") info11::census(server);
    else if (name == "strict11info-time") info11::timing(server);
    else require(false, "unknown strict11info row");
}
#endif
