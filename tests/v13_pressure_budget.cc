// Price a real view, hold its reclaim callback across a limit reduction
// and distinguish genuine relief from refunding a failed construction.
#define TOMO_RLHASH_TEST
#define main rlhash_main
#include "tests/rlhash_view_unit.cc"
#undef main
#include "src/core/server.h"
#include "src/cmd/client_pause.h"
#include "src/cmd/t_hash_readlocal.cc"

// Blocks kept for reuse are no data: they stand in no admission's way, and no view is shed for them.
static bool fits_beside_spares(bool insert) {
    Fixture f;
    const std::string key = "held";
    auto& s = f.shard.store();
    f.command({"HSET", key, "f", "v"});
    require(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::NoEviction, 1), "clock");
    f.warm(key);
    const size_t view = f.view(key)->allocation;
    const size_t base = s.accounted_bytes();
    // The cache keeps up to the number asked for. Hold both atomic
    // candidates at once so the second cannot reuse the first.
    auto* spare = s.make_set_string(Slice("spare"), Slice("1"), -1, false, true);
    require(spare != nullptr, "spare allocation");
    const size_t pooled = kvobj_capacity(spare);
    auto* twin = s.make_set_string(Slice("spare"), Slice("2"), -1, false, true);
    require(twin && kvobj_capacity(twin) == pooled, "same-class spare");
    s.atomic_discard_value(spare);
    s.atomic_discard_value(twin);
    require(s.accounted_bytes() == base + 2 * pooled && s.charged_bytes() == base,
            "both spares counted, neither charged to the limit");
    size_t limit = base;
    bool accepted;
    if (insert) {
        const Slice fresh("fresh");
        auto* value = kvobj_new_int(fresh, 2);
        require(value != nullptr, "incoming allocation");
        limit += FlatStore::kSlotOverheadPerKey + kvobj_size(value);
        s.script_exchange_memory_limit(limit);
        accepted = s.insert(FlatStore::hash_key(fresh), value) == FlatStore::InsertResult::Inserted;
        if (!accepted) kvobj_free(value);
    } else {
        s.script_exchange_memory_limit(limit);
        accepted = s.budget_admit(slice(key));
    }
    return accepted && f.view(key) && view && f.retired.empty() && s.charged_bytes() == limit &&
           s.size() == 1u + insert;
}

enum class Barrier { Policy, Snapshot, Pause };
static bool maintenance(Barrier barrier) {
    Fixture f;
    auto& s = f.shard.store();
    const std::string key = "held";
    f.command({"HSET", key, "f", "v"});
    const auto policy = barrier == Barrier::Policy ? MaxmemoryPolicy::NoEviction
                                                    : MaxmemoryPolicy::AllKeysRandom;
    require(s.configure_maxmemory(true, UINT64_MAX, policy, 64), "clock");
    const auto base = s.accounted_bytes();
    f.warm(key);
    const auto bytes = f.view(key)->allocation;
    auto* spare = s.make_set_string(Slice("spare"), Slice("1"), -1, false, true);
    require(spare != nullptr, "spare");
    s.atomic_discard_value(spare);
    require(s.accounted_bytes() > base + bytes, "both pools charged");
    if (barrier == Barrier::Snapshot)
        require(s.snapshot_prepare(1, 1000) == FlatStore::SnapshotWriteResult::Ready &&
                    s.snapshot_mark(0, 1000) && s.snapshot_active(), "active snapshot");
    std::atomic<uint64_t> deadline{barrier == Barrier::Pause ? UINT64_MAX : 0};
    const auto* old = client_pause_expiry_clock.exchange(&deadline);
    s.script_exchange_memory_limit(base - 1);
    const bool held = !s.evict_over_limit() && !f.view(key) && !f.retired.empty() &&
                      s.accounted_bytes() == base + bytes && s.size() == 1;
    client_pause_expiry_clock.store(old);
    if (barrier == Barrier::Snapshot) s.snapshot_cancel();
    f.reclaim();
    require(s.configure_maxmemory(true, base - 1, MaxmemoryPolicy::AllKeysRandom, 64), "resume");
    return held && s.accounted_bytes() == base && s.evict_over_limit() == 1 && !s.size();
}

