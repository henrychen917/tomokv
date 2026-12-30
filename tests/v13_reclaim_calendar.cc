// E3 integration witness. The range cut must remove key and field attention
// while keeping both registries charged. Exercise the actual erase entry.
#define main store_regression_main
#include "store_regression.cc"
#undef main

int main() {
    field_index_failure();
    FlatStore s(FlatStore::kMinCap);
    s.set_cached_now_ms(100);
    put(s, "k", "v", 180);
    auto* hash_value = hash_object("h");
    require(s.insert(hash("h"), hash_value) == FlatStore::InsertResult::Inserted, "field insert");
    if (!kSingleDatabase) {
        const Slice other("k", 1, 1);
        require(s.insert(s.hash_key(other), kvobj_new_string(other, Slice("v"), 195)) ==
                FlatStore::InsertResult::Inserted, "sibling insert");
    }
    const auto bytes = s.calendar_bytes();
    require(bytes && s.expire_count() == 1 + !kSingleDatabase && s.field_expire_count() == 1,
            "both calendar kinds active");
    std::atomic<uint64_t> epoch{1};
    std::atomic<bool> aborted{false};
    std::atomic<uint32_t> refs{0};
    auto* range = s.atomic_install_flush(nullptr, 0, &epoch, &aborted, &refs, 42, 0);
    require(range && s.atomic_flush_erase(*range), "namespace cut");
    s.atomic_flush_release(range);
    std::printf("calendar bytes before=%zu at_cut=%zu keys=%u fields=%u\n",
                bytes, s.calendar_bytes(), s.expire_count(), s.field_expire_count());
    require(!s.field_expire_count() && s.expire_count() == !kSingleDatabase,
            "only selected generation disappears");
    require(s.calendar_bytes() == bytes, "calendar allocations retained until owner service");
}
