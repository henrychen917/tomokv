// Independent checks of the sparse path and the registry's migration rule.
// Only this fixture can replace a table pointer with a protected mapping.
#include "src/store/flatstore.h"
#include "v13_calendar_bytes.h"
#include <cassert>
#include <cstdio>
#include <sys/mman.h>

namespace tomo {
struct FlatStoreRegressionTest {
    static void sparse() {
        FlatStore s(64);
        s.set_cached_now_ms(100);
        const Slice key("k");
        const auto h = FlatStore::hash_key(key);
        auto* o = kvobj_new_string(key, Slice("v"), 101);
        assert(o && s.insert(h, o) == FlatStore::InsertResult::Inserted);
        assert(s.set_expire(h, key, 120) == FlatStore::TtlResult::Updated);
        assert(!s.rehashing() && s.next_expiry_ms() == 102);
        const size_t bytes = s.capacity() * sizeof(uint64_t);
        auto* guard = mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(guard != MAP_FAILED);
        auto* saved = std::exchange(s.tab_[0], static_cast<uint64_t*>(guard));
        s.set_cached_now_ms(101);
        assert(!s.active_expire(1));
        s.set_cached_now_ms(102);
        assert(s.active_expire(1) == 1 && s.next_expiry_ms() == 121);
        s.set_cached_now_ms(120);
        assert(!s.active_expire(1));
        s.tab_[0] = saved;
        assert(!munmap(guard, bytes));
        s.set_cached_now_ms(121);
        assert(s.active_expire(1) == 1 && !s.size());
        std::puts("PASS inaccessible primary table at idle, equality and early refresh");
        for (unsigned i = 0; i < 1000000; ++i) {
            auto* value = kvobj_new_string(key, Slice("v"));
            assert(value && s.insert(h, value) == FlatStore::InsertResult::Inserted);
            assert(!s.expire_count());
            assert(s.set_expire(h, key, 200 + i) == FlatStore::TtlResult::Updated);
            assert(s.expire_count() == 1);
        }
        s.set_cached_now_ms(1000200);
        while (s.next_expiry_ms() <= 1000200) assert(s.active_expire(1));
        assert(!s.size() && !s.calendar_bytes());
        std::puts("PASS 1M SET then EXPIRE pairs, one live link and zero debt");
    }
};
}  // namespace tomo

int main() {
    using namespace tomo;
    FlatStoreRegressionTest::sparse();
    // D9's two trigger states. Determine the table allocation independently
    // of the wheel and of the copied variable-length keys.
    constexpr auto limit = [](size_t cap) { return (cap * 70 - 1) / 100; };
    constexpr size_t floor = 16;
    for (size_t cap = floor; cap <= 65536; cap *= 2) {
        for (bool dense : {false, true}) {
            ExpireIndex index;
            uint64_t next = 0;
            auto insert = [&] { assert(index.insert(++next, Slice("calendar"), 1000, 0)); };
            insert();
            const CalendarBytes capacity(index, floor);
            while (index.size() < limit(cap)) insert();
            assert(!index.migrating() && capacity() == cap);
            const size_t keep = dense ? limit(cap) : cap / 2 - 1;
            for (auto h = next; index.size() > keep; --h) assert(index.erase(h, Slice("calendar")));
            const size_t target = dense ? 2 * cap : cap;
            size_t remaining = cap;
            while (remaining) {
                const size_t free = limit(target) - index.size();
                assert(free);
                remaining -= 1 + (remaining - 1) / free;
                insert();
                assert(index.migrating() == bool(remaining));
                assert(capacity() == target + (remaining ? cap : 0));
            }
            assert(index.size() * 100 < target * 70);
        }
    }
    std::puts("PASS D9 migration frontier, dense and tombstone triggers from 16 to 65536");
}
