// Exercise same-owner lowering directly, with no listener, worker or scheduler.
#include "v13_local_fixture.h"
using namespace data_test;

static int countdown = -1;
static bool refused;
#ifdef TOMO_JEMALLOC
extern "C" void* __real_mallocx(size_t, int);
extern "C" void* __wrap_mallocx(size_t bytes, int flags) {
    if (countdown >= 0 && countdown-- == 0) {
        refused = true;
        return nullptr;
    }
    return __real_mallocx(bytes, flags);
}
#else
extern "C" void* __real_malloc(size_t);
extern "C" void* __wrap_malloc(size_t bytes) {
    if (countdown >= 0 && countdown-- == 0) {
        refused = true;
        return nullptr;
    }
    return __real_malloc(bytes);
}
#endif

static void attempt(Results& results, Args command, Args seed, Args read, const char* mode) {
    Fixture f;
    const bool batch = seed.empty();
    if (!batch) {
        require(f.call(seed).at(0) != '-', "seed mover");
        require(f.call({"PEXPIREAT", "a", "5000"}) == ":1\r\n", "source ttl");
    }
    const bool capture = std::string_view(mode) == "capture";
    const bool inject = std::string_view(mode) == "alloc";
    if (capture) f.fill_capture(batch ? 1 : 0);
    if (!capture && !inject) {
        Fixture one;
        require(one.store.configure_maxmemory(true, UINT64_MAX, MaxmemoryPolicy::NoEviction, 1),
                "control limit");
        require(one.call({"SET", "a", "first"}) == "+OK\r\n", "control pair");
        require(f.store.configure_maxmemory(true, one.store.accounted_bytes(),
                                           MaxmemoryPolicy::NoEviction, 1), "one-pair limit");
    }
    const auto original = f.call(read);
    const auto bytes = f.store.accounted_bytes();
    const auto count = f.store.size();
    Request req(command);
    refused = false;
    if (inject) countdown = command.front() == "RENAME" ? 0 : 1;
    if (capture) f.arm_growth();
    req.run(f.sh);
    if (capture) f.check_growth();
    countdown = -1;
    const auto reply = req.reply();
    const bool intact = original == f.call(read) && !f.lookup(Slice("b", 1)) &&
                        f.store.accounted_bytes() == bytes && f.store.size() == count &&
                        (batch || f.call({"PEXPIRETIME", "a"}) == ":5000\r\n");
    std::printf("  reply=%.*s size=%zu->%zu charge=%zu->%zu armed=%d\n",
                static_cast<int>(reply.size()) - 2, reply.c_str(), size_t(count),
                size_t(f.store.size()), bytes, f.store.accounted_bytes(),
                inject ? refused : capture ? f.store.snapshot_active() : f.store.maxmemory_enabled());
    results.check((!inject || refused) && (!capture || f.store.snapshot_active()) &&
                      (!capture || reply == "-ERR keyspace insert failed\r\n") &&
                      reply.starts_with('-') && intact && !f.store.slot_promises(),
                  command.front() + " " + mode);
}

// Retirement runs synchronously just after each replacement slot is published.
// At each of those three distinct cuts every changed cell must still be open.
struct BatchProbe {
    Fixture f;
    KvBlockCache blocks;
    std::array<std::string,4> keys{"first", "middle", "last", "neighbor"};
    std::array<uint64_t,4> hashes{}, epoch{};
    std::array<KvObj*,4> old{};
    unsigned retired = 0;
    void observe(void* payload) {
        require(retired < 3 && old[retired] == payload, "retire in change order");
        ++retired;
        auto& s = f.store;
        require(s.foreign_read_unsafe_refs() == 3 && s.foreign_read_occupied_cells() == 3,
                "all three cells open together");
        for (unsigned i = 0; i < 4; ++i) {
            auto* current = f.lookup(Slice(keys[i]));
            require(current && (current != old[i]) == (i < retired), "exact installed prefix");
            require(s.foreign_read_key_unsafe(hashes[i]) == (i < 3) &&
                    s.foreign_read_cell_epoch(hashes[i]) == epoch[i] + (i < 3),
                    "all and only changed cells open once during each replacement");
        }
    }
    void run(Results& out) {
        auto& s = f.store;
        require(s.prepare_read_local(), "read cells");
        s.configure_read_local(true, {this,
            [](void* context, void* owner, void* payload, size_t n, ReadLocalRetireSink::ReclaimFn reclaim) {
                static_cast<BatchProbe*>(context)->observe(payload);
                reclaim(owner, payload, n);
            }, &blocks});
        for (unsigned i = 0; i < 4; ++i) {
            hashes[i] = FlatStore::hash_key(Slice(keys[i]));
            for (unsigned j = 0; j < i; ++j)
                require(s.foreign_read_filter_index(hashes[i]) != s.foreign_read_filter_index(hashes[j]),
                        "distinct filter cells");
            require(f.call({"SET", keys[i], "old"}) == "+OK\r\n", "seed batch");
            old[i] = f.lookup(Slice(keys[i]));
            epoch[i] = s.foreign_read_cell_epoch(hashes[i]);
            require(old[i] && !s.foreign_read_key_unsafe(hashes[i]), "initially safe");
        }
        require(f.call({"MSET",keys[0],"one",keys[1],"two",keys[2],"end"}) == "+OK\r\n",
                "local batch committed");
        bool closed = retired == 3 && !s.foreign_read_unsafe_refs() && !s.foreign_read_occupied_cells();
        const std::string expected[] = {"one","two","end","old"};
        for (unsigned i = 0; i < 4; ++i)
            closed &= !s.foreign_read_key_unsafe(hashes[i]) &&
                      s.foreign_read_cell_epoch(hashes[i]) == epoch[i] + 2*(i < 3) &&
                      f.call({"GET",keys[i]}) == "$3\r\n"+expected[i]+"\r\n";
        s.configure_read_local(false, {});
        out.check(closed, "local batch brackets three replacements and leaves neighbor safe");
    }
};

int main() {
    require(command_registry_init(false), "registry");
    Results results;
    BatchProbe{}.run(results);
    for (std::string verb : {"MSET", "MSETNX"}) {
        for (auto mode : {"capture", "alloc", "budget"})
            attempt(results, {verb, "a", "first", "b", "second"}, {}, {"GET", "a"}, mode);
        Fixture f;
        f.fill_capture(1);
        f.arm_growth();
        results.check(f.call({verb, "a", "first", "a", "last"}) ==
                          (verb == "MSET" ? "+OK\r\n" : ":1\r\n") &&
                          f.call({"GET", "a"}) == "$4\r\nlast\r\n" && !f.store.slot_promises(),
                      verb + " duplicate");
        f.check_growth();
    }
    for (auto mode : {"capture", "alloc"}) {
        attempt(results, {"RENAME", "a", "b"}, {"SET", "a", "first"}, {"GET", "a"}, mode);
        attempt(results, {"SMOVE", "a", "b", "x"}, {"SADD", "a", "x", "y"},
                {"SMEMBERS", "a"}, mode);
        attempt(results, {"LMOVE", "a", "b", "LEFT", "RIGHT"}, {"RPUSH", "a", "x", "y"},
                {"LRANGE", "a", "0", "-1"}, mode);
    }
    return results.finish();
}