static bool local_batch() {
    Fixture f;
    auto& s = f.shard.store();
    const std::string key = "first";
    f.command({"HSET", key, "f", "v"});
    require(f.command({"SET", "last", "old"}) == "+OK\r\n", "last resident");
    require(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::AllKeysRandom, 64), "clock");
    const auto base = s.accounted_bytes();
    f.warm(key);
    s.script_exchange_memory_limit(base);
    const std::vector<std::string> values{"MSET", key, std::string(8192, 'x'), "last", "new"};
    Op op;
    args(op, values);
    op.mark_local_xshard();
    op.spec->handler(f.shard, op);
    const std::string_view reply(op.reply.data(), op.reply.size());
    const bool held = reply.starts_with("-OOM") && !f.view(key) && !f.retired.empty() &&
                      s.size() == 2 && !s.slot_promises();
    f.reclaim();
    return held && f.command({"GET", "last"}) == "$3\r\nold\r\n" &&
           f.command({"HGET", key, "f"}) == "$1\r\nv\r\n";
}

int main() {
    require(command_registry_init(false), "registry");
    unsigned failures = 0;
    auto check = [&](bool ok, const char* name) {
        std::fprintf(stderr, "%s %s\n", ok ? "PASS" : "FAIL", name);
        failures += !ok;
    };
    check(fits_beside_spares(false), "non-evicting gate fits beside spares");
    check(fits_beside_spares(true), "exact insert fits beside spares");
    check(maintenance(Barrier::Policy), "shed under noeviction and resume");
    check(maintenance(Barrier::Snapshot), "shed during snapshot and resume");
    check(maintenance(Barrier::Pause), "shed during CLIENT PAUSE and resume");
    check(local_batch(), "Local sheds before protecting every batch participant");
    Fixture f;
    const std::string key = "cache";
    auto& s = f.shard.store();
    const auto directory = FlatStore::hash_view_directory_bytes(f.cache().view_directory().mask + 1);
    check(s.accounted_bytes() == directory, "directory charged before first use");
    f.command({"HSET", key, "f", "value"});
    require(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::AllKeysLru, 1), "clock");
    const auto initial = s.accounted_bytes();
    auto read = [&] { require(f.command({"HGET", key, "f"}) == "$5\r\nvalue\r\n", "reply"); };
    f.warm(key);
    const auto bytes = f.view(key)->allocation;
    // With one resident the random sample can miss. Give the deterministic
    // sparse-table cursor one full pass, both while pinned and after grace.
    auto sweep = [&] {
        uint32_t removed = 0;
        for (uint64_t i = 0; i < s.capacity() && !removed; i += FlatStore::kSampleProbeAttempts)
            removed = s.evict_over_limit();
        return removed;
    };
    check(s.accounted_bytes() == initial + bytes, "physical publication");
    s.script_exchange_memory_limit(initial);
    s.evict_over_limit();
    check(!f.view(key) && s.size() == 1 && !f.retired.empty(), "shed before evict");
    if (f.view(key)) s.hash_view_clear_all();
    check(s.accounted_bytes() == initial + bytes && !sweep() && s.size() == 1,
          "pinned debt alone cannot evict");
    f.reclaim();
    check(s.accounted_bytes() == initial, "actual free");
    s.script_exchange_memory_limit(initial + bytes - 1);
    read(); read();
    check(!f.view(key), "one byte short");
    s.script_exchange_memory_limit(initial + bytes);
    read();
    check(f.view(key) && s.accounted_bytes() == initial + bytes, "exact-fit reopening");
    s.hash_view_clear_all();
    f.reclaim();
    s.script_exchange_memory_limit(UINT64_MAX - 1);
    hash_view_fail_allocations = 1;
    read(); read();
    require(!hash_view_fail_allocations, "allocation failure reached");
    read(); read();
    check(!f.view(key) && s.accounted_bytes() == initial, "refund cannot trigger rebuild");
    s.script_exchange_memory_limit(UINT64_MAX);
    read();
    check(f.view(key) != nullptr, "new funding reopens");
    // The fixed directory stays allocated after all arrays are free.
    // It cannot promise a future grace refund to an over-limit owner.
    s.hash_view_clear_all();
    f.reclaim();
    require(s.accounted_bytes() == initial, "fully drained");
    s.script_exchange_memory_limit(initial - 1);
    check(sweep() == 1 && !s.size(), "eviction resumes after grace");
    f.reclaim();
    return failures != 0;
}
