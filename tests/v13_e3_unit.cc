// Exercise real store writes. The inherited helpers install a synchronous owner
// retire sink and collect notifications and log deletes without a server.
#define main store_regression_main
#include "store_regression.cc"
#undef main

static unsigned failures;
static void check(bool ok, const char* label, bool armed) {
    std::printf("%s %s %s\n", ok ? "PASS" : "FAIL", armed ? "armed" : "owner", label);
    failures += !ok;
}

static void collisions(bool armed) {
    FlatStore s(64);
    arm(s, armed);
    s.set_cached_now_ms(100);
    // Inject the same routing hash at every store call, including the
    // classifier for a different namespace. Keep the table fixed.
    const uint64_t h = hash("a");
    const Slice a("a", 1), b("b", 1), c("a", 1, 1);
    auto add = [&](Slice key, int64_t at) {
        auto* o = kvobj_new_string(key, Slice("v", 1), at);
        require(o && s.insert(h, o) == FlatStore::InsertResult::Inserted, "collision insert");
    };
    add(a, 180);
    add(b, 182);
    if (!kSingleDatabase) add(c, 185);
    const unsigned count = kSingleDatabase ? 2 : 3;
    check(s.expire_count() == count, "full key and namespace collision", armed);
    require(s.persist(h, a) == FlatStore::TtlResult::Updated, "collision persist");
    check(s.expire_count() == count - 1, "persist retains siblings", armed);
    add(a, 190);
    require(s.set_expire(h, b, 181) == FlatStore::TtlResult::Updated, "shorten sibling");
    s.set_cached_now_ms(182);
    deletes.clear();
    notifications = 0;
    s.active_expire(64);
    check(s.size() == count - 1 && s.expire_count() == count - 1 && s.find_resident(h, a) &&
          !s.find_resident(h, b) && deletes == std::vector<std::string>{"b"} &&
          notifications == 1, "exact collision fire", armed);
    s.set_cached_now_ms(192);
    s.active_expire(64);
    check(!s.size() && !s.expire_count() && deletes.size() == count && notifications == count,
          "collision debt and events", armed);
}

static void sparse(bool armed) {
    FlatStore s(4096);
    arm(s, armed);
    s.set_cached_now_ms(100);
    for (unsigned i = 0; i < 1000; ++i) put(s, std::to_string(i), "v", 3600100);
    // Only a single key becomes due. No lookup of its unrelated peers is needed.
    require(s.set_expire(hash("999"), Slice("999", 3), 101) == FlatStore::TtlResult::Updated,
            "sparse shortening");
    s.set_cached_now_ms(101);
    s.active_expire(1);
    require(s.size() == 1000, "key still live at equality");
    s.set_cached_now_ms(102);
    deletes.clear();
    s.active_expire(1);
    check(s.size() == 999 && s.expire_count() == 999 &&
          deletes == std::vector<std::string>{"999"}, "sparse due in one action", armed);
}

static void fields(bool armed) {
    FlatStore s(64);
    arm(s, armed);
    s.set_cached_now_ms(100);
    auto* v = new HashVal;
    v->ttls = new HashFieldTtl;
    for (char ch : std::string("abcd")) {
        const char pair[] = {1, ch, '1', '0'};
        require(v->append({pair, sizeof(pair)}) && v->ttls->set({&ch, 1}, 110), "hash field");
        v->compact_payload_bytes += 3;
    }
    auto* o = kvobj_new_hash(Slice("h", 1), v);
    require(o && hash_ttl_field_count(o) == 4, "four hash fields");
    hash_ttl_note_bytes(o);
    require(s.insert(hash("h"), o) == FlatStore::InsertResult::Inserted, "hash insert");
    s.note_loaded_object(hash("h"), o);
    require(s.field_expire_count() == 1, "field armed");
    s.set_cached_now_ms(110);
    deletes.clear();
    notifications = 0;
    const auto n = s.active_expire_fields(1);
    check(n == 1 && s.size() == 1 && hash_ttl_field_count(o) == 3 && deletes.empty(),
          "a single due field per debit", armed);
    s.active_expire_fields(64);
    check(!s.size() && !s.field_expire_count() && !s.object_bytes() &&
          deletes == std::vector<std::string>{"h"}, "final field deletes once", armed);
    o = hash_object("retyped");
    require(s.insert(hash("retyped"), o) == FlatStore::InsertResult::Inserted, "retype seed");
    s.note_loaded_object(hash("retyped"), o);
    put(s, "retyped");
    check(!s.field_expire_count(), "immediate field cancellation on replace", armed);
}

