// Boundary probes derive the limit from a control command or the allocator classes.
#include "v13_local_fixture.h"
#include "v13_e8_fit_fixture.h"
using namespace data_test;
namespace {
const Slice key("k");
void quota(Fixture& f, size_t bytes) {
    require(f.store.configure_maxmemory(true, bytes, MaxmemoryPolicy::NoEviction, 1), "quota");
}
void seed(Fixture& f, const Args& initial, bool capture) {
    quota(f, SIZE_MAX);
    if (!initial.empty()) require(!f.call(initial).starts_with('-'), "seed");
    if (capture) {
        f.capture();
        if (!initial.empty()) f.preimage(key);
    }
}
void family(Results& out, const Args& initial, const Args& mutation) {
    for (bool capture : {false, true}) {
        for (bool existing : {false, true}) {
            const auto& before = existing ? initial : Args{};
            Fixture control;
            seed(control, before, capture);
            const auto old = control.call({"DUMP", "k"});
            const auto start = control.store.accounted_bytes();
            const auto success = control.call(mutation);
            while (control.store.reclaim_due()) require(control.store.reclaim_step(), "control retired");
            const auto fit = control.store.accounted_bytes();
            const auto committed = control.call({"DUMP", "k"});
            require(!success.starts_with('-') && fit > start && committed != old, "growth control");
            for (int delta : {-1, 0, 1}) {
                Fixture f;
                seed(f, before, capture);
                quota(f, fit + delta);
                const auto reply = f.call(mutation);
                while (f.store.reclaim_due()) require(f.store.reclaim_step(), "candidate retired");
                const auto actual = f.call({"DUMP", "k"});
                const auto charged = f.store.accounted_bytes();
                const bool ok = delta < 0 ? reply.starts_with("-OOM") && old == actual &&
                                            charged == start
                                          : reply == success && committed == actual && charged == fit;
                const auto* resident = f.lookup(key);
                const auto physical = resident ? kvobj_size(resident) : 0;
                out.check(ok && f.store.object_bytes() == physical &&
                          f.store.snapshot_active() == capture,
                          mutation[0] + (existing ? " existing" : " new") +
                          (capture ? " capture " : " ") + std::to_string(delta));
            }
        }
    }
}

void pause_with_candidates(Results& out) {
    Fixture f;
    auto& s = f.store;
    quota(f, SIZE_MAX);
    const auto count = s.capacity() / 2;
    for (size_t i = 0; i < count; ++i)
        require(f.call({"SET", std::to_string(i), "v"}) == "+OK\r\n", "eviction seed");
    std::atomic<uint64_t> until{UINT64_MAX};
    client_pause_expiry_clock.store(&until);
    const auto limit = s.accounted_bytes() - 1;
    require(s.configure_maxmemory(true, limit, MaxmemoryPolicy::AllKeysRandom, 1),
            "lower quota");
    const bool held = s.evict_over_limit() == 0 && s.size() == count;
    client_pause_expiry_clock.store(nullptr);
    const bool resumed = s.evict_over_limit() == 1 && s.size() == count - 1;
    out.check(held && resumed, "WRITE pause and resume with available victims");
}

// LocalBatch takes D9 capacity without reserving version bytes. The first
// occurrence of k is discarded, and a wire loan retains the full old value.
void local_batch(Results& out, bool capture, bool loan) {
    using fit_fixture::usable;
    Fixture f;
    auto& s = f.store;
    const std::string old(2048, 'o'), small = "embedded", large(4096, 'v');
    seed(f, {"SET", "k", old}, capture);
    const auto* previous = f.lookup(key);
    require(previous && previous->encoding() == Enc::Extern && !s.object_idle_seconds(previous),
            "external predecessor, used now");
    const auto* data = previous->str_data();
    if (loan) s.borrow(data);
    const auto start = s.accounted_bytes();
    constexpr size_t header = sizeof(KvObj) + 1;
    const auto resident = usable(header + small.size()) + usable(header + sizeof(void*)) +
                          usable(large.size()) + 2 * FlatStore::kSlotOverheadPerKey;
    const auto fit = resident + (loan ? usable(header + sizeof(void*)) + usable(old.size()) : 0);
    const Args batch{"MSET", "k", large, "n", large, "k", small};
    f.sh.set_cached_now_ms(256000);
    s.set_no_touch(loan);
    quota(f, fit - 1);
    require(f.call(batch).starts_with("-OOM") && s.accounted_bytes() == start &&
                !s.slot_promises() && f.lookup(key) == previous && !f.lookup(Slice("n")),
            "one byte short leaves both keys and charges intact");
    quota(f, fit);
    require(f.call(batch) == "+OK\r\n", "exact local batch quota");
    const auto* a = f.lookup(key);
    const auto* b = f.lookup(Slice("n"));
    bool ok = a && b && a->encoding() == Enc::Raw && b->encoding() == Enc::Extern &&
              a->str_value() == Slice(small) && b->str_value() == Slice(large) &&
              // An idle time is up to a second short, never long.
              s.object_idle_seconds(a) + 1u >= (loan ? 256u : 0u) &&
              s.object_idle_seconds(a) <= (loan ? 256u : 0u) && !s.object_idle_seconds(b) &&
              !s.slot_promises() && s.accounted_bytes() == fit && s.snapshot_active() == capture;
    if (loan) {
        ok &= !std::memcmp(data, old.data(), old.size());
        s.unborrow(data);
    }
    out.check(ok && s.accounted_bytes() == resident && !s.outstanding_borrows(),
              std::string("MSET exact quota") + (capture ? " capture" : "") +
                  (loan ? " loan NO-TOUCH" : " replacement"));
}

#ifdef TOMO_JEMALLOC
int64_t live() {
    auto read = [](const char* name) {
        uint64_t v;
        size_t n = sizeof v;
        require(mallctl(name, &v, &n, nullptr, 0) == 0 && n == sizeof v, "allocator stats");
        return static_cast<int64_t>(v);
    };
    return read("thread.allocated") - read("thread.deallocated");
}
#endif
void release(Results& out, const std::vector<Args>& ops, const std::string& name) {
    Fixture f;
    require(f.call({"SET", "warm", "x"}) == "+OK\r\n" &&
            f.call({"DEL", "warm"}) == ":1\r\n", "initialize reclaim storage");
    while (f.store.reclaim_due()) require(f.store.reclaim_step(), "drain warmup");
    for (auto& args : ops) require(!f.call(args).starts_with('-'), "allocation setup");
    auto& s = f.store;
    // Erasing the last hash releases its field calendar as well as the object.
    const auto charge = s.object_bytes() + s.calendar_bytes();
    require(charge && charge + FlatStore::kSlotOverheadPerKey == s.accounted_bytes(),
            "single resident and its calendar counted once");
#ifdef TOMO_JEMALLOC
    const auto capacity = s.capacity();
    const auto before = live();
#endif
    require(s.erase(FlatStore::hash_key(key), key), "erase");
    while (s.reclaim_due()) require(s.reclaim_step(), "finish physical release");
#ifdef TOMO_JEMALLOC
    const auto freed = before - live() + (int64_t(s.capacity()) - int64_t(capacity)) * int64_t(sizeof(uint64_t));
    std::printf("  charged=%zu freed=%ld\n", charge, long(freed));
    require(charge == size_t(freed), "jemalloc release matches the charge");
#endif
    out.check(!s.object_bytes() && !s.calendar_bytes() && !s.accounted_bytes(), name);
}
}  // namespace

