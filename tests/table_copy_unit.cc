// A table that grows while a capture holds its second table is copied into a larger one a few slots at a
// time (audit STORE.26, docs/design/tables-and-collections.md). On the real FlatStore, without a server:
//   histories  every order of up to so many changes of three keys around every place of the copy's
//              cursor, and then again with each rule of the copy taken out: the unit has to notice
//   work       random changes of many keys, captures that begin and end, FLUSH, with and without
//              local readers and a memory limit, beside a plain record of what is there
//   bounded    how many slots one new key looks at, at most, while a table grows to many times its size
//   memory     no memory for the larger table: keys go on into what is free (stepped_table.h)
#define main store_regression_original_main
#include "store_regression.cc"
#undef main
#include <random>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using T = FlatStoreRegressionTest;
using Capture = FlatStore::SnapshotWriteResult;

bool mark(FlatStore& s) {
    while (true) {
        const auto ready = s.snapshot_prepare(1, 100);
        if (ready == Capture::Ready) return s.snapshot_mark(0, 100);
        if (ready == Capture::Error) return false;
    }
}
// The capture reads the old value first, as before every write.
void gate(FlatStore& s, const std::string& key) {
    while (s.snapshot_prepare_write(hash(key), slice(key)) == Capture::Pending) {
        if (auto chunk = s.snapshot_take_chunk()) s.snapshot_handoff_complete();
    }
}
std::string value_of(FlatStore& s, const std::string& key) {
    const KvObj* o = s.find_resident(hash(key), slice(key));
    return o ? std::string(o->str_value().p, o->str_value().n) : "(none)";
}
void write(FlatStore& s, const std::string& key, const std::string& value) {
    KvObj* o = string_object(key, value);
    require(s.insert(hash(key), o) == FlatStore::InsertResult::Inserted, "inserted");
}
// False: the last one has not given back all of its slots, as those that a capture still reads.
bool flush(FlatStore& s) {
    if (!s.size() || s.flush_busy()) return false;
    s.detach_flush(-1, false);
    uint32_t charged = 0;
    for (int i = 0; i < 100000 && s.reclaim_due(); ++i) s.reclaim_batch(8, charged);
    return true;
}

// ---- histories ----------------------------------------------------------------------------------
struct Histories {
    std::vector<std::string> keys;
    uint64_t run = 0;
    bool armed;

    // Two keys whose places are one behind the other, and one whose place is the last slot, so that it can
    // stand in the first.
    explicit Histories(bool armed) : armed(armed) {
        const uint32_t cap = table();
        keys = keys_at_slots(cap, cap / 4, 1, "a");
        keys.push_back(keys_at_slots(cap, cap / 4, 1, "b").front());
        keys.push_back(keys_at_slots(cap, cap - 1, 1, "c").front());
    }
    static uint32_t table() {
        FlatStore s(FlatStore::kMinCap);
        put(s, "x");
        require(mark(s), "marked");
        return T::cap(s);
    }
    static constexpr unsigned kChanges = 4;  // a write, an erase, and both as a transaction does them
    unsigned moves() const { return unsigned(keys.size()) * kChanges + 2; }

    void check(FlatStore& s, const std::map<std::string, std::string>& there) {
        for (const auto& key : keys) {
            const auto it = there.find(key);
            require(value_of(s, key) == (it == there.end() ? "(none)" : it->second), "every key has its value");
        }
        require(s.size() == there.size() + 1, "and there is no other");  // "frozen"
    }
    void one(const std::vector<unsigned>& moves_made) {
        ++run;
        FlatStore s(FlatStore::kMinCap);
        arm(s, armed);
        put(s, "frozen");
        put(s, keys[0], "old");
        std::map<std::string, std::string> there{{keys[0], "old"}};
        require(mark(s) && T::start_copy(s, 4 * T::cap(s)), "a copy begins");
        unsigned step = 0;
        for (const unsigned move : moves_made) {
            ++step;
            if (move == moves() - 1) {          // the cursor goes on by a half of the table
                if (T::copied(s) >= 0) T::copy_slots(s, T::cap(s) / 2);
            } else if (move == moves() - 2) {   // FLUSHALL
                gate(s, "frozen");
                gate(s, keys[0]);
                if (!flush(s)) continue;
                there.clear();
                put(s, "frozen");
            } else {
                const std::string& key = keys[move / kChanges];
                const std::string value = "v" + std::to_string(step);
                gate(s, key);
                switch (move % kChanges) {
                    case 0: write(s, key, value); there[key] = value; break;
                    case 1: s.erase(hash(key), slice(key)); there.erase(key); break;
                    default: {
                        KvObj* const next = move % kChanges == 2 ? string_object(key, value) : nullptr;
                        if (KvObj* old = T::exchange(s, key, next)) kvobj_free(old);
                        if (next) there[key] = value;
                        else there.erase(key);
                    }
                }
            }
            check(s, there);
        }
        if (T::copied(s) >= 0) T::copy_slots(s, UINT32_MAX);
        require(T::copied(s) < 0, "the copy ends");
        check(s, there);
        s.snapshot_cancel();
        while (s.rehashing()) s.active_expire(8);
        check(s, there);
    }
    void all(unsigned length) {
        std::vector<unsigned> made(length);
        uint64_t count = 1;
        for (unsigned i = 0; i < length; ++i) count *= moves();
        for (uint64_t n = 0; n < count; ++n) {
            uint64_t x = n;
            for (unsigned& move : made) move = unsigned(x % moves()), x /= moves();
            one(made);
        }
    }
};