static void victims(bool armed) {
    {
        FlatStore s(1 << 16);
        arm(s, armed);
        s.set_cached_now_ms(100);
        auto* v = put(s, "only");
        s.configure_maxmemory(true, 1, MaxmemoryPolicy::AllKeysRandom, 1);
        check(FlatStoreRegressionTest::candidate(s) == v, "sparse eligible victim", armed);
        check(!FlatStoreRegressionTest::candidate(s, "only"), "protected key excluded", armed);
    }
    {
        FlatStore s(64);
        arm(s, armed);
        s.set_cached_now_ms(100);
        put(s, "p", "value", 200);
        s.configure_maxmemory(true, 1, MaxmemoryPolicy::VolatileTtl, 64);
        std::atomic<uint64_t> pause{UINT64_MAX};
        client_pause_expiry_clock.store(&pause);
        auto removed = s.evict_over_limit();
        client_pause_expiry_clock.store(nullptr);
        check(!removed && s.size() == 1 && s.evict_over_limit() == 1, "pause holds eviction", armed);
    }
    {
        FlatStore s(128);
        arm(s, armed);
        // A clock of five bits took a key for new again after 8,192 seconds.
        s.set_cached_now_ms(1000);
        s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::AllKeysLru, 64);
        auto* cold = put(s, "old");
        s.set_cached_now_ms(8191000);
        auto* warm = put(s, "warm", std::string(128, 'w'));
        s.set_cached_now_ms(8194000);
        require(s.object_idle_seconds(cold) >= 8192 && s.object_idle_seconds(warm) <= 3, "both ages");
        check(FlatStoreRegressionTest::candidate(s) == cold, "LRU beyond 8,192 seconds", armed);
    }
    {
        FlatStore s(64);
        arm(s, armed);
        s.set_cached_now_ms(100);
        auto* shortest = put(s, "short", "v", 108);
        put(s, "long", "v", 200);
        put(s, "was", "v", 105);
        require(s.persist(hash("was"), Slice("was")) == FlatStore::TtlResult::Updated, "persist");
        s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::VolatileTtl, 64);
        check(FlatStoreRegressionTest::candidate(s) == shortest, "live volatile victim oracle", armed);
        require(s.persist(hash("short"), Slice("short")) == FlatStore::TtlResult::Updated &&
                s.persist(hash("long"), Slice("long")) == FlatStore::TtlResult::Updated, "withdraw all");
        check(!FlatStoreRegressionTest::candidate(s) && !s.calendar_bytes(),
              "empty volatile domain", armed);
    }
    {
        FlatStore s(64);
        arm(s, armed);
        s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::AllKeysLfu, 64);
        s.set_cached_now_ms(1000);
        auto* hot = put(s, "hot");
        auto* cold = put(s, "cold");
        FlatStoreRegressionTest::score(s, hot, 31);
        FlatStoreRegressionTest::score(s, cold, 1);
        s.set_cached_now_ms((int64_t{1} << 24) * 1000 + 1);
        check(FlatStoreRegressionTest::candidate(s) == cold && hot->eviction_meta() == 30 &&
              !cold->eviction_meta(), "saturated LFU ages once per draw set", armed);
    }
    {
        FlatStore s(128);
        arm(s, armed);
        s.set_cached_now_ms(100);
        s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::AllKeysRandom, 1);
        put(s, "keep", std::string(512, 'y'));
        size_t debt = 0;
        for (unsigned i = 0; i < kGenthreadExBatchOps; ++i) {
            auto* o = put(s, std::to_string(i), std::string(1 + i, 'x'));
            debt += kvobj_size(o) + FlatStore::kSlotOverheadPerKey;
        }
        const auto keep = s.accounted_bytes() - debt;
        s.configure_maxmemory(true, keep, MaxmemoryPolicy::AllKeysRandom, 1);
        deletes.clear();
        check(s.budget_admit(Slice("keep")) && s.size() == 1 && s.accounted_bytes() == keep &&
              deletes.size() == kGenthreadExBatchOps && s.calendar_stats().peak_deficit == debt &&
              s.calendar_stats().victim_slots >= deletes.size(),
              "unequal victims fund whole deficit", armed);
    }
}