int main() {
    require(command_registry_init(false), "registry");
    Results out;
    pause_with_candidates(out);
    const std::string big(4096, 'v');
    family(out, {"HSET", "k", "f", big}, {"HSET", "k", "f", big + big});
    family(out, {"RPUSH", "k", big}, {"RPUSH", "k", big, big});
    family(out, {"SADD", "k", big}, {"SADD", "k", big + big});
    // Compact scores isolate class boundaries from skiplist height draws.
    family(out, {"ZADD", "k", "1", "a"},
           {"ZADD", "k", "2", std::string(TypeLimits{}.zset.max_value, 'm')});
    family(out, {"XADD", "k", "1-0", "f", big}, {"XADD", "k", "2-0", "f", big});
    const std::string name(81, 'g');
    release(out, {{"HSET", "k", "a", big, name, "b"},
                  {"HPEXPIRE", "k", "100", "FIELDS", "2", "a", name}}, "hash field TTL table");
    release(out, {{"XADD", "k", "1-0", name, big}, {"XGROUP", "CREATE", "k", name, "0"},
                  {"XCLAIM", "k", name, name, "0", "1-0", "FORCE"},
                  {"XCLAIM", "k", name, "other", "0", "1-0", "FORCE"}}, "group, consumers and PEL");
    for (bool capture : {false, true})
        for (bool loan : {false, true}) local_batch(out, capture, loan);
    return out.finish();
}
