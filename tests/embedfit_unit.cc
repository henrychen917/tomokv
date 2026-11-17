// Bounded construction and reuse checks; real FlatStore and both database images.
#define main store_regression_original_main
#include "store_regression.cc"
#undef main
#include "src/cmd/command.h"

static size_t oracle_size(size_t bytes) {
    if (!bytes) return 0;
#ifdef TOMO_JEMALLOC
    // Ask the allocator, independently of production good_size arithmetic.
    return nallocx(bytes, 0);
#else
    if (bytes <= 8) return 8;
    size_t step = 16, top = 128;
    for (size_t candidate = 16; candidate <= 8192; candidate += step) {
        if (bytes <= candidate) return candidate;
        if (candidate == top) { step = top / 4; top *= 2; }
    }
    require(false, "oracle table bound");
    return 0;
#endif
}

static void put(FlatStore& store, Slice key, uint32_t n) {
    std::string bytes(n, 'v');
    const auto h = FlatStore::hash_key(key);
    const auto result = store.try_overwrite(h, key, Slice(bytes));
    if (result == FlatStore::OverwriteResult::Updated) return;
    require(result == FlatStore::OverwriteResult::NotPossible, "overwrite admission");
    auto* object = store.make_set_string(key, Slice(bytes));
    require(object != nullptr, "build");
    require(store.insert(h, object) == FlatStore::InsertResult::Inserted, "install");
}
int main() {
    static_assert(kCollectionEmbedMax == 192);
    for (uint32_t ns : {0u, 1u}) {
        if (kSingleDatabase && ns) continue;
        for (uint32_t k : {1u, 16u, 40u, 254u, 255u, 4096u}) {
            std::string key_bytes(k, 'k');
            const Slice key(key_bytes.data(), k, ns);
            for (bool ttl : {false, true})
                for (uint32_t n : {0u, 191u, 192u, 193u, 200u, 231u, 232u, 233u,
                                   255u, 256u, 257u, 511u, 512u, 513u, 1023u, 1024u, 1025u})
                    // 0: no limit; 1: a limit with ample headroom; 2: a limit already exceeded.
                    // Any limit selects the v1.0 layout above 192 bytes, however much is free.
                    for (int limit : {0, 1, 2}) {
                        const bool maxmemory = limit != 0;
                        // Independent positional sizes; do not use kvobj_alloc_size here.
                        const size_t header = 8 + (key.identity() >= 255 ? 4 : 0) +
                                              (ttl ? 8 : 0) + k;
                        const size_t one = oracle_size(header + n);
                        const size_t two = oracle_size(header + sizeof(void*)) + oracle_size(n);
                        const bool expected = n <= 192 ||
                            (!maxmemory && n <= 1024 && (one <= two || one <= two + two / 4));
                        require(string_embed_fits(key.identity(), n, ttl, maxmemory) ==
                                    expected, "independent fit oracle");
                        FlatStore store(16);
                        if (maxmemory) store.configure_maxmemory(true, limit == 1 ? 1u << 30 : 0,
                                                                 MaxmemoryPolicy::NoEviction, 5);
                        std::string bytes(n, 'v');
                        auto* object = store.make_set_string(key, Slice(bytes), ttl ? 123456 : -1);
                        require(object && (object->encoding() == Enc::Raw) == expected,
                                "built encoding");
                        require(object->str_value() == Slice(bytes), "built bytes");
                        require(std::strcmp(string_encoding_name(object),
                                            expected ? "embstr" : "raw") == 0,
                                "OBJECT ENCODING uses physical encoding");
                        store.discard_set_value(object);
                    }
        }
    }
    // Mandatory-small builds never move fit diagnostics, with or without a limit.
    for (bool armed : {false, true}) {
        FlatStore small(16);
        arm(small, armed);
        small.configure_maxmemory(true, 0, MaxmemoryPolicy::NoEviction, 5);
        std::string bytes(192, 's');
        auto* object = small.make_set_string(Slice("small"), Slice(bytes));
        require(object && object->encoding() == Enc::Raw, "small fast build");
        const auto& stats = small.embed_fit_stats();
        require(stats.embed_free.load() == 0 && stats.embed_budget.load() == 0 &&
                    stats.extern_built.load() == 0,
                "small builds bypass fit counters");
        small.discard_set_value(object);
    }
    const Slice key("0123456789abcdef", 16);
    const auto h = FlatStore::hash_key(key);
    FlatStore store(16);
    put(store, key, 256);
    auto* first = store.find(h, key);
    require(first->encoding() == Enc::Raw, "budget object embedded");
    store.configure_maxmemory(true, 1u << 30, MaxmemoryPolicy::NoEviction, 5);
    require(!store.string_should_embed(key, 256, false), "maxmemory with headroom: no embedding");
    require(!store.string_should_embed(key, 200, false), "maxmemory: no free fit either");
    require(store.string_should_embed(key, 192, false), "maxmemory: small strings stay embedded");
    const uint64_t used = store.accounted_bytes();
    store.configure_maxmemory(true, used + used / 9, MaxmemoryPolicy::NoEviction, 5);
    require(!store.string_should_embed(key, 256, false), "maxmemory near its limit: no embedding");
    const uint64_t admission_limit = store.script_exchange_memory_limit(UINT64_MAX);
    require(!store.string_should_embed(key, 256, false),
            "temporary admission lift does not enable embedding");
    store.script_exchange_memory_limit(admission_limit);
    // Room for a replacement's first idle-clock path: the older embedded object is not indexed,
    // so a rebuild (TOMO_EMBEDFIT_NEG_CONVERT) must fail on the allocation check below.
    store.configure_maxmemory(true, 1u << 30, MaxmemoryPolicy::NoEviction, 5);
    put(store, key, 256);
    require(store.find(h, key) == first, "same-size embedded overwrite retains allocation");
    require(store.find(h, key)->encoding() == Enc::Raw, "same-size retains embedded encoding");
    std::string large(512, 'x');
    require(store.try_overwrite(h, key, Slice(large)) == FlatStore::OverwriteResult::NotPossible,
            "rebuild is forced by size-class change");
    auto* rebuilt = store.make_set_string(key, Slice(large));
    require(rebuilt && rebuilt->encoding() == Enc::Extern, "maxmemory class-change build is external");
    store.discard_set_value(rebuilt);
    store.configure_maxmemory(true, used * 2, MaxmemoryPolicy::NoEviction, 5);
    require(!store.string_should_embed(key, 256, false), "maxmemory far below its limit: no embedding");
    store.configure_maxmemory(false, 0, MaxmemoryPolicy::NoEviction, 5);
    require(store.string_should_embed(key, 256, false), "the fit rule returns without a limit");
    require(store.embed_fit_stats().embed_budget.load() == 1, "budget build counter");
    require(store.embed_fit_stats().extern_built.load() == 1, "maxmemory build counted external");
    {
        // TTL re-headers (rewrite_expire) and value rebuilds follow the same rule under a limit.
        FlatStore limited(16);
        limited.configure_maxmemory(true, 1u << 30, MaxmemoryPolicy::AllKeysLru, 5);
        put(limited, key, 256);
        require(limited.find(h, key)->encoding() == Enc::Extern, "maxmemory SET builds external");
        require(limited.set_expire(h, key, 200000) == FlatStore::TtlResult::Updated,
                "maxmemory TTL re-header");
        auto* timed = limited.find(h, key);
        require(timed->encoding() == Enc::Extern && timed->str_value() == Slice(std::string(256, 'v')) &&
                    timed->expire_at_ms() == 200000,
                "maxmemory TTL re-header keeps the v1.0 layout");
        FlatStore older(16);
        put(older, key, 256);
        require(older.find(h, key)->encoding() == Enc::Raw, "built before the limit: embedded");
        older.configure_maxmemory(true, 1u << 30, MaxmemoryPolicy::AllKeysLru, 5);
        require(older.find(h, key)->encoding() == Enc::Raw, "enabling the limit rebuilds nothing");
        require(older.set_expire(h, key, 200000) == FlatStore::TtlResult::Updated,
                "re-header of an older object");
        require(older.find(h, key)->encoding() == Enc::Extern,
                "a re-header under the limit rebuilds the v1.0 layout");
        put(older, key, 512);
        require(older.find(h, key)->encoding() == Enc::Extern, "maxmemory class change: external");
    }

    {
        FlatStore ttl_store(16);
        const std::string bytes(256, 'd');
        auto* legacy = kvobj_new_string(key, Slice(bytes));
        require(ttl_store.insert(h, legacy) == FlatStore::InsertResult::Inserted,
                "legacy TTL fixture");
        require(ttl_store.set_expire(h, key, 200000) == FlatStore::TtlResult::Updated,
                "legacy external TTL header rebuilt");
        auto* timed = ttl_store.find(h, key);
        require(timed->encoding() == Enc::Raw && timed->str_value() == Slice(bytes) &&
                    timed->expire_at_ms() == 200000,
                "TTL rebuild follows owner fit decision");
    }
    FlatStore external(16);
    const std::string legacy(256, 'v');
    require(external.insert(h, kvobj_new_string(key, Slice(legacy))) ==
                FlatStore::InsertResult::Inserted, "legacy external dataset fixture");
    auto* old_external = external.find(h, key);
    put(external, key, 256);
    require(external.find(h, key) == old_external && old_external->encoding() == Enc::Extern,
            "same-size external overwrite retains encoding");
    put(external, key, 512);
    require(external.find(h, key)->encoding() == Enc::Raw, "size-class change consults fit rule");
    auto* expanded = external.find(h, key);
    put(external, key, 512);
    require(external.find(h, key) == expanded, "same-size overwrite retains existing large Raw");
    {
        for (uint32_t n : {192u, 512u, 513u, 1024u, 1025u, 4096u, 8192u, 8193u})
            require(l4prebuild_policy(n) == (n > 8192u),
                    "production parser prebuild boundary");
    }
    {
        for (uint32_t payload : {188u, 189u, 190u, 191u, 192u, 193u}) {
            Compact compact;
            const std::string bytes(payload, 'c');
            require(compact.append(Slice(bytes)), "compact payload");
            auto* object = kvobj_new_embedded_typeval(key, Type::Hash, compact);
            require((object != nullptr) == (compact.encoded_bytes() <= 192),
                    "collection boundary remains 192");
            kvobj_free(object);
        }
        for (bool armed : {false, true}) {
            FlatStore storage(16);
            arm(storage, armed);
            const std::string name(key.p, key.n), value(1024, 'r');
            auto* object = storage.make_set_string(key, Slice(value));
            require(object, "large string build");
            require(storage.insert(h, object) == FlatStore::InsertResult::Inserted,
                    "large string install");
            if (armed) {
                const auto captured = storage.read_local_prefetch_capture(h, key);
                require(captured.object == object, "local capture accepts large Raw and Extern");
                require(captured.object->read_local_str_value(captured.object->read_local_flags()) ==
                            Slice(value), "local capture bytes");
            }
            // The same owner construction is installed as an atomic candidate.
            Group group({name});
            group.prepare(storage);
            const std::string changed(1024, 's');
            auto* candidate = storage.make_fit_string(key, Slice(changed), -1, false, true);
            require(storage.atomic_admit(key, candidate), "large candidate admission");
            group.install(storage, 0, candidate);
            group.publish(storage);
            group.finish(storage);
            require(storage.find(h, key)->str_value() == Slice(changed),
                    "large candidate published bytes");
            auto* live = storage.find(h, key);
            storage.borrow(live->str_data());
            const std::string replacement(1024, 't');
            auto* next = storage.make_set_string(key, Slice(replacement));
            require(storage.insert(h, next) == FlatStore::InsertResult::Inserted,
                    "borrowed large string replacement");
            require(live->str_value() == Slice(changed), "borrow keeps old large Raw alive");
            storage.unborrow(live->str_data());
            require(storage.set_expire(h, key, 200000) == FlatStore::TtlResult::Updated,
                    "large string deadline header rebuild");
            auto* timed = storage.find(h, key);
            require(timed && timed->str_value() == Slice(replacement) &&
                        timed->expire_at_ms() == 200000,
                    "TTL header rebuild preserves all large bytes");
        }
    }
    {
        FlatStore owner(16);
        for (uint32_t n : {200u, 256u, 1024u}) {
            const std::string bytes(n, 'f');
            auto* clone = owner.make_fit_string(key, Slice(bytes), -1, false, false, true);
            require(clone && (clone->encoding() == Enc::Raw) == (n == 200),
                    "foreign clone uses free rule without reading destination state");
            owner.discard_set_value(clone);
        }
        require(owner.embed_fit_stats().embed_budget.load() == 0,
                "foreign clone consumes no budget");
    }
    {
        // Under a limit the foreign clone and the atomic candidate get the v1.0 layout too.
        FlatStore owner(16);
        owner.configure_maxmemory(true, 1u << 30, MaxmemoryPolicy::AllKeysLru, 5);
        for (uint32_t n : {193u, 200u, 256u, 1000u, 1024u}) {
            const std::string bytes(n, 'm');
            auto* clone = owner.make_fit_string(key, Slice(bytes), -1, false, false, true);
            require(clone && clone->encoding() == Enc::Extern && clone->str_value() == Slice(bytes),
                    "maxmemory foreign clone is external");
            owner.discard_set_value(clone);
            auto* candidate = owner.make_fit_string(key, Slice(bytes), -1, false, true);
            require(candidate && candidate->encoding() == Enc::Extern &&
                        candidate->str_value() == Slice(bytes),
                    "maxmemory atomic candidate is external");
            owner.discard_set_value(candidate);
        }
        const auto& stats = owner.embed_fit_stats();
        require(stats.extern_built.load() == 10 && stats.embed_free.load() == 0 &&
                    stats.embed_budget.load() == 0,
                "maxmemory builds are counted external");
    }
    {
        // Boot recovery: Server::init hands every store its configured limit before the first
        // owner pass enables maxmemory, and loading already builds the v1.0 layout.
        FlatStore booting(16);
        booting.set_embed_memory_limit(187500);
        require(!booting.maxmemory_enabled(), "no admission before the first owner pass");
        put(booting, key, 256);
        require(booting.find(h, key)->encoding() == Enc::Extern,
                "a build under the configured limit is external before the first pass");
        for (uint32_t n : {193u, 200u, 1000u, 1024u})
            require(!booting.string_should_embed(key, n, false), "configured limit: no embedding");
        require(booting.string_should_embed(key, 192, false), "configured limit: small strings embed");
        booting.configure_maxmemory(true, 187500, MaxmemoryPolicy::AllKeysLru, 5);
        require(!booting.string_should_embed(key, 256, false), "first pass keeps the rule");
        booting.configure_maxmemory(false, 0, MaxmemoryPolicy::NoEviction, 5);
        require(booting.string_should_embed(key, 256, false), "CONFIG SET maxmemory 0 restores the fit rule");
    }
    {
        // A string embedded over the threshold before the limit was enabled is left out of the
        // idle clock: enabling charges no node for it (OBJECT IDLETIME reads 0 until a rebuild),
        // while a small string still gets its root, three branches and a leaf.
        FlatStore older(16);
        put(older, key, 256);
        require(older.find(h, key)->encoding() == Enc::Raw, "older embedded object");
        const uint64_t before = older.object_bytes();
        older.configure_maxmemory(true, 1u << 30, MaxmemoryPolicy::AllKeysLru, 5);
        require(older.object_bytes() - before == sizeof(ObjectIdleClock),
                "an older embedded string is not indexed");
        require(older.object_idle_seconds(older.find_no_touch(h, key)) == 0,
                "OBJECT IDLETIME reads 0 for it");
        FlatStore small(16);
        put(small, key, 100);
        const uint64_t small_before = small.object_bytes();
        small.configure_maxmemory(true, 1u << 30, MaxmemoryPolicy::AllKeysLru, 5);
        require(small.object_bytes() - small_before == sizeof(ObjectIdleClock) + 4 * 4096 + 2048,
                "a small string is indexed");
        put(older, key, 512);
        require(older.find(h, key)->encoding() == Enc::Extern, "a class change rebuilds it external");
        require(older.object_bytes() > before + sizeof(ObjectIdleClock),
                "the rebuilt object is indexed");
    }
    std::puts("embedfit: PASS");
}
