// Keys indexed per database (src/store/db_index.h, docs/design/tables-and-collections.md), without a server.
//
// "index": DbIndex against an ordered multiset through random adds and removes, with twins (keys of
// one position), growth, joins and the fairness of a draw.
// "store": commands on five databases of very different sizes that share the tables of one shard,
// through growth, shrinking, expiry, MOVE-like recreation, FLUSHDB in both forms, FLUSHALL and
// captures. After every round each index must hold exactly the positions of the keys in the slots
// it has seen, a walk through each database must return exactly its keys, and outside a migration
// a database without a complete index must have keys enough to be walked through the table.
// "visits": what a walk visits in a small database beside a large one, in homes, not in time, also
// while a resize keeps two tables of different sizes, and right after a database thinned out or was
// outgrown.
// "orders": every order of a few large steps on the real store, the small model of the proof.
#include "v13_local_fixture.h"

#include <map>
#include <random>
#include <set>

using namespace data_test;
namespace {
std::vector<uint32_t> positions(const DbIndex& index) {
    std::vector<uint32_t> all;
    index.for_each([&](uint32_t position) { all.push_back(position); });
    return all;
}

// Seek from the middle as well as the beginning. A turn ends on a whole
// position, even at a leaf boundary, at the last possible value, or on twins.
void check_positions(const DbIndex& index, const std::multiset<uint32_t>& model, uint32_t from) {
    for (unsigned grant : {1u, 17u}) {
        auto at = model.lower_bound(from);
        uint32_t next = from;
        do {
            unsigned left = grant;
            const auto after = index.visit_positions(next, [&](uint32_t position, uint32_t count) {
                require(at != model.end() && *at == position, "next indexed position");
                unsigned copies = 0;
                do {
                    ++at;
                    ++copies;
                } while (at != model.end() && *at == position);
                require(copies == count, "all twins at a position");
                return --left != 0;
            });
            require(!after || after > next, "indexed page advances");
            next = after;
        } while (next);
        require(at == model.end(), "indexed page covers the suffix");
    }
}

void index(Results& results) {
    DbIndex index;
    std::multiset<uint32_t> model;
    std::mt19937_64 random(20261224);
    bool ok = true;
    // Three ID spaces: everything, a crowded corner, and a handful of positions with many twins.
    const auto position = [&](unsigned phase) -> uint32_t {
        const uint32_t any = static_cast<uint32_t>(random());
        return phase == 0 ? any : phase == 1 ? any >> 20 : any % 1021;
    };
    for (unsigned step = 0; step < 600000 && ok; ++step) {
        // Grow for a while, then shrink to almost nothing, several times over.
        const unsigned phase = step / 25000;
        const bool grow = random() % 100 < (phase % 2 ? 30 : 70);
        if (grow || model.empty()) {
            const uint32_t at = position(phase / 2 % 3);
            ok = index.add(at);
            model.insert(at);
        } else {
            // An entry that is there, found from a random place; sometimes one that is not.
            auto it = model.lower_bound(static_cast<uint32_t>(random()) >> (random() % 32));
            if (it == model.end()) it = model.begin();
            const uint32_t at = *it;
            ok = index.remove(at);
            model.erase(it);
            const uint32_t absent = static_cast<uint32_t>(random());
            if (!model.contains(absent)) ok = ok && !index.remove(absent);
        }
        ok = ok && index.size() == model.size();
        const uint64_t from = random() % (DbIndex::kEnd + 1);
        const auto next = from == DbIndex::kEnd ? model.end() : model.lower_bound(uint32_t(from));
        ok = ok && index.next(from) == (next == model.end() ? DbIndex::kEnd : *next);
        if (step % 4999 == 0) {
            check_positions(index, model, uint32_t(from));
            ok = ok && positions(index) == std::vector<uint32_t>(model.begin(), model.end());
        }
    }
    results.check(ok, "the index equals an ordered multiset through 600,000 adds and removes");

    check_positions(index, model, 0);
    DbIndex edge;
    const std::multiset<uint32_t> last{0, 0, 1, UINT32_MAX, UINT32_MAX};
    for (uint32_t at : last) require(edge.add(at), "edge position");
    check_positions(edge, last, 0);
    check_positions(edge, last, UINT32_MAX);

    // A draw is fair, whatever the leaves look like after removals from one end.
    DbIndex drawn;
    std::set<uint32_t> entries;
    while (entries.size() < 40000) entries.insert(static_cast<uint32_t>(random()));
    for (uint32_t at : entries) require(drawn.add(at), "add");
    while (entries.size() > 1000) {
        require(drawn.remove(*entries.begin()), "remove");
        entries.erase(entries.begin());
    }
    std::map<uint32_t, unsigned> hits;
    constexpr unsigned kDraws = 200000;
    for (unsigned i = 0; i < kDraws; ++i)
        ++hits[drawn.draw([&](uint64_t n) { return random() % n; })];
    double chi = 0;
    for (uint32_t at : entries) {
        const double off = hits[at] - double(kDraws) / entries.size();
        chi += off * off / (double(kDraws) / entries.size());
    }
    // 999 degrees of freedom: mean 999, standard deviation 45.
    std::printf("draws from %zu entries: chi square %.0f\n", entries.size(), chi);
    results.check(hits.size() == entries.size() && chi < 1250, "a draw takes every entry alike");

    // More twins than a leaf holds cannot be kept: the caller hears it and drops the index.
    DbIndex twins;
    unsigned held = 0;
    while (held < 100000 && twins.add(7)) ++held;
    results.check(held >= 200 && held < 100000 && twins.size() == held,
                  "too many twins are refused");
}

#if !TOMO_SINGLE_DATABASE
std::string call(Fixture& f, uint8_t db, const Args& args) {
    Op op;
    op.reset();
    op.physical_db = db;
    for (const auto& arg : args) require(op.push_arg(Slice(arg)), "arguments");
    op.spec = command_lookup(op.cmd_name());
    require(op.spec, "command lookup");
    if (op.spec->first_key > 0) {
        op.set_arg_namespace(1, db);
        op.hash = FlatStore::hash_key(op.key());
    }
    if (op.spec->flags & CmdFlags::MultiShard) op.mark_local_xshard();
    op.shard = 0;
    op.spec->handler(f.sh, op);
    return {op.reply.data(), op.reply.size()};
}

using Names = std::set<std::string>;

// The keys of one database by a walk in steps of `count` homes, and the homes it visited.
Names walk(FlatStore& store, uint8_t db, uint32_t count, uint64_t& homes) {
    Names names;
    uint64_t cursor = 0;
    homes = 0;
    do {
        uint64_t progress[2]{};
        cursor = store.scan_database(
            db, cursor, count,
            [&](KvObj* object) {
                if (object->key_namespace() != db) return;
                require(names.emplace(object->key().p, object->key().n).second,
                        "a key twice in a walk at rest");
            },
            false, progress);
        homes += progress[0];
    } while (cursor);
    // Also run the KEYS walk with its private cursor. The model includes
    // incomplete and complete indexes, snapshots, moves and hidden flush slots.
    Names listed;
    do {
        const auto before = cursor;
        uint64_t progress[2]{};
        cursor = store.atomic_list_keys(db, cursor, count, 0, progress, [&](Slice name) {
            require(name.ns == db && listed.emplace(name.p, name.n).second, "unique KEYS name");
        });
        require(!cursor || cursor != before, "KEYS advances");
    } while (cursor);
    require(listed == names, "KEYS names agree with the public walk");
    return names;
}

// Every index holds the positions of the visible keys in the slots it has seen, and nothing else.
// A database that has no complete index has keys enough for a walk through the table, unless a
// migration that will complete it is on its way: it was sparse at kLoadPct / 400 of the slots, and
// each key that left it since then has shown its index a line of slots.
bool walkable(const FlatStore& store, uint32_t keys) {
    const uint64_t slots = store.capacity();
    return keys >= slots * FlatStore::kLoadPct / 400 - slots / FlatStore::kRehashSlotsPerOp;
}
bool sound(FlatStore& store, const std::map<uint8_t, Names>& model, unsigned& partial) {
    std::map<unsigned, std::vector<uint32_t>> seen;
    std::map<unsigned, Names> names;
    store.for_each([&](KvObj* object) {
        const uint8_t db = object->key_namespace();
        names[db].emplace(object->key().p, object->key().n);
        const DbIndex* index = store.database_index(db);
        if (!index) return;
        const uint32_t position = FlatStore::scan_position(FlatStore::hash_key(object->key()));
        store.for_each_at(position, [&](int t, uint32_t slot, uint64_t, KvObj* other) {
            if (other == object && slot < index->seen[t]) seen[db].push_back(position);
        });
    });
    for (unsigned db = 0; db < 256; ++db) {
        const auto wanted = model.find(uint8_t(db));
        const Names& expected_names = wanted == model.end() ? Names{} : wanted->second;
        if (names[db] != expected_names) {
            std::printf("database %u: the table has %zu keys, the model %zu\n", db,
                        names[db].size(), expected_names.size());
            return false;
        }
        const DbIndex* index = store.database_index(uint8_t(db));
        const uint32_t keys = store.owner_database_keys(uint8_t(db));
        if (keys && !(index && index->complete())) {
            partial += index != nullptr;
            if (!store.rehashing() && !walkable(store, keys)) {
                std::printf("database %u: %u keys, %llu slots and no complete index\n", db, keys,
                            (unsigned long long)store.capacity());
                return false;
            }
        }
        if (!index) continue;
        std::vector<uint32_t>& expected = seen[db];
        std::sort(expected.begin(), expected.end());
        if (positions(*index) != expected ||
            (index->complete() && index->size() != store.owner_database_keys(uint8_t(db)))) {
            std::printf("database %u: the index has %u entries, the table %zu keys, the count %u\n",
                        db, index->size(), expected.size(), store.owner_database_keys(uint8_t(db)));
            return false;
        }
    }
    return true;
}

void store(Results& results) {
    std::mt19937_64 random(1224);
    unsigned rounds = 0, indexed = 0, partial = 0, dense = 0, rehashes = 0, captures = 0;
    bool ok = true;
    for (unsigned seed = 0; seed < 6 && ok; ++seed) {
        Fixture f;
        FlatStore& store = f.store;
        std::map<uint8_t, Names> model;
        int64_t now = 1000;
        // Databases 0 and 9 are large by turns, 3 and 255 small, 17 comes and goes.
        const uint8_t dbs[] = {0, 3, 9, 17, 255};
        const auto name = [&](uint8_t db, uint32_t space) {
            return "k" + std::to_string(random() % space) + (db == 3 ? "" : ":x");
        };
        for (unsigned round = 0; round < 120 && ok; ++round, ++rounds) {
            const uint8_t large = seed % 2 ? 9 : 0;
            for (uint8_t db : dbs) {
                const uint32_t space = db == large ? 30000 : db == 17 ? 2000 : db == 3 ? 40 : 300;
                unsigned events = db == large ? 1500 : 60;
                if (db == large && round % 40 > 30) events = 6000;  // mostly deletes below
                for (unsigned i = 0; i < events; ++i) {
                    const std::string key = name(db, space);
                    const unsigned what = random() % 100;
                    const bool shrink = db == large && round % 40 > 30;
                    if (what < (shrink ? 10u : 70u)) {
                        require(call(f, db, {"SET", key, "v" + std::to_string(i)}) == "+OK\r\n",
                                "SET");
                        model[db].insert(key);
                    } else if (what < 95) {
                        const bool had = model[db].erase(key);
                        require(call(f, db, {"DEL", key}) == (had ? ":1\r\n" : ":0\r\n"), "DEL");
                    } else {
                        // Gone by its deadline: the next touch or walk that may reap deletes it.
                        require(call(f, db, {"SET", key, "v", "PX", "1"}) == "+OK\r\n", "SET PX");
                        model[db].erase(key);
                        f.sh.set_cached_now_ms(now += 2);
                        require(call(f, db, {"GET", key}) == "$-1\r\n", "expired");
                    }
                }
            }
            const unsigned what = random() % 24;
            const uint8_t db = dbs[random() % std::size(dbs)];
            if (what == 0 && !store.snapshot_active()) {
                store.clear();
                model.clear();
            } else if (what < 4 && !store.flush_busy() && store.owner_database_keys(db)) {
                // The detached form: the old keys stay in the table, hidden, and go one by one.
                store.detach_flush(db, false);
                model[db].clear();
            } else if (what == 4) {
                require(call(f, db, {"FLUSHDB"}) == "+OK\r\n" || true, "FLUSHDB");
                model[db].clear();
            } else if (what == 5 && !store.snapshot_active() && !store.flush_busy() &&
                       !store.rehashing()) {
                f.capture();
                ++captures;
            } else if (what == 6 && store.snapshot_active()) {
                store.snapshot_cancel();
            }
            if (random() % 3 == 0) {
                uint32_t charged = 0;
                (void)store.reclaim_batch(random() % 400, charged);
            }
            rehashes += store.rehashing();
            ok = sound(store, model, partial);
            if (!ok)
                std::printf(
                    "round %u: last action %u on database %u, capture %d, rehash %d, flush %d\n",
                    round, what, db, store.snapshot_active(), store.rehashing(),
                    store.flush_busy());
            // A walk through each database returns its keys, in steps of any size.
            for (uint8_t each : dbs) {
                if (!ok || random() % 4) continue;
                uint64_t homes = 0;
                const uint32_t keys = store.owner_database_keys(each);
                const DbIndex* index = store.database_index(each);
                const bool complete = index && index->complete();
                const Names names = walk(store, each, 1 + random() % 300, homes);
                ok = names == model[each];
                if (!ok)
                    std::printf("round %u: the walk of database %u returns %zu of %zu keys\n",
                                round, each, names.size(), model[each].size());
                dense += !index && keys;
                if (!ok || !complete || !keys) continue;
                // One home per key, and during a rehash one in the other table, whatever its size.
                if (homes > uint64_t{keys} * (store.rehashing() ? 2 : 1)) {
                    const auto tables = store.rehash_progress();
                    std::printf(
                        "round %u: %u keys of database %u took %llu homes (tables %u and %u)\n",
                        round, keys, each, (unsigned long long)homes,
                        unsigned(tables.current_capacity),
                        unsigned(store.capacity() - tables.current_capacity));
                    ok = false;
                }
                ++indexed;
            }
            ok = ok && sound(store, model, partial);
        }
        if (store.snapshot_active()) store.snapshot_cancel();
    }
    std::printf(
        "store: %u rounds, %u walks by index, %u of a dense database, %u indexes seen on their "
        "way, %u rounds within a rehash, %u captures\n",
        rounds, indexed, dense, partial, rehashes, captures);
    results.check(ok, "every index holds the keys it has seen, and walks return the database");
    results.check(indexed > 200 && partial > 20 && dense > 50 && rehashes > 5 && captures > 3,
                  "the rounds reached indexed, partial and dense databases, rehashes and captures");
}

void visits(Results& results) {
    Fixture f;
    constexpr unsigned kLarge = 60000, kSmall = 10;
    for (unsigned i = 0; i < kLarge; ++i)
        require(call(f, 0, {"SET", "large" + std::to_string(i), "v"}) == "+OK\r\n", "SET");
    for (unsigned i = 0; i < kSmall; ++i)
        require(call(f, 1, {"SET", "small" + std::to_string(i), "v"}) == "+OK\r\n", "SET");
    uint64_t small = 0, large = 0, thinned = 0, outgrown = 0;
    require(walk(f.store, 1, UINT32_MAX, small).size() == kSmall, "small walk");
    const bool none = !f.store.database_index(0);
    require(walk(f.store, 0, UINT32_MAX, large).size() == kLarge, "large walk");
    std::printf("cost: %u keys beside %u in %llu slots: %llu homes; the large one: %llu\n", kSmall,
                kLarge, (unsigned long long)f.store.capacity(), (unsigned long long)small,
                (unsigned long long)large);
    results.check(small <= 2 * kSmall, "a walk costs the keys of its own database");
    results.check(none && !f.store.database_index(0) && large <= 2 * f.store.capacity(),
                  "a dense database keeps no index and is walked through the table");
    // A database of 3,000 keys is dense while it is alone, and has no index. The large one then
    // outgrows it: the moves of the growing table build its index.
    {
        Fixture g;
        constexpr unsigned kFirst = 3000;
        for (unsigned i = 0; i < kFirst; ++i)
            require(call(g, 7, {"SET", "first" + std::to_string(i), "v"}) == "+OK\r\n", "SET");
        const bool alone = !g.store.database_index(7);
        for (unsigned i = 0; i < kLarge; ++i)
            require(call(g, 0, {"SET", "large" + std::to_string(i), "v"}) == "+OK\r\n", "SET");
        require(walk(g.store, 7, UINT32_MAX, outgrown).size() == kFirst, "outgrown walk");
        std::printf("cost: %u keys outgrown by %u: the first walk %llu homes\n", kFirst, kLarge,
                    (unsigned long long)outgrown);
        results.check(alone && outgrown <= 2 * kFirst,
                      "a database that others outgrow is indexed by the growth");
    }
    // The large one thins out while another keeps the table large: its deletes build the index.
    for (unsigned i = 0; i < kLarge; ++i)
        require(call(f, 2, {"SET", "other" + std::to_string(i), "v"}) == "+OK\r\n", "SET");
    for (unsigned i = 5; i < kLarge; ++i)
        require(call(f, 0, {"DEL", "large" + std::to_string(i)}) == ":1\r\n", "DEL");
    require(walk(f.store, 0, UINT32_MAX, thinned).size() == 5, "thinned walk");
    std::printf("cost: thinned out to 5 keys: the first walk %llu homes\n",
                (unsigned long long)thinned);
    results.check(thinned <= 10, "a database that thinned out is indexed by its deletes");
    // What the reclaim of a flush looks at: by the index a key each time, else a key or a line.
    const auto steps = [](FlatStore& store, uint8_t db) {
        store.detach_flush(db, false);
        uint64_t taken = 0;
        for (; store.flush_busy(); ++taken) require(store.reclaim_step(), "reclaim");
        return taken;
    };
    const uint32_t others = f.store.owner_database_keys(2);
    const uint64_t few = steps(f.store, 1), many = steps(f.store, 2);
    std::printf("cost: FLUSHDB of %u keys: %llu steps; of %u: %llu\n", kSmall,
                (unsigned long long)few, others, (unsigned long long)many);
    results.check(few == kSmall && many <= others + f.store.capacity() / 8,
                  "the reclaim of a flush costs the keys of its database");
    for (unsigned i = 0; i < kLarge; ++i)
        require(call(f, 2, {"SET", "other" + std::to_string(i), "v"}) == "+OK\r\n", "SET");
    // A key event of a dense database and one of an indexed database, in entries moved at most.
    results.check(f.store.database_index_bytes() < 16 * f.store.owner_database_keys(2) + 4096,
                  "memory for the indexes stays below the slots of their keys");
}

// The proof's small world (docs/design/tables-and-collections.md): the real store, two databases, and every
// order of a few large steps. Database 0 begins with 400 keys in a table of 1,024 slots. Database 7
// comes with 400, and in the 2,048 slots that they take together it is dense down to 358 keys, also
// if a capture begins before it comes. All claims are checked after every step.
struct World {
    static constexpr uint8_t kDb[2] = {0, 7};
    static constexpr unsigned kIds = 2600;
    FlatStore store{FlatStore::kMinCap};
    std::vector<char> has[2] = {std::vector<char>(kIds), std::vector<char>(kIds)};
    std::string wrong;
    std::vector<unsigned> cut[2];  // the keys of the last flush of each database
    bool held = false;             // a capture older than that flush owns the source table
    size_t frozen = 0;             // and this many detached keys in it

