// When keys were last used (docs/design/memory-and-eviction.md), on the real FlatStore without a server: work of every kind
// that touches a key, moves it, or takes it back, in random order, beside a plain record of when each key
// was used. tests/use_steps_model.cc has the rules by themselves and every order of events. Here it is
// that the store follows them at every place where a key comes, goes, moves or is dated.
#define main store_regression_original_main
#include "store_regression.cc"
#undef main
#include <random>

namespace {
using T = FlatStoreRegressionTest;
using Policy = MaxmemoryPolicy;

struct World {
    struct Use {
        uint64_t order;     // the later the higher
        int64_t at;         // when, on the clock
        bool known = true;  // no: told by RESTORE, or by a report, and without a place in the order
        bool told = false;  // by RESTORE: the nearest step has to do when names are short
    };
    FlatStore s;
    std::map<std::string, Use> keys;
    std::unique_ptr<Group> group;
    std::vector<std::string> grouped;
    std::mt19937 random;
    int64_t now = 1000;
    uint64_t clock = 0;
    uint32_t walks = 0, groups = 0, refused = 0, captures = 0, deepest = 0;
    bool walking = false, names_ran_out = false;
    std::string last;  // steps, for the report
    const bool armed;

    World(unsigned seed, bool armed) : random(seed), armed(armed) { arm(s, armed); s.set_cached_now_ms(now); }
    unsigned draw(unsigned n) { return random() % n; }
    void used(const std::string& key) { keys[key] = {++clock, now}; }
    bool busy(const std::string& key) const { return std::count(grouped.begin(), grouped.end(), key); }
    KvObj* object(const std::string& key) { return s.find_no_touch(hash(key), slice(key)); }