void histories(unsigned length) {
    for (const bool armed : {false, true}) {
        Histories h(armed);
        for (unsigned n = 1; n <= length; ++n) h.all(n);
        std::printf("%s: %llu histories of up to %u changes\n", armed ? "with local readers" : "owner alone       ",
                    (unsigned long long)h.run, length);
    }
    const char* const names[] = {"FollowNew", "FollowReplaced", "FollowGone", "OnlyWhatIsCopied", "DropAtFlush"};
    for (unsigned rule = 0; rule < copy_rules::Count; ++rule) {
        std::fflush(nullptr);
        const pid_t child = fork();
        if (!child) {
            if (!std::freopen("/dev/null", "w", stderr) || !std::freopen("/dev/null", "w", stdout)) _exit(3);
            copy_rules::off[rule] = true;
            Histories h(false);
            for (unsigned n = 1; n <= 3; ++n) h.all(n);
            _exit(0);
        }
        int status = 0;
        waitpid(child, &status, 0);
        const bool noticed = !WIFEXITED(status) || WEXITSTATUS(status);
        std::printf("without %-17s %s\n", names[rule], noticed ? "a history breaks" : "NOTHING BREAKS");
        require(noticed, "each rule is needed");
    }
}

// ---- work ---------------------------------------------------------------------------------------
void work(bool armed, bool limited) {
    uint32_t copies = 0, captures = 0, ended_before = 0, flushes = 0;
    for (unsigned seed = 1; seed <= 40; ++seed) {
        std::mt19937 random(seed);
        const auto draw = [&](unsigned n) { return unsigned(random() % n); };
        FlatStore s;
        arm(s, armed);
        s.set_cached_now_ms(100);
        s.configure_maxmemory(limited, UINT64_MAX, MaxmemoryPolicy::AllKeysLru, 5);
        std::map<std::string, std::string> there;
        const unsigned range = 400u << seed % 7;
        bool was = false;
        for (unsigned i = 0; i < 12000; ++i) {
            const std::string key = "k" + std::to_string(draw(range));
            const std::string value = std::to_string(i) + std::string(draw(200), 'v');
            if (s.snapshot_active()) gate(s, key);
            switch (draw(16)) {
                default: write(s, key, value); there[key] = value; break;
                case 0: case 1: s.erase(hash(key), slice(key)); there.erase(key); break;
                case 2: {
                    if (!s.atomic_prepare_capacity(1)) break;
                    KvObj* const next = string_object(key, value);
                    if (KvObj* old = T::exchange(s, key, next)) kvobj_free(old);
                    there[key] = value;
                    break;
                }
                case 3: s.active_expire(draw(6)); break;
                case 4: {
                    if (draw(s.snapshot_active() ? 200 : 15)) break;  // while many keys come
                    if (s.snapshot_active()) {
                        ended_before += (T::copied(s) >= 0);
                        s.snapshot_cancel();
                    } else if (!s.rehashing() && mark(s)) {
                        ++captures;
                    }
                    break;
                }
                case 5: if (!draw(300) && flush(s)) {
                    there.clear();
                    ++flushes;
                }
                break;
            }
            copies += !std::exchange(was, (T::copied(s) >= 0)) && was;
            if (i % 64) continue;
            require(s.size() == there.size(), "as many keys as were written");
            uint32_t seen = 0;
            s.for_each([&](const KvObj* o) {
                const auto it = there.find(std::string(o->key().p, o->key().n));
                require(it != there.end() && o->str_value() == slice(it->second), "each is there with its value");
                ++seen;
            });
            require(seen == there.size(), "once");
            for (unsigned j = 0; j < 8; ++j) {
                const std::string probe = "k" + std::to_string(draw(range));
                const auto it = there.find(probe);
                require(value_of(s, probe) == (it == there.end() ? "(none)" : it->second), "and is found");
            }
        }
        if (s.snapshot_active()) s.snapshot_cancel();
        while (s.rehashing()) s.active_expire(8);
        for (const auto& [key, value] : there) require(value_of(s, key) == value, "also when all is merged");
    }
    std::printf("%s%s: %u copies in %u captures, %u unfinished when the capture ended, %u flushes\n",
                armed ? "with local readers" : "owner alone", limited ? ", with a limit" : "", copies, captures,
                ended_before, flushes);
    require(copies > 40 && ended_before, "copies took place");
}

