// Growing is best effort (src/store/stepped_table.h): without memory for a larger table every table of the
// store goes on in the slots that are free, all but the last one, where probes end, and grows when there is
// memory again. They used to refuse at the load at which they would like to grow, 70 percent.
//   stepped  the table of the collections by itself, against a set, with memory that comes and goes
//   set      a set with its second array, the order in which members are drawn
//   keys     the slot table of the keyspace and the index of the deadlines
// Large blocks are refused by the unit's own malloc and calloc (--wrap).
#include <cstdio>
#include <cstdlib>
#include <random>
#include <set>
#include <string>
#include "src/store/flatstore.h"

using namespace tomo;
static size_t refuse_from = SIZE_MAX;
extern "C" {
void* __real_malloc(size_t);
void* __real_calloc(size_t, size_t);
void* __wrap_malloc(size_t n) { return n >= refuse_from ? nullptr : __real_malloc(n); }
void* __wrap_calloc(size_t n, size_t m) { return n * m >= refuse_from ? nullptr : __real_calloc(n, m); }
}
static void require(bool yes, const char* what) {
    if (yes) return;
    std::printf("FAIL %s\n", what);
    std::exit(1);
}

// A slot is a number: 0 free, 1 a tombstone.
struct Numbers {
    using Slot = uint64_t;
    static bool free(Slot s) { return s == 0; }
    static bool live(Slot s) { return s > 1; }
    static uint64_t home(Slot s) { return mix64(s); }
    static void bury(Slot& s) { s = 1; }
    static void clear(Slot& s) { s = 0; }
    static void move(Slot& to, const Slot& from) { to = from; }
};
static void stepped() {
    uint64_t beyond = 0, refused = 0, grown = 0;
    for (unsigned seed = 1; seed <= 200; ++seed) {
        std::mt19937 random(seed);
        SteppedTable<Numbers> table;
        std::set<uint64_t> there;
        const auto none = [](uint64_t&, uint32_t) {};
        const auto find = [&](uint64_t x) { return table.seek(mix64(x), [&](uint64_t s) { return s == x; }); };
        for (unsigned i = 0; i < 4000; ++i) {
            // Memory is short now and then, for a while.
            if (random() % 200 == 0) refuse_from = refuse_from == SIZE_MAX ? 1 : SIZE_MAX;
            const uint64_t x = 2 + random() % 600;
            if (there.contains(x)) {
                require(find(x), "stepped: a member is found");
                if (random() % 3 == 0) {
                    table.remove(table.find(mix64(x), [&](uint64_t s) { return s == x; }), none);
                    there.erase(x);
                }
                continue;
            }
            require(!find(x), "stepped: another is not");
            SteppedTable<Numbers>::Growth growth;
            const uint32_t before = table.places();
            const bool ready = table.prepare(1, growth);
            if (!ready) {
                require(refuse_from != SIZE_MAX, "stepped: refused only for memory");
                require(!before || table.size() + 2 > before / 2, "stepped: and only when it is full");
                ++refused;
                continue;
            }
            beyond += !growth && table.size() >= table.room();
            grown += bool(growth);
            table.install(growth, none);
            table[table.take(mix64(x), none)] = x;
            there.insert(x);
        }
        refuse_from = SIZE_MAX;
        std::set<uint64_t> seen;
        table.for_each([&](uint64_t s, uint32_t) { seen.insert(s); });
        require(seen == there && table.size() == there.size(), "stepped: exactly the members");
    }
    std::printf("stepped: %llu members beyond the load at which it wants to grow, %llu refused when full, %llu growths\n",
                (unsigned long long)beyond, (unsigned long long)refused, (unsigned long long)grown);
    require(beyond > 1000 && refused > 100 && grown > 1000, "stepped: it took place");
}

static void set() {
    SetMemberTable table;
    const auto name = [](unsigned i) { return "member-of-more-than-fifteen-bytes-" + std::to_string(i); };
    const auto put = [&](unsigned i) {
        const std::string s = name(i);
        return table.insert(Slice(s), FlatStore::hash_key(Slice(s)));
    };
    unsigned n = 0;
    for (; table.slot_count() < 4096; ++n) require(put(n) == SetMemberTable::InsertResult::Inserted, "set: grows");
    while (table.changing()) ++n, require(put(n - 1) == SetMemberTable::InsertResult::Inserted, "set: grows");
    refuse_from = 64 * 1024;  // no larger table; the next segment of its second array is smaller
    const unsigned want = table.slot_count() * 7 / 10;
    while (put(n) == SetMemberTable::InsertResult::Inserted) ++n;
    std::printf("set: %u members in %u slots without memory for more (it wants to grow at %u)\n", table.size(),
                table.slot_count(), want);
    require(table.size() + 1 == table.slot_count(), "set: every slot but one is used");
    for (unsigned i = 0; i < table.size(); ++i)
        require(table.live_at(table.slot_for_dense(i)), "set: every place of the second array leads to a member");
    refuse_from = SIZE_MAX;
    for (unsigned end = n + 5000; n < end; ++n)
        require(put(n) == SetMemberTable::InsertResult::Inserted, "set: and it grows again");
    std::set<std::string> seen;
    for (unsigned i = 0; i < table.size(); ++i) {
        const Slice value = table.value_at(table.slot_for_dense(i));
        seen.insert(std::string(value.p, value.n));
    }
    require(seen.size() == n && seen.contains(name(0)) && seen.contains(name(n - 1)), "set: nobody is lost");
}

static void keys() {
    for (const bool deadlines : {false, true}) {
        FlatStore s(1024);
        s.set_cached_now_ms(100);
        const auto put = [&](unsigned i) {
            const std::string key = "key" + std::to_string(i);
            KvObj* o = kvobj_new_string(Slice(key), Slice("v"), deadlines ? 1000000 : -1);
            const auto result = s.insert(FlatStore::hash_key(Slice(key)), o);
            if (result != FlatStore::InsertResult::Inserted) kvobj_free(o);
            return result == FlatStore::InsertResult::Inserted;
        };
        unsigned n = 0;
        while (n < 1024 * 7 / 10 - 2) require(put(n++), "keys: below the load");
        require(s.capacity() == 1024 && !s.rehashing(), "fixture: the table has not begun to grow");
        flatstore_debug_fail_table_allocations(UINT32_MAX / 2);
        while (put(n)) ++n;
        flatstore_debug_fail_table_allocations(0);
        std::printf("keys%s: %u in %u slots without memory for more\n", deadlines ? " with deadlines" : "", s.size(),
                    s.capacity());
        require(n + 1 == 1024 && s.size() == n, "keys: every slot but one is used");
        for (unsigned end = n + 5000; n < end; ++n) require(put(n), "keys: and it grows again");
        for (unsigned i = 0; i < n; ++i) {
            const std::string key = "key" + std::to_string(i);
            require(s.find(FlatStore::hash_key(Slice(key)), Slice(key)), "keys: none is lost");
        }
        s.clear();
    }
}

int main() {
    stepped();
    set();
    keys();
    std::puts("table_growth_unit: PASS");
}