static void census(FlatStore& s) {
    unsigned population = 0, volatile_keys = 0, hashes = 0;
    uint32_t db[2]{}, expires[2]{};
    s.for_each([&](const KvObj* o) {
        ++population;
        require(o->key().ns < 2, "fixture namespace");
        const bool ttl = o->expire_at_ms() >= 0;
        volatile_keys += ttl;
        ++db[o->key().ns];
        expires[o->key().ns] += ttl;
        if (o->is_type(Type::Hash))
            hashes += static_cast<const HashVal*>(o->external_ptr())->ttls != nullptr;
    });
    s.publish_database_counts();
    require(s.size() == population && s.expire_count() == volatile_keys &&
            s.field_expire_count() == hashes, "registry equals physical walk");
    if constexpr (!kSingleDatabase) {
        for (unsigned i : {0, 1})
            require(s.published_database_counts(i) == (db[i] | (uint64_t{expires[i]} << 32)),
                    "published namespace count equals physical walk");
    }
}

static void suspend(bool armed) {
    FlatStore s(64);
    arm(s, armed);
    s.set_cached_now_ms(100);
    put(s, "late", "v", 112);
    put(s, "pin", "v", 109);
    put(s, "early", "v", 110);
    deletes.clear();
    require(s.snapshot_prepare(1, 100) == FlatStore::SnapshotWriteResult::Ready &&
            s.snapshot_mark(0, 100), "capture marked");
    s.set_cached_now_ms(120);
    // The capture has read nothing yet: each deadline is looked at once, and waits for its part.
    require(s.active_expire(64) == 3, "all three came up");
    check(s.active_expire(64) == 0 && s.size() == 3 && s.next_expiry_ms() == INT64_MAX,
          "snapshot holds front", armed);
    s.snapshot_cancel();
    std::atomic<uint64_t> pause{UINT64_MAX};
    client_pause_expiry_clock.store(&pause);
    s.active_expire(1024);
    check(s.size() == 3 && s.next_expiry_ms() == INT64_MAX && deletes.empty(),
          "pause holds through merge", armed);
    client_pause_expiry_clock.store(nullptr);
    bool full = true;
    if (armed) {
        auto sink = FlatStoreRegressionTest::retire_sink(s);
        sink.context = &full;
        sink.available = [](void* ctx) { return !*static_cast<bool*>(ctx); };
        s.rebind_read_local_retire_sink(sink);
        s.active_expire(64);
        check(s.next_expiry_ms() == INT64_MAX && s.size() == 3 && deletes.empty(),
              "retirement backpressure", armed);
        full = false;
    }
#if TOMO_STRICT_BUILD
    s.strict_expiry_pin();
    require(!s.active_expire(64) && s.size() == 3, "strict whole shard held");
    s.strict_expiry_unpin();
    require(s.strict_expiry_pin_key(hash("pin")) && !s.strict_expiry_pinned(hash("early")) &&
            !s.strict_expiry_pinned(hash("late")), "strict key pin independent");
#else
    require(s.atomic_script_pin(hash("pin"), Slice("pin")), "script pin installed");
#endif
    s.active_expire(64);
    // What waited for the capture comes up by its place in the table, not by its deadline.
    std::sort(deletes.begin(), deletes.end());
    check(s.size() == 1 && deletes == std::vector<std::string>{"early", "late"} &&
          s.next_expiry_ms() == 121, "pin lets peers drain", armed);
#if TOMO_STRICT_BUILD
    s.strict_expiry_unpin_key(hash("pin"));
#else
    s.atomic_script_unpin(hash("pin"), Slice("pin"));
#endif
    s.set_cached_now_ms(121);
    s.active_expire(1);
    check(!s.size() && deletes.size() == 3 && deletes.back() == "pin" && !s.calendar_bytes() &&
          s.calendar_stats().key_overdue_ms == 11, "unpin and recover", armed);
}

static void both_kinds(bool armed) {
    FlatStore s(64);
    arm(s, armed);
    s.set_cached_now_ms(100);
    const auto h = hash("h");
    auto add = [&](const std::string& k) {
        auto* o = hash_object(k);
        require(s.insert(h, o) == FlatStore::InsertResult::Inserted, "constant hash field insert");
        require(s.set_expire(h, slice(k), 199) == FlatStore::TtlResult::Updated, "both kinds");
    };
    add("h");
    add("peer");
    require(s.persist(h, Slice("h")) == FlatStore::TtlResult::Updated, "persist hash");
    census(s);
    require(s.erase(h, Slice("peer")), "delete colliding predecessor");
    add("peer");
    census(s);
    s.set_cached_now_ms(201);
    deletes.clear();
    notifications = 0;
    s.active_expire(64);
    census(s);
    check(!s.size() && deletes.size() == 2 && deletes.front() != deletes.back() &&
          notifications == 3 && s.field_expired() == 1 && s.calendar_stats().field_overdue_ms == 1 &&
          !s.calendar_bytes(), "colliding generations and both kinds", armed);
}

