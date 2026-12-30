// Bounded allocation witness; reuse the storage fixture's real snapshot hooks and fail-fast spies.
#define main store_regression_original_main
#include "store_regression.cc"
#undef main

static bool measuring = false;
static size_t allocations = 0, frees = 0, copied = 0;
#ifdef TOMO_JEMALLOC
extern "C" void* __real_mallocx(size_t, int);
extern "C" void __real_sdallocx(void*, size_t, int);
extern "C" void* __wrap_mallocx(size_t n, int flags) {
    if (measuring) ++allocations;
    return __real_mallocx(n, flags);
}
extern "C" void __wrap_sdallocx(void* p, size_t n, int flags) {
    if (measuring && p) ++frees;
    __real_sdallocx(p, n, flags);
}
#endif
extern "C" void* __real_malloc(size_t);
extern "C" void __real_free(void*);
extern "C" void* __wrap_malloc(size_t n) {
    if (measuring) ++allocations;
    return __real_malloc(n);
}
extern "C" void __wrap_free(void* p) {
    if (measuring && p) ++frees;
    __real_free(p);
}
extern "C" void* __real_memcpy(void*, const void*, size_t);
extern "C" void* __wrap_memcpy(void* d, const void* s, size_t n) {
    if (measuring) copied += n;
    return __real_memcpy(d, s, n);
}
static void set_value(FlatStore& s, Slice key, Slice value) {
    const auto h = FlatStore::hash_key(key);
    const auto result = s.try_overwrite(h, key, value);
    if (result == FlatStore::OverwriteResult::Updated) return;
    require(result == FlatStore::OverwriteResult::NotPossible, "overwrite admission");
    require(s.insert(h, s.make_set_string(key, value)) == FlatStore::InsertResult::Inserted,
            "SET replacement");
}
int main(int argc, char**) {
    const bool baseline = argc > 1;
    const Slice key("key", 3);
    for (uint32_t n : {64u, 193u, 256u, 1024u, 2048u, 4096u}) {
        FlatStore store(64);
        std::string a(n, 'a'), b(n, 'b');
        set_value(store, key, Slice(a));
        allocations = frees = copied = 0;
        measuring = true;
        set_value(store, key, Slice(b));
        measuring = false;
        std::printf("%u alloc=%zu free=%zu memcpy_bytes=%zu value_bytes=%u\n",
                    n, allocations, frees, copied, n);
        require(store.find(FlatStore::hash_key(key), key)->str_value() == Slice(b), "SET bytes");
        if (!baseline && (n == 2048 || n == 4096))
            require(allocations == 0 && frees == 0, "external SET has zero allocations/frees");
    }
    if (baseline) return 0;
    const uint64_t h = FlatStore::hash_key(key);
    using R = FlatStore::OverwriteResult;
    {
        FlatStore s(64);
        std::string a(1100, 'a'), b(1110, 'b'), c(1280, 'c'), d(1281, 'd');
        set_value(s, key, Slice(a));
        KvObj* original = s.find(h, key);
        const auto footprint = s.object_bytes();
        require(s.try_overwrite(h, key, Slice(c)) == R::Updated, "same-class growth");
        require(s.try_overwrite(h, key, Slice(b)) == R::Updated, "same-class shrink");
        require(s.find(h, key) == original && original->str_value() == Slice(b), "length and bytes");
        FlatStore fresh(64);
        set_value(fresh, key, Slice(b));
        require(s.object_bytes() == footprint && footprint == fresh.object_bytes(), "exact resident bytes");
        require(s.try_overwrite(h, key, Slice(d)) == R::NotPossible, "class growth falls back");
        set_value(s, key, Slice(d));
        require(s.find(h, key) != original && s.find(h, key)->str_value() == Slice(d), "replacement growth");
        require(s.try_overwrite(h, key, Slice(std::string(64, 'e'))) == R::NotPossible,
                "external to embedded falls back");
        original = s.find(h, key);
        const char* borrowed = original->str_data();
        s.borrow(borrowed);
        require(s.try_overwrite(h, key, Slice(d)) == R::NotPossible, "borrowed overwrite falls back");
        set_value(s, key, Slice(std::string(1281, 'z')));
        require(std::string(borrowed, 1281) == d, "borrowed predecessor retained");
        s.unborrow(borrowed);
        require(s.external_inplace_overwrites() == 2, "counter counts only successful reuse");
    }
    {
        FlatStore s(64);
        std::string a(1100, 'a'), suffix(10, 'b'), patch(4, 'c');
        set_value(s, key, Slice(a));
        auto* original = s.find(h, key);
        require(s.try_external_patch(h, key, Slice(suffix), 1100, 1110, true) == R::Updated,
                "APPEND capacity reuse");
        require(original->str_value() == Slice(a + suffix), "APPEND bytes and length");
        require(s.try_external_patch(h, key, Slice(patch), 4, 1110, true) == R::Updated,
                "SETRANGE inside length");
        std::string expected = a + suffix;
        expected.replace(4, 4, patch);
        require(original->str_value() == Slice(expected), "SETRANGE bytes");
        require(s.try_external_patch(h, key, Slice(patch), 1276, 1280, true) == R::Updated,
                "SETRANGE capacity growth");
        expected.resize(1276, '\0'); expected += patch;
        require(original->str_value() == Slice(expected), "SETRANGE zero gap");
        require(s.find(h, key) == original, "patch retains object");
    }
    {
        FlatStore s(64);
        std::string a(1100, 'a'), b(1110, 'b');
        s.set_cached_now_ms(100);
        require(s.insert(h, s.make_set_string(key, Slice(a), 1000)) == FlatStore::InsertResult::Inserted,
                "TTL fixture");
        require(s.try_overwrite(h, key, Slice(b)) == R::NotPossible, "SET TTL uses replacement");
        require(s.try_external_patch(h, key, Slice("x", 1), 5, 1100, true) == R::Updated,
                "patch preserves TTL");
        require(s.expire_count() == 1 && s.deadline(h, s.find(h, key)) == 1000, "TTL index preserved");
        set_value(s, key, Slice(b));
        require(s.expire_count() == 0 && !s.find(h, key)->has_ttl(), "SET clears TTL");
        FlatStore fresh(64); set_value(fresh, key, Slice(b));
        require(s.object_bytes() == fresh.object_bytes(), "cleared TTL footprint exact");
    }
    {
        FlatStore s(64);
        std::string a(2048, 'a'), b(2048, 'b');
        set_value(s, key, Slice(a));
        KvObj* original = s.find(h, key);
        require(s.snapshot_prepare(1, 100) == FlatStore::SnapshotWriteResult::Ready &&
                    s.snapshot_mark(0, 100), "snapshot marked");
        s.snapshot_progress(1, 2048);
        require(FlatStoreRegressionTest::capturing_record(s, original), "partial serialization active");
        require(s.try_overwrite(h, key, Slice(b)) == R::NotPossible, "capturing snapshot falls back");
        require(original->str_value() == Slice(a), "snapshot preimage unchanged");
        // The write ends the record under way first. It is short, so that is one call.
        require(s.snapshot_prepare_write(h, key) == FlatStore::SnapshotWriteResult::Ready &&
                    !FlatStoreRegressionTest::capturing_record(s, original),
                "a write completes the record that captures its object");
        std::string serialized;
        for (unsigned i = 0; i < 8 && s.snapshot_active(); ++i) {
            s.snapshot_progress(4096, 2048);
            if (auto chunk = s.snapshot_take_chunk()) {
                serialized.append(reinterpret_cast<const char*>(chunk->bytes.data()), chunk->bytes.size());
                s.snapshot_handoff_complete();
            }
        }
        require(!s.snapshot_active() && !s.snapshot_failed(), "bounded snapshot finished");
        set_value(s, key, Slice(b));
        require(s.find(h, key)->str_value() == Slice(b) && serialized.find(a) != std::string::npos &&
                    serialized.find(b) == std::string::npos, "snapshot contains old value after overwrite");
    }
    {
        FlatStore s(64);
        std::string a(2048, 'a'), b(2048, 'b');
        set_value(s, key, Slice(a));
        require(s.atomic_script_pin(h, key), "script reservation installed");
        require(s.try_overwrite(h, key, Slice(b)) == R::NotPossible, "script reservation falls back");
        s.atomic_script_unpin(h, key);
        Group group({"key"}); group.prepare(s);
        group.install(s, 0, string_object("key", a)); group.publish(s);
        require(s.atomic_pending_entries() == 1, "pending atomic record installed");
        require(s.try_overwrite(h, key, Slice(b)) == R::NotPossible, "atomic record falls back");
        group.finish(s);
    }
    {
        FlatStore s(64);
        std::string a(2048, 'a'), b(2048, 'b');
        set_value(s, key, Slice(a));
        auto* original = s.find(h, key);
        s.configure_maxmemory(true, 1, MaxmemoryPolicy::NoEviction, 64);
        require(s.try_overwrite(h, key, Slice(b)) == R::MaxmemoryOom, "maxmemory admission retained");
        require(original->str_value() == Slice(a) && s.external_inplace_overwrites() == 0,
                "OOM leaves bytes and counter unchanged");
    }
    {
        FlatStore s(64); arm(s, true);
        std::string a(2048, 'a'), b(2048, 'b');
        set_value(s, key, Slice(a));
        require(s.try_overwrite(h, key, Slice(b)) == R::NotPossible, "read-local immutable");
        require(s.external_inplace_overwrites() == 0, "read-local never fires reuse");
    }
    std::puts("PASS valcost semantics");
    return 0;
}