    void write(const std::string& key, bool no_touch) {
        KvObj* o = string_object(key, std::string(1 + draw(300), 'v'), draw(8) ? -1 : now + 1 + draw(20000));
        const bool was = object(key);
        s.set_no_touch(no_touch);
        const bool in = s.insert(hash(key), o) == FlatStore::InsertResult::Inserted;
        s.set_no_touch(false);
        if (!in) return kvobj_free(o);
        if (!no_touch || !was) used(key);
    }
    void step(const std::vector<std::string>& names) {
        const std::string& key = names[draw(names.size())];
        const uint64_t h = hash(key);
        const unsigned what = draw(100);
        last = (last + " " + std::to_string(what) + ":" + key).substr(last.size() > 1500 ? last.size() - 1500 : 0);
        switch (what) {
            default: if (!busy(key)) write(key, false); break;                                   // a write
            case 0 ... 4: if (!busy(key)) write(key, true); break;
            case 5 ... 34: if (s.find(h, slice(key))) used(key); break;                          // a read
            case 35 ... 37: {
                s.set_no_touch(true);
                (void)s.find(h, slice(key));
                s.set_no_touch(false);
                break;
            }
            case 38 ... 42: if (!busy(key)) s.erase(h, slice(key)); break;
            case 43 ... 47:                                                                      // EXPIRE, PERSIST
                if (busy(key) || !object(key)) break;
                if (what < 46) s.set_expire(h, slice(key), now + 1 + draw(20000));
                else s.persist(h, slice(key));
                used(key);
                break;
            case 48 ... 52: s.set_cached_now_ms(now += 1 + draw(what == 48 ? 40000 : 600)); break;
            case 53 ... 57: {                                                                    // others read
                if (!armed || busy(key)) break;
                KvObj* o = object(key);
                if (!o || s.silent_use(o->eviction_meta(), now)) {
                    if (o) keys[key].at = now, keys[key].told = false;
                    break;
                }
                const int64_t instant = now - draw(3) * draw(800);
                const uint8_t was = o->eviction_meta();
                T::report(s, o, instant);
                Use& use = keys[key];
                // Of two uses within a millisecond nobody can tell which was first.
                if (instant >= use.at) use = {++clock, instant, instant == now && o->eviction_meta() != was};
                break;
            }
            case 58 ... 60: if (KvObj* o = busy(key) ? nullptr : object(key)) {                  // RESTORE
                const int64_t idle = draw(4) ? draw(100000) : 0;
                s.set_restored_score(o, idle, -1);
                keys[key] = {0, now - idle * 1000, false, true};
                break;
            }
            break;
            case 61 ... 72: s.active_expire(1 + draw(16)); break;                                // maintenance
            case 73: for (int i = 0; i < 200; ++i) s.active_expire(8); break;
            case 74 ... 75: atomic(names); break;
            case 76:                                                                             // a capture
                if (s.snapshot_active()) s.snapshot_cancel();
                else if (!group && s.snapshot_prepare(1, now) == FlatStore::SnapshotWriteResult::Ready)
                    captures += s.snapshot_mark(0, now);
                break;
            case 77: if (!draw(20) && !group) {                                                  // FLUSHALL
                if (s.snapshot_active()) s.clear_during_snapshot(); else s.clear();
                keys.clear();
            }
            break;
            case 78: s.follow_population(); break;
            case 79 ... 84: if (KvObj* o = !busy(key) && !s.snapshot_active() ? object(key) : nullptr) T::evict(s, o); break;
        }
    }
    // Several keys at once, as MSET and EXEC write them: the old values wait beside the table, and come
    // back if the whole is refused.
    void atomic(const std::vector<std::string>& names) {
        if (group) {
            const bool refuse = draw(2);
            refused += refuse;
            group->finish(s, refuse);
            for (const auto& key : grouped)
                if (object(key) && refuse) used(key);
            group.reset();
            grouped.clear();
            return;
        }
        if (s.snapshot_active()) return;
        for (unsigned i = 0; i < 1 + draw(3); ++i)
            if (const auto& key = names[draw(names.size())]; !busy(key)) grouped.push_back(key);
        std::vector<KvObj*> values;
        bool room = s.atomic_prepare_capacity(uint32_t(grouped.size()));
        for (const auto& key : grouped) {
            KvObj* o = room && draw(6) ? string_object(key, std::string(1 + draw(300), 'g')) : nullptr;
            if (o && !(room = s.atomic_admit(slice(key), o))) kvobj_free(std::exchange(o, nullptr));
            values.push_back(o);
        }
        if (!room) {
            for (KvObj* o : values)
                if (o) s.atomic_unadmit(o), kvobj_free(o);
            return grouped.clear();
        }
        group = std::make_unique<Group>(grouped);
        group->prepare(s);
        for (uint32_t i = 0; i < grouped.size(); ++i) {
            group->install(s, i, values[i]);
            if (values[i]) used(grouped[i]);
        }
        group->publish(s);
        ++groups;
    }