static void flush_counts(bool armed) {
    FlatStore s(64);
    arm(s, armed);
    s.set_cached_now_ms(100);
    put(s, "p");
    put(s, "k", "v", 180);
    auto* o = hash_object("h");
    require(s.insert(hash("h"), o) == FlatStore::InsertResult::Inserted, "field before flush");
    if (!kSingleDatabase) {
        const Slice other("k", 1, 1);
        require(s.insert(s.hash_key(other), kvobj_new_string(other, Slice("v"), 195)) ==
                FlatStore::InsertResult::Inserted, "second namespace");
    }
    census(s);
    std::atomic<uint64_t> epoch{1};
    std::atomic<bool> aborted{false};
    std::atomic<uint32_t> refs{0};
    auto* entry = s.atomic_install_flush(nullptr, 0, &epoch, &aborted, &refs, 42, 0);
    require(entry && s.atomic_flush_erase(*entry), "real namespace flush");
    s.atomic_flush_release(entry);
    census(s);
    check(!s.field_expire_count() && s.size() == !kSingleDatabase && s.expire_count() == s.size(),
          "flush physical namespace only", armed);
    put(s, "other", "v", 200);
    s.clear();
    census(s);
    check(!s.calendar_bytes() && s.next_expiry_ms() == INT64_MAX, "flush all cancels links", armed);
}

static void admission(bool armed) {
    FlatStore s(64);
    arm(s, armed);
    s.set_cached_now_ms(100);
    auto* o = hash_object("f");
    flatstore_debug_fail_table_allocations(1);
    require(s.insert(hash("f"), o) != FlatStore::InsertResult::Inserted &&
            g_flatstore_table_alloc_failures.load() == 0, "fault reached first field index");
    check(!s.size() && !s.field_expire_count(), "field preflight refuses before publication", armed);
    kvobj_free(o);
    put(s, "p", "v", 110);
    s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::VolatileRandom, 1);
    auto* incoming = string_object("p", "new", 140);
    require(s.atomic_admit(Slice("p"), incoming), "reserve replacement");
    check(!FlatStoreRegressionTest::candidate(s), "reserved volatile predecessor shielded", armed);
    s.atomic_unadmit(incoming);
    kvobj_free(incoming);
    require(FlatStoreRegressionTest::candidate(s), "admission unwind unshields");
    s.set_cached_now_ms(111);
    s.active_expire(64);
    check(!s.size() && !s.calendar_bytes(), "unwind restores predecessor time", armed);
}

static void simulated_arrivals() {
    constexpr unsigned per_ms = 40000 / 1000, life = 1000, beats = 60 * 1000;
    FlatStore s(1 << 17);
    unsigned peak = 0;
    deletes.clear();
    for (unsigned t = 1; t <= beats + life; ++t) {
        s.set_cached_now_ms(t);
        if (t <= beats) for (unsigned i = 0; i < per_ms; ++i)
            put(s, std::to_string(t * per_ms + i), "v", t + life - 1);
        peak = std::max(peak, s.size());
        // Drain each frozen millisecond one owner batch at a time.
        while (s.next_expiry_ms() <= t) {
            require(s.active_expire(kGenthreadExBatchOps), "ready front made progress");
            require(deletes.size() <= per_ms, "no premature reap");
        }
        require(deletes.size() == (t > life ? per_ms : 0), "exact beat departures");
        require(!s.active_expire(1), "nothing due visits no key");
        deletes.clear();
        if (t % life == 0) census(s);
    }
    require(peak == per_ms * (life + 1) && !s.size() && !s.calendar_bytes(), "bounded residence");
    std::printf("PASS simulated arrivals=%u peak=%u remaining=%u\n", per_ms * beats, peak, s.size());
}

int main() {
    for (bool armed : {false, true}) {
        collisions(armed);
        sparse(armed);
        fields(armed);
        victims(armed);
        suspend(armed);
        both_kinds(armed);
        flush_counts(armed);
        admission(armed);
    }
    simulated_arrivals();
    return failures != 0;
}
