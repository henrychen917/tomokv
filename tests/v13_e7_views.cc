// Exercise the ordinary hash builder and the batch-boundary statistics that
// INFO reads. Keep both generations until explicitly draining the retire sink.
#define main rlhash_view_main
#include "tests/rlhash_view_unit.cc"
#undef main

namespace {
bool published(Shard& shard) {
    shard.publish_size();
    return shard.published_obj_bytes() + shard.published_size() * FlatStore::kSlotOverheadPerKey ==
           shard.store().accounted_bytes();
}
bool generations() {
    Fixture f;
    auto& s = f.shard.store();
    require(f.command({"HSET", "k", "f", "old"}) == ":1\r\n", "source");
    const auto start = s.accounted_bytes();
    f.warm("k");
    const auto first = f.view("k")->allocation;
    bool ok = s.accounted_bytes() == start + first && published(f.shard);
    s.hash_view_drop(FlatStore::hash_key(Slice("k")), HashViewDrop::Write);
    require(!f.view("k") && !f.retired.empty(), "deferred view");
    ok &= s.accounted_bytes() == start + first && published(f.shard);
    f.warm("k");
    const auto next = f.view("k")->allocation;
    ok &= s.accounted_bytes() == start + first + next && published(f.shard);
    f.reclaim();
    ok &= s.accounted_bytes() == start + next && published(f.shard);
    s.hash_view_clear_all();
    f.reclaim();
    return ok && s.accounted_bytes() == start && published(f.shard);
}
bool pressure() {
    Fixture f;
    auto& s = f.shard.store();
    require(f.command({"HSET", "k", "f", "value"}) == ":1\r\n", "source");
    require(s.configure_maxmemory(true, SIZE_MAX, MaxmemoryPolicy::NoEviction, 1), "clock");
    const auto exact = s.accounted_bytes();
    require(s.configure_maxmemory(true, exact, MaxmemoryPolicy::NoEviction, 1), "limit");
    for (int i = 0; i < 2; ++i)
        require(f.command({"HLEN", "k"}) == ":1\r\n", "owner reply");
    return !f.view("k") && f.count(HashViewCounter::RefusedBudget) &&
           s.accounted_bytes() == exact && published(f.shard);
}
bool pool_and_loan() {
    Shard shard;
    shard.init_private(nullptr, 0, TypeLimits{}, StreamLimits{});
    auto& s = shard.store();
    const Slice key("k");
    const auto hash = FlatStore::hash_key(key);
    void* entry = nullptr;
    require(s.atomic_prepare_plain(key, hash, 1, entry), "entry");
    s.atomic_discard_plain(entry);
    require(s.accounted_bytes() > 0, "cached entry");
    bool ok = published(shard);
    auto* value = kvobj_new_string(key, Slice("borrowed"));
    require(value && s.insert(hash, value) == FlatStore::InsertResult::Inserted, "borrowed");
    s.borrow(value->str_data());
    require(s.erase(hash, key), "unlink");
    ok &= published(shard);
    s.unborrow(value->str_data());
    return ok && published(shard);
}
}  // namespace

int main() {
    require(command_registry_init(false), "registry");
    unsigned passed = 0;
    auto check = [&](bool ok, const char* name) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
        passed += ok;
    };
    check(generations(), "view publication, retirement, replacement and grace");
    check(pressure(), "no headroom preserves owner reply");
    check(pool_and_loan(), "pool and wire loan published charges");
    std::printf("%u/3 passed\n", passed);
    return passed != 3;
}
