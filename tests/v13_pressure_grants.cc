// Hold each owner at its actual rounded allocation. Owners whose grant was
// refused still rendezvous, so a missing window fails without hanging.
#define TOMO_RLHASH_TEST
#define main rlhash_main
#include "tests/rlhash_view_unit.cc"
#undef main
#include "src/cmd/t_hash_readlocal.cc"
#include <barrier>
#include <thread>

namespace {
std::barrier rendezvous(3);
thread_local size_t* observed;

void wait_for_observer() {
    rendezvous.arrive_and_wait();
    rendezvous.arrive_and_wait();
}

template<class Cache>
uint64_t reserved(const Cache& cache) {
    if constexpr (requires { cache.usage(); }) return cache.usage().reserved;
    if constexpr (requires { cache.reserved.load(); }) return cache.reserved.load();
    return 0;  // the base has no outstanding grant gauge
}

unsigned failures;
void check(bool ok, const char* what) {
    std::fprintf(stderr, "%s %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}

void trial(bool short_by_one) {
    Fixture owners[2];
    const std::string key = "grant";
    const auto hash = FlatStore::hash_key(slice(key));
    size_t usage[2]{}, bytes[2]{}, allocated[2]{};
    for (unsigned i : {0u, 1u}) {
        auto& f = owners[i];
        auto& s = f.shard.store();
        require(f.command({"HSET", key, "f", "value"}) == ":1\r\n", "seed");
        require(s.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::NoEviction, 1), "clock");
        usage[i] = s.accounted_bytes();
        f.warm(key);
        bytes[i] = f.view(key)->allocation;
        s.hash_view_clear_all();
        f.reclaim();
        require(s.accounted_bytes() == usage[i], "pricing released");
        // Disjoint allowances. Each worker can spend only its own last byte.
        s.script_exchange_memory_limit(usage[i] + bytes[i] - (i && short_by_one));
    }
    auto build = [&](unsigned i) {
        auto& f = owners[i];
        observed = &allocated[i];
        bool known = false;
        auto* note = f.cache().note(hash, known, false);
        require(note, "a place for the note");
        note->credit = UINT32_MAX;  // the reads before this build have paid for it
        tomo::build_view(f.shard.store(), f.cache(), *note, hash, slice(key), 0);
        observed = nullptr;
        if (!allocated[i]) wait_for_observer();
    };
    std::thread a(build, 0), b(build, 1);
    rendezvous.arrive_and_wait();
    const auto expected = bytes[0] + (short_by_one ? 0 : bytes[1]);
    check(allocated[0] == bytes[0] && allocated[0] + allocated[1] == expected,
          short_by_one ? "one exact fit and one refusal" : "two concurrent exact fits");
    check(reserved(owners[0].cache()) + reserved(owners[1].cache()) == expected &&
          owners[0].shard.store().accounted_bytes() == usage[0] + allocated[0] &&
          owners[1].shard.store().accounted_bytes() == usage[1] + allocated[1] &&
          !owners[0].view(key) && !owners[1].view(key), "reserved before publication");
    rendezvous.arrive_and_wait();
    a.join();
    b.join();
    for (unsigned i : {0u, 1u}) {
        auto& f = owners[i];
        check(!reserved(f.cache()) && f.shard.store().accounted_bytes() == usage[i] + allocated[i]
              && bool(f.view(key)) == bool(allocated[i]), "physical replaces reservation once");
        require(f.command({"HGET", key, "f"}) == "$5\r\nvalue\r\n", "reply after grant");
    }
}

void handoff() {
    Fixture destination, f;
    const std::string key = "moving";
    auto& s = f.shard.store();
    require(f.command({"HSET", key, "f", "value"}) == ":1\r\n", "seed");
    const auto base = s.accounted_bytes();
    f.warm(key);
    const auto* view = f.view(key);
    auto bytes = view->allocation;
    require(f.retired.empty(), "old frontier empty");
    s.rebind_read_local_retire_sink({&destination, [](void* ctx, void* owner, void* payload,
                                                      size_t len, ReadLocalRetireSink::ReclaimFn release) {
        static_cast<Fixture*>(ctx)->retired.push_back({owner, payload, len, release});
    }, &destination.blocks});
    s.hash_view_clear_all();
    require(f.retired.empty() && destination.retired.size() == 1 &&
            destination.retired.front().payload == view && view->find(Slice("f")), "new sink holds view");
    check(s.accounted_bytes() == base + bytes, "charged across handoff and unlink");
    destination.reclaim();
    check(s.accounted_bytes() == base, "destination grace returns original charge");
}
}

extern "C" void* __real_mallocx(size_t, int);
extern "C" void* __wrap_mallocx(size_t bytes, int flags) {
    if (observed) {
        require(!*observed, "one allocation per build");
        *observed = bytes;
        wait_for_observer();
    }
    return __real_mallocx(bytes, flags);
}

int main() {
    require(command_registry_init(false), "registry");
    trial(false);
    trial(true);
    handoff();
    return failures != 0;
}