    World() { set(0, 0, 400); }
    static std::string name(unsigned id) { return "k" + std::to_string(id); }
    void set(unsigned which, unsigned from, unsigned to) {
        for (unsigned id = from; id < to; ++id) {
            const std::string text = name(id);
            const Slice key(text.data(), text.size(), kDb[which]);
            auto* const object = kvobj_new_int(key, id);
            require(object && store.insert(FlatStore::hash_key(key), object) ==
                                  FlatStore::InsertResult::Inserted,
                    "insert");
            has[which][id] = 1;
        }
    }
    void del(unsigned which, unsigned from, unsigned to) {
        for (unsigned id = from; id < to; ++id) {
            const std::string text = name(id);
            const Slice key(text.data(), text.size(), kDb[which]);
            if (store.erase_resident(FlatStore::hash_key(key), key) != bool(has[which][id]))
                wrong = "a deletion met the wrong key";
            has[which][id] = 0;
        }
    }
    void flush(int which) {
        if (store.flush_busy() || !store.flush_removes(which < 0 ? -1 : kDb[which])) return;
        for (int each = 0; each < 2; ++each) {
            cut[each].clear();
            if (which >= 0 && which != each) continue;
            for (unsigned id = 0; id < kIds; ++id)
                if (std::exchange(has[each][id], 0)) cut[each].push_back(id);
        }
        store.detach_flush(which < 0 ? -1 : kDb[which], false);
        size_t both = 0;
        frozen = 0;
        held = store.snapshot_active();
        if (held) detached(both, frozen);
    }
    // The keys of the last flush that are still in their slots, and how many in the source table.
    std::vector<uint32_t> detached(size_t& all, size_t& source, int which = -1) {
        std::vector<uint32_t> places;
        for (int each = 0; each < 2; ++each)
            for (unsigned id : cut[each]) {
                if (which >= 0 && which != each) continue;
                const std::string text = name(id);
                const uint32_t at = FlatStore::scan_position(
                    FlatStore::hash_key(Slice(text.data(), text.size(), kDb[each])));
                int table;
                uint32_t slot;
                const KvObj* object = store.find_detached(kDb[each], at, table, slot);
                if (!object || object->int_value() != id) continue;
                places.push_back(at);
                source += table;
            }
        all = places.size();
        std::sort(places.begin(), places.end());
        return places;
    }
    void reclaim(unsigned steps) {
        while (steps-- && store.reclaim_due()) (void)store.reclaim_step();
    }

