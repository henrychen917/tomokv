// The storage fixture supplies held group ownership and known physical homes.
#define main store_cases_main
#include "store_regression.cc"
#undef main

static uint64_t pick(uint64_t& seed, uint64_t bound) {
    const auto max = UINT64_MAX - UINT64_MAX % bound;
    for (;;) {
        seed ^= seed >> 12;
        seed ^= seed << 25;
        seed ^= seed >> 27;
        const auto word = seed*2685821657736338717ULL;
        if (word <= max) return (word-1)%bound;
    }
}
// Assign one key to each of the first N homes. With no collisions the
// direct draw is an index into names. A census traverses homes in reversed
// bit order. This oracle neither scans the store nor calls its sampler.
// Random slots are tried as often as the table has slots. With n keys in it the walk follows about
// e^-n of the time.
static void crossover(bool armed,uint32_t n) {
    FlatStore store;
    arm(store,armed);
    store.set_cached_now_ms(1);
    const uint32_t cap = FlatStoreRegressionTest::cap(store);
    require(n<cap,"capacity geometry");
    const auto names = keys_at_slots(cap,0,n,"crossover-");
    for (auto& key : names) put(store,key,"visible",2);
    require(store.capacity()==cap && store.size()==n,"no rehash");
    std::vector<unsigned> order;
    for (unsigned i=0; i<cap; ++i) {
        unsigned home=0;
        for (unsigned bit=1; bit<cap; bit<<=1) home=home*2+!!(i&bit);
        if (home<n) order.push_back(home);
    }
    require(order.size()==n,"all visible homes");
    FlatStoreRegressionTest::first_random_slot(store);
    uint64_t seed=1;
    const auto tries = cap;
    unsigned direct=0, fallback=0;
    std::vector<bool> seen(n);
    for (unsigned trial=0; trial<100*n; ++trial) {
        unsigned expected=cap;
        for (unsigned i=0; i<tries; ++i) {
            expected=pick(seed,cap);
            if (expected<n) break;
        }
        const bool hit = expected<n;
        if (hit) ++direct;
        else {
            ++fallback;
            for (unsigned i=0; i<n; ++i)
                if (pick(seed,i+1)==0) expected=order[i];
        }
        store.set_cached_now_ms(1);
        FlatStore::RandomKeyCursor sample;
        const bool done=store.random_live(sample,0);
        require(done==hit,"direct vs census at occupancy crossover");
        if (!done) {
            unsigned steps=1;
            store.set_cached_now_ms(3);
            while (!store.random_live(sample,0)) require(++steps<=cap,"census progress");
        }
        require(sample.seen==(hit?1:n) && sample.key==names.at(expected),
                "exact direct or delayed census decision");
        seen[expected]=true;
    }
    require(direct && fallback && std::all_of(seen.begin(),seen.end(),[](bool v){ return v; }),
            "both branches and every visible key");
    std::printf("ok crossover armed=%u live=%u probes=%u direct=%u fallback=%u\n",
                armed,n,tries,direct,fallback);
}
int main() {
    for (bool armed : {false,true})
        for (uint32_t n : {1,2,3}) crossover(armed,n);
    for (bool armed : {false,true}) {
        Group group({"deleted"});
        FlatStore s;
        arm(s,armed);
        s.set_cached_now_ms(1);
        put(s,"deleted");
        const auto live = keys_at_slots(s.capacity(),1,1,"live").front();
        put(s,live,"v",2);
        group.prepare(s);
        group.install(s,0,nullptr);
        group.publish(s);
        require(s.size()==1 && s.atomic_pending_entries()==1,"one physical and one side-only key");
        FlatStoreRegressionTest::first_random_slot(s);
        uint64_t seed=1;
        unsigned side=0, physical=0;
        // The walk names each key where it has its place, in the table or beside it. The second name
        // replaces the first one when the draw says so.
        const auto place = [](const std::string& name) {
            return scan_cursor_reverse_bits(mix64(FlatStore::hash_key(Slice(name.data(),uint32_t(name.size())))));
        };
        const bool side_last = place("deleted")>place(live);
        // EXEC weights its draw by the whole visible population, side-only keys included.
        for (unsigned i=0; i<std::numeric_limits<uint64_t>::digits; ++i) {
            s.atomic_set_read_context(0,0);
            s.set_cached_now_ms(1);
            FlatStore::RandomKeyCursor sample;
            unsigned steps=1;
            require(!s.random_live(sample,0,true),"delayed after first home");
            require(sample.seen==0 && sample.cursor,"first home does not contain the live key");
            group.epoch.store(1);
            s.atomic_set_read_context(1,0);
            s.set_cached_now_ms(3);
            while (!s.random_live(sample,0,true))
                require(++steps<=s.capacity(),"bounded census");
            require(sample.seen==2,"original time and cut include exactly two names");
            (void)pick(seed,1);
            const bool choose_side = !pick(seed,2) == side_last;
            require(sample.key==(choose_side ? "deleted" : live),"exact reservoir oracle");
            choose_side ? ++side : ++physical;
        }
        require(side && physical,"both selections witnessed");
        // A standalone request takes the key it finds in a slot, visible at its cut.
        for (unsigned i=0; i<16; ++i) {
            s.atomic_set_read_context(0,0);
            s.set_cached_now_ms(1);
            FlatStore::RandomKeyCursor sample;
            unsigned draws=0;
            while (draws<s.capacity() && pick(seed,s.capacity())!=1) ++draws;
            const bool hit=draws<s.capacity();
            require(s.random_live(sample,0)==hit,"a slot probe answers at once");
            if (hit) { require(sample.seen==1 && sample.key==live,"the physical key"); continue; }
            unsigned steps=1;
            while (!s.random_live(sample,0)) require(++steps<=s.capacity(),"bounded census");
            (void)pick(seed,1);
            require(sample.seen==2 && sample.key==(!pick(seed,2) == side_last ? "deleted" : live),"then the walk");
        }
        s.atomic_clear_read_epoch();
        group.finish(s);
        std::printf("ok delayed census armed=%u physical=%u side=%u\n",armed,physical,side);
    }
}
