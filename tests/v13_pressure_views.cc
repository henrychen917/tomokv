// Compile the real owner-side builder with the existing allocation fault hook.
#define TOMO_RLHASH_TEST
#define main rlhash_main
#include "tests/rlhash_view_unit.cc"
#undef main
#include "src/core/server.h"
#include "src/cmd/t_hash_readlocal.cc"

namespace {
bool refuse_directory;
unsigned attempts, failures;
void check(bool ok, const char* what) {
    std::fprintf(stderr, "%s %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}
}
extern "C" void* __real__ZnwmSt11align_val_tRKSt9nothrow_t(
    size_t, std::align_val_t, const std::nothrow_t&) noexcept;
extern "C" void* __wrap__ZnwmSt11align_val_tRKSt9nothrow_t(
    size_t bytes, std::align_val_t align, const std::nothrow_t& tag) noexcept {
    if (bytes == sizeof(HashViewCache) && align == std::align_val_t(alignof(HashViewCache))) {
        ++attempts;
        if (refuse_directory) return nullptr;
    }
    return __real__ZnwmSt11align_val_tRKSt9nothrow_t(bytes, align, tag);
}
namespace {
void boot(bool oom, uint64_t budget) {
    Config cfg;
    cfg.shards = 16;
    cfg.databases = 1;
    cfg.key_lb = cfg.client_lb = 0;
    cfg.read_local = 1;
    cfg.maxmemory = budget;
    Server s;
    require(s.prepare_boot(cfg), "prepare owner graph");
    attempts = 0;
    refuse_directory = oom;
    const bool ok = s.init(cfg);
    refuse_directory = false;
    unsigned caches = 0;
    if (ok) {
        for (unsigned i = 0; i < cfg.shards; ++i) {
            auto& store = s.shard(i).store();
            caches += store.hash_view_cache_owner() != nullptr;
            require(store.hash_view_cache_stats() == store.hash_view_cache_owner(),
                    "reader and owner directories agree");
        }
    }
    std::fprintf(stderr, "boot room=%lu oom=%u attempts=%u caches=%u\n", budget, oom, attempts, caches);
    if (oom)
        check(ok && attempts && !caches, "view OOM retains read-local owner fallback");
    else if (budget)
        check(ok && !attempts && !caches, "no allocation without directory funding");
    else
        check(ok && attempts >= cfg.shards && caches == cfg.shards, "funded boot");
}
void growth(size_t spare, bool steady = false) {
    Fixture f;
    const std::string key = "limited";
    require(f.command({"HSET", key, "f", "value"}) == ":1\r\n", "seed hash");
    auto& s = f.shard.store();
    require(s.configure_maxmemory(true, s.accounted_bytes() + spare,
                                  MaxmemoryPolicy::NoEviction, 1), "limit");
    if (steady) {
        // Enabling the idle clock may itself add usage. Set the final limit
        // after its allocation so these are exact equality and one-byte cases.
        s.script_exchange_memory_limit(s.accounted_bytes() + spare);
        require(!s.hash_view_cache_owner()->bytes.load(), "no previous view");
    }
    for (int i = 0; i < 2; ++i)
        require(f.command({"HGET", key, "f"}) == "$5\r\nvalue\r\n", "owner reply");
    check(!f.view(key) && f.count(HashViewCounter::RefusedBudget) == 1,
          !steady ? "decrease below idle-clock footprint" :
          spare ? "one byte cannot pay for a view" : "no view growth at the cap");
}
void pin() {
    Fixture f;
    std::string key = "pinned";
    f.command({"HSET", key, "f", "value"});
    f.warm(key);
    const auto* view = f.view(key);
    const auto bytes = view->allocation;
    auto& s = f.shard.store();
    s.hash_view_clear_all();
    require(!f.view(key) && f.retired.size() == 1 && f.retired.front().payload == view &&
                f.retired.front().size == bytes && view->find(Slice("f")), "pinned past unlink");
    const auto before = s.accounted_bytes();
    f.reclaim();
    check(s.accounted_bytes() + bytes == before, "retired view charged to actual release");
}
}
int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    boot(false, 0);
    boot(false, 1);
    boot(true, 0);
    growth(0);
    growth(1);
    growth(0, true);
    growth(1, true);
    if (argc == 1) pin();
    else require(argc == 2 && !std::strcmp(argv[1], "admission"), "mode");
    return failures != 0;
}
