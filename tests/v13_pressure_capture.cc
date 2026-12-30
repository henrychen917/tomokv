// Commit after INFO's first atomic observation. A grant must appear once,
// either as reserved or as allocated, even if publication overlaps capture.
#include "src/cmd/info_stats.cc"

namespace {
using namespace tomo;
const volatile void* volatile watch;
HashViewCache::Grant* pending;
FlatStore* store;
HashReadView* view;
unsigned hits;

template<class Cache>
const volatile void* first_word(Cache& cache) {
    if constexpr (requires { cache.charges; }) return &cache.charges;
    else return &cache.physical;
}
}

extern "C" uint64_t __real___tsan_atomic64_load(const volatile void*, int);
extern "C" uint64_t __wrap___tsan_atomic64_load(const volatile void* address, int order) {
    const auto value = __real___tsan_atomic64_load(address, order);
    if (address == watch) {
        watch = nullptr;
        ++hits;
        store->hash_view_publish(*pending, view);
    }
    return value;
}

int main() {
    Config cfg;
    cfg.databases = 1;
    cfg.shards = 16;
    cfg.key_lb = cfg.client_lb = 0;
    cfg.read_local = 1;
    Server server;
    if (!server.prepare_boot(cfg) || !server.init(cfg)) return 2;
    store = &server.shard(0).store();
    auto* cache = store->hash_view_cache_owner();
    if (!cache) return 2;
    const auto empty = server.pressure_totals();
    // Only an allocation through the atomic pool creates demand for a spare.
    auto* spare = store->make_set_string(Slice("spare"), Slice("1"), -1, false, true);
    if (!spare) return 2;
    const auto allocation = kvobj_capacity(spare);
    store->atomic_discard_value(spare);
    server.shard(0).publish_size();
    const auto base = server.pressure_totals();
    if (base.objects != empty.objects || base.cached != empty.cached + allocation ||
        base.headroom + allocation != empty.headroom) return 2;
    HashViewCache::Grant grant{*cache, 0, 0};
    const uint32_t bytes = good_size(sizeof(HashReadView));
    if (!store->hash_view_reserve(grant, bytes)) return 2;
    auto* memory = alloc_raw(bytes);
    if (!memory) return 2;
    view = new (memory) HashReadView{};
    view->allocation = bytes;
    pending = &grant;
    watch = first_word(*cache);
    const auto during = server.pressure_totals();
    watch = nullptr;
    server.shard(0).publish_size();
    const auto after = server.pressure_totals();
    if (hits != 1 || after.physical != base.physical + bytes ||
        after.live != bytes || after.reserved || after.objects != base.objects ||
        after.cached != base.cached || after.headroom != during.headroom) return 2;
    const bool ok = during.physical + during.reserved == base.physical + bytes &&
        during.headroom + bytes == base.headroom && during.live <= during.physical - base.physical;
    std::fprintf(stderr, "%s INFO across grant commit, reserved=%lu physical delta=%lu live=%lu expected=%u\n",
                 ok ? "PASS" : "FAIL", during.reserved, during.physical - base.physical,
                 during.live, bytes);
    return !ok;
}