// ---- bounded ------------------------------------------------------------------------------------
void bounded(bool armed) {
    FlatStore s;
    arm(s, armed);
    s.set_cached_now_ms(100);
    for (uint32_t i = 0; i < 30000; ++i) put(s, "old" + std::to_string(i), "v");
    require(mark(s), "marked");
    const uint32_t at_mark = T::cap(s);
    uint64_t most = 0, slowest = 0;
    uint32_t sizes = 0;
    for (uint32_t i = 0; i < 600000; ++i) {
        const int64_t copied = T::copied(s);
        const uint32_t merged = T::merged(s), cap = T::cap(s), frozen = T::frozen(s);
        if (i == 300000) s.snapshot_cancel();  // the rest of a copy, and then the merge
        const auto t = std::chrono::steady_clock::now();
        put(s, "new" + std::to_string(i), "v");
        slowest = std::max<uint64_t>(slowest, uint64_t((std::chrono::steady_clock::now() - t).count()));
        uint64_t looked = 0;
        const int64_t now = T::copied(s);
        if (now >= 0) looked += uint64_t(now - std::max<int64_t>(0, copied));
        else if (copied >= 0) looked += cap - copied;  // it took the table's place
        if (frozen && T::frozen(s) == frozen) looked += T::merged(s) - merged;
        else if (frozen && T::merged(s) < merged) looked += frozen - merged;
        most = std::max(most, looked);
        sizes += T::cap(s) != cap;
    }
    std::printf("%s: 600,000 new keys beside 30,000 frozen ones: %u -> %u slots in %u changes, at most %llu slots "
                "looked at for one key, the slowest took %.2f ms\n",
                armed ? "with local readers" : "owner alone       ", at_mark, T::cap(s), sizes,
                (unsigned long long)most, slowest / 1e6);
    require(sizes >= 3 && most <= 2 * FlatStore::kRehashSlotsPerOp, "two steps for one key at most");
}

// ---- memory -------------------------------------------------------------------------------------
void no_memory(bool armed) {
    FlatStore s(256);
    arm(s, armed);
    s.set_cached_now_ms(100);
    put(s, "old", "v");
    require(mark(s), "marked");
    const uint32_t cap = T::cap(s);
    g_flatstore_table_alloc_failures.store(UINT32_MAX / 2);
    uint32_t in = 0;
    for (;; ++in) {
        KvObj* o = string_object("n" + std::to_string(in));
        if (s.insert(hash("n" + std::to_string(in)), o) == FlatStore::InsertResult::Inserted) continue;
        kvobj_free(o);
        break;
    }
    require(in + 2 == cap, "every slot but one is used");  // "old" has its place kept
    g_flatstore_table_alloc_failures.store(0);
    for (uint32_t i = 0; i < 2000; ++i) put(s, "later" + std::to_string(i));
    require(T::cap(s) > cap, "and the table grows when there is memory again");
    for (uint32_t i = 0; i < in; ++i) require(value_of(s, "n" + std::to_string(i)) == "value", "nothing is lost");
    s.snapshot_cancel();
}

}  // namespace

int main(int argc, char** argv) {
    histories(argc > 1 && std::string(argv[1]) == "all" ? 5 : 4);
    for (const bool armed : {false, true})
        for (const bool limited : {false, true}) work(armed, limited);
    bounded(false);
    bounded(true);
    no_memory(false);
    no_memory(true);
    std::puts("table_copy_unit: PASS");
}