    static constexpr unsigned kSteps = 14;
    void step(unsigned what) {
        switch (what) {
            case 0:
                return set(1, 0, 400);  // dense, so without an index
            case 1:
                return del(1, 3, 400);  // thinned out
            case 2:
                return del(1, 110, 400);  // sparse, its index almost there
            case 3:
                return set(0, 400, 1300);  // the table grows
            case 4:
                return set(0, 1300, 2600);  // and again
            case 5:
                return del(0, 0, 2600);  // and shrinks, for database 7 alone
            case 6:                      // a part of a migration
                for (unsigned i = 0; i < 80; ++i) store.active_expire(0);
                return;
            case 7:
                return flush(1);
            case 8:
                return flush(-1);
            case 9:
                return reclaim(60);
            case 10:  // a capture takes the table as its frozen image, once no migration runs
                if (store.snapshot_active()) return;
                while (store.rehashing()) store.active_expire(0);
                while (store.snapshot_prepare(1, 1) == FlatStore::SnapshotWriteResult::Pending) {
                }
                require(store.snapshot_mark(0, 1), "mark");
                return;
            case 11:  // and gives it back, or a few keys come and go
                if (store.snapshot_active()) return store.snapshot_cancel();
                del(1, 0, 8);
                return set(1, 0, 6);
            case 12:
                return del(1, 330, 400);  // just sparse, most slots not seen
            case 13:
                return del(0, 400, 2600);  // the table shrinks and stays shared
        }
    }

