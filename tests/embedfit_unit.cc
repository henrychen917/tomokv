// Bounded construction and reuse checks with the real FlatStore in both database images.
#define main store_regression_original_main
#include "store_regression.cc"
#undef main
#include "src/cmd/command.h"
#include "src/cmd/set_prebuild.h"
#include "v13_e8_fit_fixture.h"

static void construction() {
    using namespace fit_fixture;
    for (unsigned ns : {0u, 1u}) {
        if (kSingleDatabase && ns) continue;
        for (unsigned k : {0u, 1u, 16u, 40u, 254u, 255u, 4096u}) {
            const std::string name(k, 'k');
            const Slice key(name.data(), k, ns);
            for (bool ttl : {false, true}) {
                const size_t header = 8 + k + (ns || k >= 255 ? 4 : 0) + (ttl ? 8 : 0);
                const unsigned end = longest;
                for (int limit : {0, 1, 2}) {
                    FlatStore store(16);
                    if (limit)
                        store.configure_maxmemory(true, limit == 1 ? 1u << 30 : 0,
                                                  MaxmemoryPolicy::NoEviction, 5);
                    unsigned embedded = 0, external = 0;
                    for (uint32_t n : {0u, 1u, end ? end - 1 : 0u, end, end + 1, 191u, 192u,
                                       193u, 200u, 231u, 232u, 233u, 255u, 256u, 257u,
                                       511u, 512u, 513u, 1023u, 1024u, 1025u}) {
                        const bool expected = fits(n);
                        bool decision = string_embeds(n);
#ifdef TOMO_EMBEDFIT_NEG_MAXMEMORY
                        if (limit && n) decision = false;
#endif
#ifdef TOMO_EMBEDFIT_NEG_CAP
                        if (n > 1) decision = false;
#endif
                        require(decision == expected,
                                "independent size rule under each quota");
                        const std::string bytes(n, 'v');
                        auto* object = store.make_set_string(key, Slice(bytes), ttl ? 123456 : -1);
                        require(object && object->key().key_eq(key) && object->has_ttl_slot() == ttl &&
                                    object->str_value() == Slice(bytes), "key, TTL and bytes");
                        require(object->encoding() == (expected ? Enc::Raw : Enc::Extern) &&
                                    !std::strcmp(string_encoding_name(object), expected ? "embstr" : "raw"),
                                "physical and reported encoding");
                        const size_t two = usable(header + 8) + usable(n);
                        require(kvobj_size(object) == (expected ? usable(header + n) : two),
                                "exact allocation charge");
                        // The allocator's classes are a quarter apart, whatever the setting is.
                        require(4 * kvobj_size(object) <= 5 * two, "at most a quarter more than two blocks");
                        expected ? ++embedded : ++external;
                        store.discard_set_value(object);
                    }
                    const auto& stats = store.embed_fit_stats();
                    require(stats.embed_free.load() == embedded && stats.extern_built.load() == external,
                            "construction counters follow physical classes");
                }
            }
        }
    }
}

static void reuse() {
    const Slice key("k");
    const auto h = FlatStore::hash_key(key);
    const unsigned end = fit_fixture::longest;
    FlatStore store(16);
    auto* first = store.make_set_string(key, Slice(std::string(end + 1, 'a')));
    require(first && first->encoding() == Enc::Extern &&
                store.insert(h, first) == FlatStore::InsertResult::Inserted, "external predecessor");
    const std::string shorter(end, 'b');
    require(store.try_overwrite(h, key, Slice(shorter)) == FlatStore::OverwriteResult::NotPossible &&
                first->vlen == end + 1 && first->str_data()[0] == 'a', "crossing C forces conversion");
    auto* live = store.make_set_string(key, Slice(shorter));
    require(live && live->encoding() == Enc::Raw &&
                store.insert(h, live) == FlatStore::InsertResult::Inserted, "convert on SET");
    const size_t before = store.object_bytes();
    store.set_cached_now_ms(1000);
    store.configure_maxmemory(true, 1u << 30, MaxmemoryPolicy::AllKeysLru, 5);
    store.set_cached_now_ms(1000 + 256000);
    require(store.object_bytes() == before && store.find_no_touch(h, key) == live &&
                store.object_idle_seconds(live) == 256, "old embedded value uses score without charge");
    const auto limit = store.script_exchange_memory_limit(UINT64_MAX);
    require(string_embeds(end) && !string_embeds(end + 1), "temporary limit preserves the layout");
    store.script_exchange_memory_limit(limit);
    const std::string equal(end, 'c');
#ifdef TOMO_EMBEDFIT_NEG_CONVERT
    auto* fresh = store.make_set_string(key, Slice(equal));
    require(fresh && store.insert(h, fresh) == FlatStore::InsertResult::Inserted, "forced rebuild");
#endif
    require(store.try_overwrite(h, key, Slice(equal)) == FlatStore::OverwriteResult::Updated &&
                store.find(h, key) == live && live->str_value() == Slice(equal) &&
                store.object_bytes() == before, "eligible overwrite reuses the embedded allocation");
    require(store.try_overwrite(h, key, Slice(std::string(end + 1, 'd'))) ==
                FlatStore::OverwriteResult::NotPossible, "leaving the prefix requires replacement");
    require(store.set_expire(h, key, 2000000) == FlatStore::TtlResult::Updated, "TTL reheader");
    auto* timed = store.find(h, key);
    require(timed && timed->expire_at_ms() == 2000000 && timed->str_value() == Slice(equal) &&
                timed->encoding() == Enc::Raw, "TTL reheader keeps the layout");
}

