// The former precision index allocated with nothrow new on enable. Keep
// the allocator fault armed while changing policy across a real retirement.
#define main store_regression_original_main
#include "store_regression.cc"
#undef main

namespace {
bool fail_allocations = false;
unsigned attempts = 0;
}
// The delete hooks below see ordinary allocations too, including STL nodes.
// Pair both scalar allocation forms with the same allocator.
void* operator new(size_t bytes) {
    if (auto* p = std::malloc(bytes ? bytes : 1)) return p;
    throw std::bad_alloc();
}
void* operator new(size_t bytes, const std::nothrow_t&) noexcept {
    if (fail_allocations) {
        ++attempts;
        return nullptr;
    }
    try {
        return ::operator new(bytes);
    } catch (...) {
        return nullptr;
    }
}

int main() {
    fail_allocations = true;
    require(!::operator new(1, std::nothrow) && attempts == 1, "allocation fault is active");
    fail_allocations = false;
    for (bool readers : {false, true}) {
        StoreGrace grace;
        FlatStore store;
        if (readers) grace.enable(store);
        const Slice key("clock-key");
        auto* old = put(store, "clock-key");
        const auto baseline = store.object_bytes();
        const auto configure = [&](bool enabled, MaxmemoryPolicy policy) {
            const auto before = store.accounted_bytes();
            const auto retired = grace.retired.size();
            attempts = 0;
            fail_allocations = true;
            const bool ok = store.configure_maxmemory(enabled, enabled ? 1 << 20 : 0, policy, 1);
            fail_allocations = false;
            require(ok && !attempts, "clock transition needs no nothrow allocation");
            require(store.accounted_bytes() == before && grace.retired.size() == retired,
                    "clock transition neither charges nor retires storage");
        };
        store.set_cached_now_ms(8191000);
        configure(true, MaxmemoryPolicy::NoEviction);
        store.set_cached_now_ms(8191000 + 256000);
        require(store.object_idle_seconds(old) == 256,
                "a key from before has not been used since then");
        auto* current = put(store, "clock-key", "again");
        require(store.object_idle_seconds(current) == 0 && store.object_bytes() == baseline,
                "replacement starts fresh without indexing its address");
        configure(true, MaxmemoryPolicy::AllKeysLfu);
        require(store.object_frequency(current) == 5, "LFU starts at five");
        store.set_cached_now_ms(8500000);
        configure(true, MaxmemoryPolicy::AllKeysLru);
        while (store.score_walk_due()) store.active_expire(1);  // counts become dates
        store.set_cached_now_ms(8500000 + 512000);
        configure(true, MaxmemoryPolicy::VolatileTtl);
        require(store.object_idle_seconds(current) == 512, "clock policies preserve age");
        configure(false, MaxmemoryPolicy::NoEviction);
        require(!store.object_idle_seconds(current), "disabled clock");
        configure(true, MaxmemoryPolicy::AllKeysRandom);
        require(!store.object_idle_seconds(current), "enable starts a new generation");
        require(grace.retired.size() == unsigned(readers), "only one displaced value");
        if (readers)
            require(grace.retired.front().payload == old && old->str_value() == Slice("value"),
                    "held predecessor survived every transition");
        grace.drain();
        require(store.object_bytes() == baseline &&
                    store.find_no_touch(hash("clock-key"), key) == current,
                "grace leaves the current object and exact charge");
    }
    std::puts("PASS allocation-free idle transitions, wrap and grace");
}