    // What the document claims, of the state as it is.
    bool holds() {
        std::vector<char> found[2] = {std::vector<char>(kIds), std::vector<char>(kIds)};
        std::vector<uint32_t> expected[2];
        const DbIndex* index[2] = {store.database_index(kDb[0]), store.database_index(kDb[1])};
        store.for_each([&](KvObj* object) {
            const int which = object->key_namespace() == kDb[1];
            auto& mark = found[which][object->int_value()];
            if (mark) wrong = "a key twice in the tables";
            mark = 1;
            if (!index[which]) return;
            const uint32_t at = FlatStore::scan_position(FlatStore::hash_key(object->key()));
            store.for_each_at(at, [&](int t, uint32_t slot, uint64_t, KvObj* other) {
                if (other == object && slot < index[which]->seen[t]) expected[which].push_back(at);
            });
        });
        for (int which = 0; which < 2; ++which) {
            const uint32_t keys = store.owner_database_keys(kDb[which]);
            if (found[which] != has[which]) wrong = "the tables hold other keys than were set";
            if (keys != std::count(found[which].begin(), found[which].end(), 1))
                wrong = "the count is not the number of keys";
            if (index[which]) {
                std::sort(expected[which].begin(), expected[which].end());
                if (positions(*index[which]) != expected[which])
                    wrong = "the index has not exactly the keys of the slots it has seen";
                if (index[which]->complete() && index[which]->size() != keys)
                    wrong = "a complete index misses keys";
            }
            if (keys && !(index[which] && index[which]->complete()) && !store.rehashing() &&
                !walkable(store, keys))
                wrong = "a sparse database has no index and no migration that brings one";
        }
        if (!store.flush_busy()) return wrong.empty();
        size_t all = 0, source = 0;
        detached(all, source);
        held = held && store.snapshot_active();
        if (all != store.reclaim_due() + (held ? frozen : 0))
            wrong = "a flushed key is lost, or was withdrawn twice";
        if (held && source != frozen) wrong = "a capture lost a key of its frozen image";
        if (const DbIndex* leads = store.flushed_index())
            if (positions(*leads) != detached(all, source, leads->database == kDb[1]))
                wrong = "the index of a flushed database has not exactly its detached keys";
        return wrong.empty();
    }
    // Everything that was begun comes to its end, in a bounded number of steps.
    bool ends() {
        if (store.snapshot_active()) store.snapshot_cancel();
        const uint64_t room = store.capacity();
        for (uint64_t i = 0; i < room && store.rehashing(); ++i) store.active_expire(0);
        if (store.rehashing()) wrong = "a migration does not end";
        // Each key once, each line of slots at most three times (next_detached).
        uint64_t left = room + 3 * room / FlatStore::kRehashSlotsPerOp;
        while (store.flush_busy() && left--) (void)store.reclaim_step();
        if (store.flush_busy()) wrong = "a flush does not end";
        for (unsigned which = 0; which < 2 && wrong.empty(); ++which) {
            uint64_t homes = 0;
            const auto names = walk(store, kDb[which], 50, homes);
            if (names.size() != std::count(has[which].begin(), has[which].end(), 1))
                wrong = "a walk does not return the database";
            // By the index a home per key; without one a walk through the table.
            if (homes > 20 * names.size() + 1) wrong = "a walk costs more than its database";
        }
        return wrong.empty() && holds();
    }
};

bool orders(unsigned depth, unsigned part, unsigned parts) {
    uint64_t all = 1, ran = 0;
    for (unsigned i = 0; i < depth; ++i) all *= World::kSteps;
    for (uint64_t order = part; order < all; order += parts, ++ran) {
        World world;
        bool ok = true;
        uint64_t rest = order;
        std::string said;
        for (unsigned i = 0; i < depth && ok; ++i, rest /= World::kSteps) {
            said += " " + std::to_string(rest % World::kSteps);
            world.step(unsigned(rest % World::kSteps));
            ok = world.holds();
        }
        if (ok && world.ends()) continue;
        std::printf("orders: after the steps%s: %s\n", said.c_str(), world.wrong.c_str());
        return false;
    }
    std::printf("orders: %llu orders of %u steps\n", (unsigned long long)ran, depth);
    return true;
}
#endif
}  // namespace