// CONFIG SET embed-max decides for the values that come. What is there stays where it is.
static void changed(bool armed) {
    using fit_fixture::set_embed_max;
    const Slice key("k");
    const auto h = FlatStore::hash_key(key);
    const std::string a(100, 'a'), b(100, 'b');
    FlatStore store(16);
    arm(store, armed);
    store.configure_maxmemory(true, 1u << 30, MaxmemoryPolicy::NoEviction, 5);  // or EXEC writes no value in place
    const auto set = [&](const std::string& bytes, Enc wanted, const char* why) {
        if (store.try_overwrite(h, key, Slice(bytes)) == FlatStore::OverwriteResult::NotPossible) {
            auto* next = store.make_set_string(key, Slice(bytes));
            require(next && store.insert(h, next) == FlatStore::InsertResult::Inserted, why);
        }
        const auto* now = store.find(h, key);
        require(now && now->encoding() == wanted && now->str_value() == Slice(bytes), why);
    };
    set_embed_max(100);
    set(a, Enc::Raw, "a value of just that length lives with its key");
    const KvObj* kept = store.find(h, key);
    for (uint32_t less : {99u, 0u}) {
        set_embed_max(less);
        require(store.find(h, key) == kept && kept->encoding() == Enc::Raw && kept->str_value() == Slice(a),
                "a value from before keeps its place");
        require(!store.exec_overwrite_target(h, key, Slice(b), nullptr),
                "a transaction does not write the new value into the old place");
    }
    set(b, Enc::Extern, "the next value gets a block of its own");
    set(a, Enc::Extern, "and so does the one after it");
    kept = store.find(h, key);
    set_embed_max(4096);
    require(store.find(h, key) == kept && kept->str_value() == Slice(a), "read at a higher setting");
    require(!store.exec_overwrite_target(h, key, Slice(b), nullptr), "no old place at a higher setting, too");
    set(b, Enc::Raw, "back with its key");
    require(armed || store.exec_overwrite_target(h, key, Slice(a), nullptr) == store.find(h, key),
            "a transaction writes in place what has the same place");
    set_embed_max(1024);
}

static void published(bool armed, unsigned n) {
    FlatStore storage(16);
    arm(storage, armed);
    const Slice key("k");
    const auto h = FlatStore::hash_key(key);
    const std::string value(n, 'r'), changed(n, 's'), replacement(n, 't');
    const auto expected = fit_fixture::fits(n) ? Enc::Raw : Enc::Extern;
    auto* object = storage.make_set_string(key, Slice(value));
    require(object && object->encoding() == expected &&
                storage.insert(h, object) == FlatStore::InsertResult::Inserted, "install value");
    if (armed) {
        const auto captured = storage.read_local_prefetch_capture(h, key);
        require(captured.object == object &&
                    object->read_local_str_value(object->read_local_flags()) == Slice(value),
                "local capture bytes");
        require(storage.try_overwrite(h, key, Slice(changed)) == FlatStore::OverwriteResult::NotPossible,
                "armed storage forbids reuse");
    }
    Group group({"k"});
    group.prepare(storage);
    auto* candidate = storage.make_set_string(key, Slice(changed), -1, false, true);
    require(candidate && candidate->encoding() == expected && storage.atomic_admit(key, candidate),
            "atomic candidate uses owner encoding");
    group.install(storage, 0, candidate);
    group.publish(storage);
    group.finish(storage);
    auto* live = storage.find(h, key);
    require(live && live->str_value() == Slice(changed), "candidate published bytes");
    storage.borrow(live->str_data());
    auto* next = storage.make_set_string(key, Slice(replacement));
    require(next && storage.insert(h, next) == FlatStore::InsertResult::Inserted, "replace while borrowed");
    require(live->str_value() == Slice(changed), "borrow preserves old bytes");
    storage.unborrow(live->str_data());
    require(storage.set_expire(h, key, 200000) == FlatStore::TtlResult::Updated, "deadline rebuild");
    auto* timed = storage.find(h, key);
    require(timed && timed->str_value() == Slice(replacement) && timed->expire_at_ms() == 200000,
            "deadline rebuild preserves bytes");
}

int main() {
    static_assert(kCollectionEmbedMax == 192);
#ifdef TOMO_EMBEDFIT_NEG_PREBUILD
    prebuild::routes = {};
#endif
    for (unsigned n : {192u, 512u, 513u, 1024u, 1025u, 4096u, 8191u, 8192u, 8193u})
        require(l4prebuild_policy(n) == (n > 8192), "initial producer route boundary");
    for (uint32_t bytes : {1024u, 0u, 64u, 5000u}) {
        fit_fixture::set_embed_max(bytes);
        require(prebuild::eligible(Slice("k"), Slice(std::string(9000, 'v')), 0, 1, false) &&
                    prebuild::eligible(Slice("k"), Slice(std::string(9000, 'v')), 0, 1, true),
                "a long value comes ready-made in a block of its own");
        construction();
        reuse();
        for (bool armed : {false, true})
            for (unsigned n : {1u, 193u, 1024u}) published(armed, n);
    }
    fit_fixture::set_embed_max(9000);
    require(!prebuild::eligible(Slice("k"), Slice(std::string(9000, 'v')), 0, 1, false),
            "a value that lives with its key is built by its owner");
    for (bool armed : {false, true}) changed(armed);
    for (uint32_t n : {188u, 189u, 190u, 191u, 192u, 193u}) {
        Compact compact;
        const std::string bytes(n, 'c');
        require(compact.append(Slice(bytes)), "compact payload");
        auto* object = kvobj_new_embedded_typeval(Slice("k"), Type::Hash, compact);
        require(bool(object) == (compact.encoded_bytes() <= 192), "collection boundary remains 192");
        kvobj_free(object);
    }
    std::puts("embedfit: PASS");
}