    void check() {
        const auto& uses = T::uses(s);
        for (auto it = keys.begin(); it != keys.end();)
            it = s.find_resident(hash(it->first), slice(it->first)) ? std::next(it) : keys.erase(it);
        uint32_t carry[UseSteps::kNames] = {};
        struct Place { uint64_t used, step; std::string key; };
        std::vector<Place> line;
        s.for_each([&](const KvObj* o) {
            const uint8_t carried = o->eviction_meta();
            require(uses.used() >> carried & 1, "no key carries a free name");
            ++carry[carried];
            const std::string key(o->key().p, o->key().n);
            const Use& use = keys.at(key);
            if (use.known) line.push_back({use.order, uses.order(carried), key});
            if (!use.told && int64_t(s.object_idle_seconds(o)) * 1000 > now - use.at) {
                std::printf("%s idle %u s, used %lld ms ago: %s\n", key.c_str(), s.object_idle_seconds(o),
                            (long long)(now - use.at), last.c_str());
                require(false, "OBJECT IDLETIME says no more than the true idle time");
            }
        });
        for (unsigned n = 0; n < UseSteps::kNames; ++n) require(carry[n] <= uses.held(uint8_t(n)), "every key is counted");
        std::sort(line.begin(), line.end(), [](const Place& a, const Place& b) { return a.used < b.used; });
        for (size_t i = 1; i < line.size(); ++i)
            if (line[i - 1].step > line[i].step) {
                std::printf("%s before %s: %s\n", line[i - 1].key.c_str(), line[i].key.c_str(), last.c_str());
                require(false, "a key counts as older only if it was used earlier");
            }
        const int left = int(UseSteps::kNames) - std::popcount(uses.used());
        require(left || uses.walking() || uses.walk_wanted(), "without a free name a walk is due");
        names_ran_out |= !left;
        walks += std::exchange(walking, uses.walking()) && !uses.walking();
        deepest = std::max(deepest, uses.steps());
    }
};

void random_work(bool armed) {
    uint32_t walks = 0, groups = 0, refused = 0, captures = 0, deepest = 0, ran_out = 0, moved = 0;
    for (unsigned seed = 1; seed <= 60; ++seed) {
        World w(seed, armed);
        const Policy policy = seed % 3 ? Policy::AllKeysLru : seed % 2 ? Policy::VolatileLru : Policy::NoEviction;
        std::vector<std::string> names;
        for (unsigned i = 0; i < (seed % 5 ? 60u << seed % 5 : 6u); ++i) names.push_back("key" + std::to_string(i));
        const uint64_t limit = seed % 4 ? UINT64_MAX : 40000;
        require(w.s.configure_maxmemory(true, limit, policy, 1 + seed % 10), "limit");
        for (unsigned i = 0; i < 6000; ++i) {
            const uint32_t slots = w.s.capacity();
            w.step(names);
            moved += w.s.capacity() != slots;
            if (i % 8 == 0) w.check();
            if (i % 1500 == 1499 && !w.group && seed % 2) {  // the limit goes and comes, and so does LFU
                const bool lfu = seed % 4 == 1;
                require(w.s.configure_maxmemory(lfu, limit, lfu ? Policy::AllKeysLfu : policy, 5), "change");
                for (unsigned j = w.draw(300); j; --j) w.step(names);
                if (w.group) w.atomic(names);
                require(w.s.configure_maxmemory(true, limit, policy, 5), "and back");
                for (auto& [key, use] : w.keys) use = {0, w.now, false};
            }
        }
        if (w.group) w.atomic(names);
        if (w.s.snapshot_active()) w.s.snapshot_cancel();
        w.check();
        walks += w.walks, groups += w.groups, refused += w.refused, captures += w.captures;
        deepest = std::max(deepest, w.deepest), ran_out += w.names_ran_out;
    }
    std::printf("%s: %u walks, %u groups of which %u refused, %u captures, %u changes of the table's size, up to %u "
                "steps, no free name in %u of 60 runs\n", armed ? "with other readers" : "owner alone       ",
                walks, groups, refused, captures, moved, deepest, ran_out);
    require(walks > 100 && groups > 100 && refused > 50 && captures > 50 && moved > 100 && deepest > 8, "it all took place");
}

// THE RULE: while keys are evicted the steps spread over those that are there however fast they come,
// and the oldest go first.
void steps_follow_the_turnover() {
    for (const int64_t ms_per_key : {0, 1, 40}) {
        FlatStore s;
        s.set_cached_now_ms(1000);
        s.configure_maxmemory(true, UINT64_MAX, Policy::AllKeysLru, 5);
        int64_t now = 1000;
        uint32_t slices = 0;
        for (uint32_t i = 0; i < 40000; ++i) {
            put(s, "k" + std::to_string(i));
            if (i >= 10000)
                T::evict(s, s.find_resident(hash("k" + std::to_string(i - 10000)), slice("k" + std::to_string(i - 10000))));
            s.set_cached_now_ms(now += ms_per_key);
            while (s.score_walk_due()) { s.active_expire(1); require(++slices < 400000, "walks end"); }
        }
        const auto& uses = T::uses(s);
        uint32_t most = 0;
        for (unsigned i = 0; i < uses.steps(); ++i) most = std::max(most, uses.held(uses.step(i)));
        require(uses.steps() >= 6 && most <= 2 * uses.part(), "no step has more than two shares of the keys");
        uint32_t wrong = 0;
        for (uint32_t i = 30001; i < 40000; ++i)
            wrong += uses.order(s.find_no_touch(hash("k" + std::to_string(i)), slice("k" + std::to_string(i)))->eviction_meta()) <
                     uses.order(s.find_no_touch(hash("k" + std::to_string(i - 1)), slice("k" + std::to_string(i - 1)))->eviction_meta());
        require(!wrong, "in the order of their coming");
        std::printf("%lld ms per new key: %u steps for 10,000 keys, the largest has %u\n", (long long)ms_per_key,
                    uses.steps(), most);
    }
}

// And while nobody is evicted a key is dated once in a second, however often it is read.
void reads_alone_cost_nothing() {
    FlatStore s;
    s.set_cached_now_ms(1000);
    s.configure_maxmemory(true, UINT64_MAX, Policy::AllKeysLru, 5);
    std::vector<KvObj*> objects;
    for (uint32_t i = 0; i < 1000; ++i) objects.push_back(put(s, "k" + std::to_string(i)));
    uint32_t dated = 0;
    for (int64_t now = 1000; now < 11000; now += 10) {
        s.set_cached_now_ms(now);
        for (uint32_t i = 0; i < 1000; ++i) {
            const uint8_t was = objects[i]->eviction_meta();
            s.find(hash("k" + std::to_string(i)), slice("k" + std::to_string(i)));
            dated += objects[i]->eviction_meta() != was;
        }
    }
    std::printf("1,000 keys, each read 1,000 times in 10 seconds: dated %u times\n", dated);
    require(dated <= 10 * 1000, "once in a second each");
}

// With read-local other workers read, and tell the owner only of what he wants to hear. What was read before
// the first eviction has to count, too, and must not cost the more the more often it is read.
void reads_by_others_count() {
    FlatStore s;
    arm(s, true);
    int64_t now = 1000;
    s.set_cached_now_ms(now);
    s.configure_maxmemory(true, UINT64_MAX, Policy::AllKeysLru, 5);
    std::vector<KvObj*> objects;
    for (uint32_t i = 0; i < 6000; ++i) objects.push_back(put(s, "k" + std::to_string(i)));
    uint32_t reports = 0;
    const auto read = [&](uint32_t i) {
        if (s.silent_use(objects[i]->eviction_meta(), now)) return;
        T::report(s, objects[i], now);
        ++reports;
    };
    s.set_cached_now_ms(now += 2000);
    for (unsigned round = 0; round < 3; ++round)
        for (uint32_t i = 0; i < objects.size(); i += 3) read(i);
    const auto order = [&](uint32_t i) { return T::uses(s).order(objects[i]->eviction_meta()); };
    uint32_t behind = 0;
    for (uint32_t i = 1; i < objects.size(); ++i) behind += i % 3 && order(i) >= order(0);
    require(!behind && reports == 2000, "what was read again is younger, for one report each");
    // Then every key is read ten thousand times in 100 seconds.
    reports = 0;
    for (; now < 103000; now += 10) {
        s.set_cached_now_ms(now);
        for (uint32_t i = 0; i < objects.size(); ++i) read(i);
    }
    std::printf("others: 6,000 keys, each read 10,000 times in 100 seconds: %u reports\n", reports);
    require(reports < 100 * 1000 * UseSteps::kReportsPerMs * 3 / 2, "no more than the time pays for");
}

// After DEBUG RELOAD and LOADAOF every key counts as used now (audit STORE.17), and so it does after FLUSHALL.
void loaded_keys_are_new() {
    FlatStore s;
    s.configure_maxmemory(true, UINT64_MAX, Policy::AllKeysLru, 5);
    for (int64_t now = 7424000; now < 7500000; now += 5000) {
        s.set_cached_now_ms(now);
        put(s, "k" + std::to_string(now));
    }
    s.clear();
    put(s, "loaded");
    require(!s.object_idle_seconds(s.find_no_touch(hash("loaded"), slice(std::string("loaded")))), "idle for 0 seconds");
}

}  // namespace

int main() {
    random_work(false);
    random_work(true);
    steps_follow_the_turnover();
    reads_alone_cost_nothing();
    reads_by_others_count();
    loaded_keys_are_new();
    std::puts("use_steps_unit: PASS");
}