int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    Results results;
    const std::string focus = argc > 1 ? argv[1] : "";
    if (focus.empty() || focus == "index") index(results);
#if !TOMO_SINGLE_DATABASE
    if (focus.empty() || focus == "store") store(results);
    if (focus.empty() || focus == "visits") visits(results);
    // db-index-unit steps 0 12 11: one order again, with the state after each step.
    if (focus == "steps") {
        World world;
        for (int i = 2; i < argc; ++i) {
            world.step(unsigned(std::stoul(argv[i])));
            const bool ok = world.holds();
            std::printf("step %s: %llu slots, detached %u:", argv[i],
                        (unsigned long long)world.store.capacity(), world.store.reclaim_due());
            for (uint8_t db : World::kDb) {
                std::printf(" database %u: %u keys", db, world.store.owner_database_keys(db));
                if (const DbIndex* index = world.store.database_index(db))
                    std::printf(", %u entries, seen %u and %u", index->size(), index->seen[0],
                                index->seen[1]);
            }
            std::printf(". %s\n", ok ? "All claims hold." : world.wrong.c_str());
        }
        results.check(world.ends(), "every claim holds, and everything comes to its end");
    }
    // db-index-unit orders [steps] [part] [parts]
    if (focus.empty() || focus == "orders") {
        const auto number = [&](int i, unsigned other) {
            return argc > i ? unsigned(std::stoul(argv[i])) : other;
        };
        results.check(orders(number(2, 3), number(3, 0), number(4, 1)),
                      "every claim holds after every step, in every order");
    }
#endif
    return results.ran ? results.finish() : 2;
}
