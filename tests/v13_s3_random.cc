// Exercise the actual fallback on a sparse table. The first measured slice is
// one cursor step. Changing the owner clock must not start a fresh traversal.
#include "src/core/ex_loop.h"
#include <cassert>
#include <cstdio>
using namespace tomo;
int main() {
    for (unsigned count : {0, 1, 3}) {
        FlatStore store;
        store.set_cached_now_ms(1);
        for (unsigned i = 0; i <= count; ++i) {
            auto name = std::to_string(i);
            const Slice key(name);
            auto* value = kvobj_new_string(key, Slice("x"), i == count ? 2 : -1);
            assert(value && store.insert(FlatStore::hash_key(key),value) == FlatStore::InsertResult::Inserted);
        }
        store.set_cached_now_ms(3);
        FlatStore::RandomKeyCursor c;
        // The walk of this database: the table, or its index when the database is sparse.
        auto next = store.scan_database(0,0,1,[](KvObj*){},false);
        assert(next);
        unsigned turns=1;
        bool done = store.random_live(c,0,true);
        const bool single = count || (!done && c.cursor == next);
        while (!done && turns <= store.capacity()) {
            store.set_cached_now_ms(3+turns);
            done = store.random_live(c,0,true);
            ++turns;
        }
        std::printf("%s sparse census live=%u seen=%lu turns=%u\n",single?"ok":"FAIL",count,c.seen,turns);
        assert(done && c.seen==count && (!count || std::stoul(c.key)<count));
        if (!single) return 1;
    }
}
