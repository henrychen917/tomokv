// Hashes, sets and lists must cost what they change (pre-freeze audit, scope cmddata1).
// Every shape check compares two sizes, or two commands, on the same machine in the same run and
// takes the best of several rounds, so a busy machine moves both sides alike. A check that fails
// names the two times it compared.
#include "v13_local_fixture.h"
#include "src/snapshot/format.h"
#include "src/cmd/t_hash_ttl.h"
#include "src/cmd/xshard.h"
#include <deque>
#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <random>
#include <set>
using namespace data_test;

namespace {
Results results;

std::string bulk(const std::string& v) {
    return "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n";
}
std::string number(int64_t v) { return ":" + std::to_string(v) + "\r\n"; }

template <class Fn>
double best_ns(Fn&& fn, int rounds = 7) {
    double best = 1e300;
    for (int i = 0; i < rounds; ++i) {
        const auto start = std::chrono::steady_clock::now();
        fn();
        const std::chrono::duration<double, std::nano> took = std::chrono::steady_clock::now() - start;
        best = std::min(best, took.count());
    }
    return best;
}

void shape(const std::string& name, double left, double right, double factor) {
    char text[200];
    std::snprintf(text, sizeof text, "%s (%.0f ns against %.0f ns, allowed factor %.1f)",
                  name.c_str(), left, right, factor);
    results.check(left <= right * factor, text);
}

// ---- finding 1: loading a hash, and writing to a compact hash -------------------------------

struct ImagePair {
    std::string field, value;
    int64_t expire = -1;
};

// The image of a hash as the snapshot, the append-only file, RESTORE, COPY and EXEC hand it to the
// loader: [u32 flen][field][u32 vlen][value] per pair, and [i64 deadline] after it in encoding 1.
std::string image(const std::vector<ImagePair>& pairs, bool deadlines) {
    std::string out;
    auto u32 = [&](uint32_t v) {
        uint8_t b[4];
        snapshot_put_u32(b, v);
        out.append(reinterpret_cast<const char*>(b), 4);
    };
    for (const auto& pair : pairs) {
        u32(pair.field.size());
        out += pair.field;
        u32(pair.value.size());
        out += pair.value;
        if (deadlines) {
            uint8_t b[8];
            snapshot_put_u64(b, static_cast<uint64_t>(pair.expire));
            out.append(reinterpret_cast<const char*>(b), 8);
        }
    }
    return out;
}

KvObj* load(const std::string& key, const std::string& bytes, bool deadlines, const TypeLimits& limits,
            SnapshotHookStatus want = SnapshotHookStatus::Ok) {
    KvObj* object = nullptr;
    const auto status = hash_snapshot_hooks().load(Slice(key), deadlines ? 1 : 0, -1, Slice(bytes),
                                                   limits, 0, object);
    require(status == want && (object != nullptr) == (want == SnapshotHookStatus::Ok), "load status");
    return object;
}

const int64_t kLater = 4102444800000;  // 2100: not lapsed
const int64_t kLapsed = 1;             // 1970: lapsed

// What loading an image pair by pair through HSET gives, and so what the loader must give: a field
// keeps the place of its first occurrence and takes its last value; a lapsed occurrence is not
// loaded; a deadline stays until a later occurrence brings another; the hash is compact when it has
// at most max_entries different fields and no loaded field or value is longer than max_value.
void check_image(const std::string& name, const std::vector<ImagePair>& pairs, bool deadlines,
                 TypeLimits limits = {}) {
    std::vector<ImagePair> model;
    std::map<std::string, size_t> where;
    bool wide = false, any = false;
    for (const auto& pair : pairs) {
        if (deadlines && pair.expire >= 0 && pair.expire <= kLapsed) continue;
        any = true;
        wide |= pair.field.size() > limits.hash.max_value || pair.value.size() > limits.hash.max_value;
        const auto [at, fresh] = where.emplace(pair.field, model.size());
        if (fresh) {
            model.push_back(pair);
        } else {
            model[at->second].value = pair.value;
            if (pair.expire >= 0) model[at->second].expire = pair.expire;
        }
    }
    Fixture f(limits);
    KvObj* object = load("h", image(pairs, deadlines), deadlines, limits);
    const bool compact = !wide && model.size() <= limits.hash.max_entries;
    bool ok = (CollectionRef(object).encoding() == CollectionEncoding::Compact) == compact &&
              CollectionRef(object).entries() == model.size();
    if (!any) {
        // Every field lapsed: the key comes back already expired and is never seen.
        ok = ok && object->expire_at_ms() == 1;
        kvobj_free(object);
        results.check(ok, name);
        return;
    }
    const Slice key("h", 1);
    require(f.store.insert(FlatStore::hash_key(key), object) == FlatStore::InsertResult::Inserted,
            "insert loaded hash");
    f.store.note_loaded_object(FlatStore::hash_key(key), object);
    std::string all = "*" + std::to_string(model.size() * 2) + "\r\n";
    Args times{"HPEXPIRETIME", "h", "FIELDS", std::to_string(model.size())};
    std::string deadlines_reply = "*" + std::to_string(model.size()) + "\r\n";
    uint64_t logical = 0;
    for (const auto& pair : model) {
        all += bulk(pair.field) + bulk(pair.value);
        times.push_back(pair.field);
        deadlines_reply += number(deadlines && pair.expire >= 0 ? pair.expire : -1);
        logical += pair.field.size() + pair.value.size();
    }
    ok = ok && f.call({"HGETALL", "h"}) == all && f.call({"HLEN", "h"}) == number(model.size()) &&
         f.call(times) == deadlines_reply;
    // The loaded hash is a hash like any other: it takes a write and keeps its books.
    object = f.lookup(key);
    const CollectionRef ref(object);
    ok = ok && kvobj_size(object) == kvobj_charged_size(object);
    if (ref.encoding() == CollectionEncoding::Compact)
        ok = ok && (ref.is_embedded() ? ref.aux0() : ref.external_as<HashVal>()->compact_payload_bytes) ==
                       logical;
    else
        ok = ok && ref.payload_bytes() == logical;
    ok = ok && f.call({"HSET", "h", model.front().field, "changed"}) == number(0) &&
         f.call({"HGET", "h", model.front().field}) == bulk("changed") &&
         f.call({"HSET", "h", "a-new-field", "1"}) == number(1) &&
         f.call({"HLEN", "h"}) == number(model.size() + 1);
    results.check(ok, name);
}

std::vector<ImagePair> plain(int n, size_t value = 12) {
    std::vector<ImagePair> pairs;
    for (int i = 0; i < n; ++i) {
        char field[16];
        std::snprintf(field, sizeof field, "f%04d", i);
        pairs.push_back({field, std::string(value, char('a' + i % 26))});
    }
    return pairs;
}

void check_loader() {
    for (int n : {1, 2, 3, 15, 16, 17, 18, 64, 511, 512, 513, 514, 1024, 5000})
        check_image("image of " + std::to_string(n) + " fields", plain(n), false);
    check_image("one long value among 100 makes a field table", [] {
        auto pairs = plain(100);
        pairs[57].value.assign(65, 'x');
        return pairs;
    }(), false);
    check_image("one long field among 3 makes a field table", [] {
        auto pairs = plain(3);
        pairs[2].field.assign(65, 'x');
        return pairs;
    }(), false);
    check_image("a value of the limit's length stays compact", [] {
        auto pairs = plain(40);
        pairs[0].value.assign(64, 'x');
        return pairs;
    }(), false);
    // An image that names a field twice: first place, last value, form by different fields.
    for (int n : {2, 5, 16, 17, 40, 512, 513, 700}) {
        auto pairs = plain(n);
        pairs.push_back({pairs[0].field, "last"});
        pairs.insert(pairs.begin() + n / 2, {pairs[n - 1].field, "middle"});
        pairs.push_back({pairs[n / 3].field, std::string(30, 'z')});
        check_image("image of " + std::to_string(n) + " fields, three named twice", pairs, false);
    }
    check_image("600 pairs of 300 fields stay compact", [] {
        auto pairs = plain(300);
        auto again = plain(300, 20);
        pairs.insert(pairs.end(), again.begin(), again.end());
        return pairs;
    }(), false);
    check_image("1026 pairs of 513 fields make a field table", [] {
        auto pairs = plain(513);
        auto again = plain(513, 5);
        pairs.insert(pairs.end(), again.begin(), again.end());
        return pairs;
    }(), false);
    check_image("a field named twice, the long value first, makes a field table", [] {
        auto pairs = plain(4);
        pairs[1].value.assign(200, 'x');
        pairs.push_back({pairs[1].field, "short"});
        return pairs;
    }(), false);
    // Field deadlines: kept, lapsed fields left out, also when nothing is left.
    for (int n : {1, 3, 20, 512, 600}) {
        auto pairs = plain(n);
        for (int i = 0; i < n; ++i) pairs[i].expire = i % 3 == 0 ? kLater + i : i % 3 == 1 ? -1 : kLapsed;
        check_image("image of " + std::to_string(n) + " fields with deadlines", pairs, true);
    }
    check_image("every field lapsed", [] {
        auto pairs = plain(5);
        for (auto& pair : pairs) pair.expire = kLapsed;
        return pairs;
    }(), true);
    check_image("600 pairs, 100 of them live, are a compact hash", [] {
        auto pairs = plain(600);
        for (int i = 0; i < 600; ++i) pairs[i].expire = i < 100 ? kLater : kLapsed;
        return pairs;
    }(), true);
    check_image("a deadline outlives a second occurrence without one", [] {
        auto pairs = plain(30);
        pairs[4].expire = kLater;
        pairs.push_back({pairs[4].field, "again", -1});
        pairs.push_back({pairs[5].field, "again", kLater + 5});
        return pairs;
    }(), true);
    {
        TypeLimits small;
        small.hash = {4, 8};
        check_image("limits of 4 entries: 4 fields compact", plain(4, 8), false, small);
        check_image("limits of 4 entries: 5 fields a table", plain(5, 8), false, small);
        check_image("limits of 8 bytes: a 9-byte value a table", plain(2, 9), false, small);
    }
    // A cut image is refused whole, wherever the cut falls.
    const auto whole = image(plain(40), false);
    bool refused = true;
    for (size_t cut = 1; cut < whole.size(); ++cut) {
        // A cut on a pair boundary is a shorter image, not a damaged one.
        if (cut % (4 + 5 + 4 + 12) == 0) continue;
        KvObj* object = nullptr;
        refused = refused && hash_snapshot_hooks().load(Slice("h", 1), 0, -1, Slice(whole.data(), cut),
                                                        TypeLimits{}, 0, object) ==
                                 SnapshotHookStatus::Corrupt && !object;
    }
    results.check(refused, "a cut image is refused");

    // Shape: the cost of a pair does not grow with the hash it is loaded into. It grew eightfold
    // from 64 to 512 fields while every pair was searched for in the hash being built.
    const TypeLimits limits;
    const auto small = image(plain(64), false), large = image(plain(512), false),
               table = image(plain(513), false);
    auto loads = [&](const std::string& bytes, int times) {
        return best_ns([&] {
            for (int i = 0; i < times; ++i) kvobj_free(load("h", bytes, false, limits));
        });
    };
    const double per_small = loads(small, 80) / (80 * 64), per_large = loads(large, 10) / (10 * 512),
                 per_table = loads(table, 10) / (10 * 513);
    shape("loading: a pair of a 512-field hash costs no more than one of a 64-field hash", per_large,
          per_small, 2);
    // One field more than the compact form holds is a field table: its pairs cost what the table
    // costs, not that plus a compact hash built first and searched 512 times.
    shape("loading: a pair of a 513-field hash costs at most six of a 512-field hash", per_table,
          per_large, 6);
}

void check_hash_writes() {
    // The same commands on a hash of 64 and of 512 fields, both compact.
    auto fresh = [](int n) {
        Args args{"HSET", "h"};
        for (const auto& pair : plain(n)) args.insert(args.end(), {pair.field, pair.value});
        return args;
    };
    auto build = [&](int n, int times) {
        const auto args = fresh(n);
        Fixture f;
        return best_ns([&] {
            for (int i = 0; i < times; ++i) {
                require(f.call(args) == number(n), "HSET of new fields");
                require(f.call({"DEL", "h"}) == number(1), "DEL");
            }
        }) / (double(times) * n);
    };
    shape("HSET of 512 new fields costs per field what HSET of 64 new fields costs", build(512, 10),
          build(64, 80), 2);

    // Repeated and mixed arguments keep their meaning on the path that looks nothing up.
    {
        Fixture f;
        bool ok = f.call({"HSET", "h", "a", "1", "b", "2", "a", "3", "c", "4", "b", "5"}) == number(3) &&
                  f.call({"HGETALL", "h"}) == "*6\r\n" + bulk("a") + bulk("3") + bulk("b") + bulk("5") +
                                                  bulk("c") + bulk("4");
        auto args = fresh(40);
        ok = ok && f.call(args) == number(40);
        args.insert(args.end(), {"f0003", "again", "new", "x", "f0003", "twice", "new", "y"});
        ok = ok && f.call(args) == number(1) && f.call({"HLEN", "h"}) == number(44) &&
             f.call({"HGET", "h", "f0003"}) == bulk("twice") && f.call({"HGET", "h", "new"}) == bulk("y") &&
             f.call({"HGET", "h", "f0039"}) == bulk(plain(40)[39].value);
        // 44 fields and 480 more, 12 of them already there: 512 fields, still compact; one more
        // field in the same kind of command converts, and nothing is lost on the way.
        Args more{"HSET", "h"};
        for (int i = 28; i < 508; ++i) more.insert(more.end(), {plain(508)[i].field, "v"});
        ok = ok && f.call(more) == number(468) && f.call({"HLEN", "h"}) == number(512) &&
             CollectionRef(f.lookup(Slice("h", 1))).encoding() == CollectionEncoding::Compact;
        ok = ok && f.call({"HSET", "h", "f0001", "one", "f9999", "two", "f0002", "three"}) == number(1) &&
             CollectionRef(f.lookup(Slice("h", 1))).encoding() != CollectionEncoding::Compact &&
             f.call({"HLEN", "h"}) == number(513) && f.call({"HGET", "h", "f0002"}) == bulk("three") &&
             f.call({"HGET", "h", "f9999"}) == bulk("two") && f.call({"HGET", "h", "a"}) == bulk("3");
        const auto* object = f.lookup(Slice("h", 1));
        ok = ok && kvobj_size(object) == kvobj_charged_size(object) &&
             kvobj_size(object) == f.store.object_bytes();
        results.check(ok, "HSET with several fields: repeated, replaced and new fields, conversion");
    }

    // A command may name a field that stands behind one it has just made longer or shorter, and
    // the hash moves and grows while the command runs: every field is still found where it is.
    {
        Fixture f;
        const bool ok =
            f.call({"HSET", "h", "a", "1", "b", "2", "c", "3"}) == number(3) &&
            f.call({"HSET", "h", "a", std::string(40, 'x'), "c", "x", "b", "", "d", "z", "a", "q", "c",
                    "cc"}) == number(1) &&
            f.call({"HGETALL", "h"}) == "*8\r\n" + bulk("a") + bulk("q") + bulk("b") + bulk("") +
                                            bulk("c") + bulk("cc") + bulk("d") + bulk("z");
        results.check(ok, "HSET with several fields: a field behind one that changed its length");
    }
    // The same against a model, for hashes that stay small, cross the 16 pairs up to which a
    // compact hash is walked, leave the object block, and convert to a field table.
    for (uint32_t universe : {6u, 30u, 200u, 700u}) {
        Fixture f;
        std::vector<ImagePair> model;
        std::map<std::string, size_t> where;
        uint64_t state = 0x9e3779b97f4a7c15ull * universe;
        auto next = [&](uint32_t bound) {
            state = state * 6364136223846793005ull + 1442695040888963407ull;
            return static_cast<uint32_t>((state >> 33) % bound);
        };
        bool ok = true;
        for (int command = 0; command < 120 && ok; ++command) {
            Args args{command % 7 == 3 ? "HMSET" : "HSET", "h"};
            const uint32_t count = 2 + next(universe < 50 ? 6 : 40);
            int64_t created = 0;
            for (uint32_t i = 0; i < count; ++i) {
                const std::string field = "u" + std::to_string(next(universe));
                const std::string value(next(60) == 0 ? 70 : next(30), char('a' + next(26)));
                args.insert(args.end(), {field, value});
                const auto [at, fresh] = where.emplace(field, model.size());
                if (fresh) {
                    model.push_back({field, value});
                    ++created;
                } else {
                    model[at->second].value = value;
                }
            }
            const auto reply = f.call(args);
            ok = reply == (args[0] == "HMSET" ? std::string("+OK\r\n") : number(created));
            std::string all = "*" + std::to_string(model.size() * 2) + "\r\n";
            for (const auto& pair : model) all += bulk(pair.field) + bulk(pair.value);
            ok = ok && f.call({"HGETALL", "h"}) == all;
            const auto* object = f.lookup(Slice("h", 1));
            ok = ok && kvobj_size(object) == kvobj_charged_size(object) &&
                 kvobj_size(object) == f.store.object_bytes();
        }
        results.check(ok, "HSET with several fields against a model, " + std::to_string(universe) +
                              " field names");
    }

    // One field of a compact hash: the hash is walked once, by the read that precedes the write.
    Fixture f;
    require(f.call(fresh(512)) == number(512), "seed");
    const std::string last = plain(512)[511].field;
    auto timed = [&](const Args& args, const std::string& want) {
        return best_ns([&] {
            for (int i = 0; i < 300; ++i) require(f.call(args) == want, "timed command");
        }) / 300;
    };
    const double get = timed({"HGET", "h", last}, bulk(std::string(12, char('a' + 511 % 26))));
    require(f.call({"HSET", "h", last, "000000000100"}) == number(0), "counter");
    const double set = timed({"HSET", "h", last, "000000000100"}, number(0));
    const double setnx = timed({"HSETNX", "h", last, "1"}, number(0));
    require(f.call({"HSET", "h", last, "100000000000"}) == number(0), "counter");
    const double incr = best_ns([&] {
        for (int i = 0; i < 300; ++i) (void)f.call({"HINCRBY", "h", last, "1"});
    }) / 300;
    const double missing = timed({"HGET", "h", "no-such-field"}, "$-1\r\n");
    shape("HSET of the last of 512 fields costs at most two lookups of it", set, get, 2);
    shape("HSETNX of the last of 512 fields costs at most two lookups of it", setnx, get, 2);
    shape("HINCRBY of the last of 512 fields costs at most two lookups of it", incr, get, 2);
    require(f.call({"HGET", "h", last}) == bulk(std::to_string(100000000000 + 7 * 300)), "HINCRBY sum");
    // A new field: one walk that finds nothing, then the append.
    const double add = best_ns([&] {
        for (int i = 0; i < 50; ++i) {
            require(f.call({"HDEL", "h", last}) == number(1), "HDEL");
            require(f.call({"HSETNX", "h", last, "1"}) == number(1), "HSETNX new");
        }
    }) / 50;
    shape("HDEL and HSETNX of the last of 512 fields cost at most four lookups", add, missing, 4);
}

// ---- finding 2: hash reads that must leave the hash as it stands ------------------------------

// False for a deadline table that has no walk over what is due (the base of this change): there
// every read walked every deadline.
template <class Table>
bool walk_due(const Table& table, int64_t now, std::map<std::string, int>& seen) {
    if constexpr (requires { table.for_each_due(now, [](Slice) {}); }) {
        table.for_each_due(now, [&](Slice field) { ++seen[std::string(field.p, field.n)]; });
        return true;
    } else {
        return false;
    }
}

// The walk over the due deadlines visits each of them once and nothing else, whatever the shape
// of the heap.
void check_due_walk() {
    bool ok = true;
    uint64_t state = 12345;
    auto next = [&](uint32_t bound) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<uint32_t>((state >> 33) % bound);
    };
    for (uint32_t size : {0u, 1u, 2u, 3u, 7u, 8u, 100u, 1000u}) {
        for (int round = 0; round < 30 && ok; ++round) {
            HashFieldTtl deadlines;
            std::map<std::string, int64_t> model;
            for (uint32_t i = 0; i < size; ++i) {
                const std::string field = "f" + std::to_string(i);
                model[field] = 1 + next(round % 3 ? 1000 : 4);
                require(deadlines.set(Slice(field), model[field]), "deadline");
            }
            // Some deadlines move and some go, as HEXPIRE and HPERSIST make them.
            for (uint32_t i = 0; i < size / 3; ++i) {
                const std::string field = "f" + std::to_string(next(size));
                if (next(2)) {
                    model[field] = 1 + next(1000);
                    require(deadlines.set(Slice(field), model[field]), "deadline");
                } else if (model.erase(field)) {
                    require(deadlines.erase(Slice(field)), "erase");
                }
            }
            for (int64_t now : {int64_t{0}, int64_t{1}, int64_t{2}, int64_t{500}, int64_t{1000}}) {
                std::map<std::string, int> seen;
                ok = ok && walk_due(deadlines, now, seen);
                size_t due = 0;
                for (const auto& [field, at] : model) {
                    due += at <= now;
                    ok = ok && seen[field] == (at <= now);
                }
                ok = ok && seen.size() >= due;
            }
        }
    }
    results.check(ok, "the walk over due field deadlines visits each once and no other");
}

// A read during a snapshot capture may not remove a lapsed field: the frozen table still has to
// write the value as it was. It is answered from the stored hash, lapsed fields hidden. Every
// reader is compared with what the same hash answers once the lapsed fields are gone.
void check_views(const std::string& name, int fields, int lapsing, TypeLimits limits = {}) {
    Fixture f(limits);
    Args build{"HSET", "h"};
    for (const auto& pair : plain(fields)) build.insert(build.end(), {pair.field, pair.value});
    require(f.call(build) == number(fields), "seed hash");
    Args keep{"HPEXPIREAT", "h", "900000", "FIELDS", std::to_string(fields - lapsing)};
    Args lapse{"HPEXPIREAT", "h", "2000", "FIELDS", std::to_string(lapsing)};
    std::vector<std::string> live;
    for (int i = 0; i < fields; ++i) {
        // Lapsing fields are spread over the hash: first, last and in between.
        const bool lapses = lapsing && (i * lapsing / fields != (i + 1) * lapsing / fields);
        (lapses ? lapse : keep).push_back(plain(fields)[i].field);
        if (!lapses) live.push_back(plain(fields)[i].field);
    }
    require(int(lapse.size()) - 5 == lapsing, "spread");
    if (lapsing < fields) require(f.call(keep).size() > 4, "deadlines kept");
    if (lapsing) require(f.call(lapse).size() > 4, "deadlines lapsing");
    f.capture();
    f.sh.set_cached_now_ms(5000);
    f.store.set_cached_now_ms(5000);

    std::map<std::string, std::string> replies;
    const std::string first = plain(fields)[0].field, last = plain(fields)[fields - 1].field;
    const std::vector<Args> commands{
        {"HLEN", "h"}, {"HGET", "h", first}, {"HGET", "h", last}, {"HGET", "h", "nothing"},
        {"HMGET", "h", first, "nothing", last}, {"HEXISTS", "h", first}, {"HEXISTS", "h", last},
        {"HSTRLEN", "h", first}, {"HSTRLEN", "h", last}, {"HKEYS", "h"}, {"HVALS", "h"},
        {"HGETALL", "h"}, {"HRANDFIELD", "h", std::to_string(fields + 5)},
        {"HRANDFIELD", "h", std::to_string(fields + 5), "WITHVALUES"}, {"HRANDFIELD", "h", "0"},
        {"HSCAN", "h", "0", "COUNT", "100000"}, {"HSCAN", "h", "0", "COUNT", "100000", "NOVALUES"},
        {"HSCAN", "h", "0", "COUNT", "100000", "MATCH", "*1"}, {"HSCAN", "h", "0", "BOGUS"}};
    auto text = [](const Args& args) {
        std::string out;
        for (const auto& arg : args) out += arg + " ";
        return out;
    };
    auto fields_of = [&](const std::string& reply) {
        std::vector<std::string> out;
        for (size_t at = reply.find("$"); at != std::string::npos; at = reply.find("$", at + 1)) {
            const size_t end = reply.find("\r\n", at);
            const size_t n = std::stoul(reply.substr(at + 1, end - at - 1));
            out.push_back(reply.substr(end + 2, n));
            at = end + 1 + n;
        }
        return out;
    };
    // Removing a field from a field table moves the last row into its place, so the order of
    // a whole-hash reply is compared only for the compact form; a table's elements are compared
    // as a set, together with their number.
    const bool ordered =
        CollectionRef(f.lookup(Slice("h", 1))).encoding() == CollectionEncoding::Compact;
    auto reading = [&](const Args& command) {
        const auto reply = f.call(command);
        if (ordered) return reply;
        auto parts = fields_of(reply);
        std::sort(parts.begin(), parts.end());
        std::string out = std::to_string(parts.size()) + ":";
        for (const auto& part : parts) out += part + ",";
        return parts.empty() ? reply : out;
    };
    for (const auto& command : commands) replies[text(command)] = reading(command);
    // Picks: every one a live field, as many as asked, and different where they must be.
    bool picks = true;
    auto all_live = [&](const std::vector<std::string>& got) {
        return std::all_of(got.begin(), got.end(), [&](const std::string& field) {
            return std::find(live.begin(), live.end(), field) != live.end();
        });
    };
    if (live.empty()) {
        picks = f.call({"HRANDFIELD", "h"}) == "$-1\r\n" && f.call({"HRANDFIELD", "h", "-5"}) == "*0\r\n" &&
                f.call({"HRANDFIELD", "h", "3"}) == "*0\r\n";
    } else {
        for (int round = 0; round < 20 && picks; ++round) {
            const auto one = fields_of(f.call({"HRANDFIELD", "h"}));
            const auto many = fields_of(f.call({"HRANDFIELD", "h", "-40"}));
            const int some = std::max<int>(1, live.size() / 2);
            auto distinct = fields_of(f.call({"HRANDFIELD", "h", std::to_string(some)}));
            picks = one.size() == 1 && all_live(one) && many.size() == 40 && all_live(many) &&
                    int(distinct.size()) == some && all_live(distinct);
            std::sort(distinct.begin(), distinct.end());
            picks = picks && std::adjacent_find(distinct.begin(), distinct.end()) == distinct.end();
        }
    }
    const bool stored = CollectionRef(f.lookup(Slice("h", 1))).entries() == uint32_t(fields);
    f.store.snapshot_cancel();
    // The capture is over: the next access removes what lapsed, and every reader must answer
    // as it did from the view.
    bool same = true;
    std::string differs;
    if (live.empty()) {
        require(f.call({"HLEN", "h"}) == number(0) && !f.lookup(Slice("h", 1)), "key gone");
    }
    for (const auto& command : commands) {
        const auto now = reading(command);
        if (now != replies[text(command)]) {
            same = false;
            differs += text(command) + "| ";
        }
    }
    results.check(stored && picks && same, name + (differs.empty() ? "" : " [differs: " + differs + "]"));
}

void check_reply_only_reads() {
    check_due_walk();
    TypeLimits table;
    table.hash = {0, 64};
    for (const auto& [form, limits] : {std::pair<std::string, TypeLimits>{"compact", TypeLimits{}},
                                       std::pair<std::string, TypeLimits>{"table", table}}) {
        check_views(form + " hash of 40 fields, none lapsed, read during a capture", 40, 0, limits);
        check_views(form + " hash of 40 fields, 1 lapsed, read during a capture", 40, 1, limits);
        check_views(form + " hash of 40 fields, 13 lapsed, read during a capture", 40, 13, limits);
        check_views(form + " hash of 40 fields, 39 lapsed, read during a capture", 40, 39, limits);
        check_views(form + " hash of 40 fields, all lapsed, read during a capture", 40, 40, limits);
        check_views(form + " hash of 1 field, lapsed, read during a capture", 1, 1, limits);
    }
    check_views("table hash of 3000 fields, 700 lapsed, read during a capture", 3000, 700, table);
    check_views("hash of 3000 fields under the usual limits, 700 lapsed, read during a capture",
                3000, 700);

    // Shape: a read of one field does not look at the deadlines of the others. It walked all of
    // them (116 us for an HGET beside 100,000 deadlines).
    Fixture f;
    const int n = 20000;
    Args build{"HSET", "h"}, deadlines{"HPEXPIREAT", "h", "900000", "FIELDS", std::to_string(n)};
    for (int i = 0; i < n; ++i) {
        build.insert(build.end(), {"f" + std::to_string(i), "v"});
        deadlines.push_back("f" + std::to_string(i));
    }
    require(f.call(build) == number(n) && f.call(deadlines).size() > 4, "seed deadlines");
    auto timed = [&](const Args& args) {
        return best_ns([&] {
            for (int i = 0; i < 200; ++i) (void)f.call(args);
        }) / 200;
    };
    const double plain_get = timed({"HGET", "h", "f7"}), plain_len = timed({"HLEN", "h"});
    f.capture();
    const double view_get = timed({"HGET", "h", "f7"}), view_len = timed({"HLEN", "h"});
    shape("HGET beside 20,000 field deadlines during a capture costs at most 20 HGETs outside one",
          view_get, plain_get, 20);
    shape("HLEN beside 20,000 field deadlines, none due, during a capture costs at most 20 HLENs",
          view_len, plain_len, 20);
}

// ---- finding 3: a table grows, shrinks and is rebuilt in bounded steps ---------------------------

#if __has_include("src/store/stepped_table.h")
// A table of numbers that counts what each write makes it look at.
struct Counted {
    using Slot = uint64_t;
    static inline uint32_t moves = 0;
    static bool free(const Slot& slot) { return !slot; }
    static bool live(const Slot& slot) { return slot > 1; }
    static uint64_t home(const Slot& slot) { return mix64(slot); }
    static void bury(Slot& slot) { slot = 1; }
    static void clear(Slot& slot) { slot = 0; }
    static void move(Slot& to, Slot& from) { to = from; ++moves; }
};
struct Numbers {
    SteppedTable<Counted> table;
    std::map<uint64_t, uint32_t> model;  // number -> its slot's name
    uint32_t most_moves = 0;
    bool ok = true;
    auto moved() {
        return [this](uint64_t& slot, uint32_t name) { model[slot] = name; };
    }
    void account() {
        most_moves = std::max(most_moves, Counted::moves);
        ok = ok && table.size() == model.size();
    }
    void add(uint64_t number) {
        Counted::moves = 0;
        const uint32_t name = table.find(mix64(number), [&](uint64_t slot) { return slot == number; });
        ok = ok && (name == table.npos) == !model.count(number);
        if (name != table.npos) return;
        SteppedTable<Counted>::Growth growth;
        require(table.prepare(1, growth), "room");
        // The last change has ended when the next one falls due: installing never has to finish it.
        ok = ok && !(growth && table.changing());
        table.install(growth, moved());
        const uint32_t at = table.take(mix64(number), moved());
        table[at] = number;
        model[number] = at;
        account();
    }
    void drop(uint64_t number) {
        Counted::moves = 0;
        const auto it = model.find(number);
        const uint32_t name = table.find(mix64(number), [&](uint64_t slot) { return slot == number; });
        ok = ok && (it == model.end() ? name == table.npos : name == it->second);
        if (name == table.npos) return;
        model.erase(it);
        table.remove(name, moved());
        account();
    }
};

void check_rule() {
    // The numbers of the rule: a change leaves the new table at most half full, and above the mark
    // at which it would be left again, so both kinds of write have room to empty the old one.
    bool sizes = true;
    for (uint64_t live = 1; live < 3000000; live += 1 + live / 97) {
        const uint32_t capacity = table_rule::size_for(live, live);
        sizes = sizes && std::has_single_bit(capacity) && 2 * live <= capacity &&
                (capacity == table_rule::kMinCapacity || 4 * live > capacity) &&
                live > table_rule::sparse(capacity) && live < table_rule::limit(capacity);
    }
    results.check(sizes && !table_rule::size_for(1, uint64_t{1} << 40), "table sizes leave room to both sides");

    // Any mix of insertions and removals, among them the ones that hurt: only growth, only
    // removal, one in one out at every fill (tombstones), and turning round in the middle of a
    // change.
    uint64_t state = 31337;
    auto next = [&](uint64_t bound) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return (state >> 20) % bound;
    };
    uint32_t most = 0;
    bool ok = true, compact = true;
    uint64_t fresh_number = 2;
    for (int round = 0; round < 60; ++round) {
        Numbers n;
        std::vector<uint64_t> in;
        auto add = [&] {
            in.push_back(fresh_number++);
            n.add(in.back());
        };
        auto drop = [&](size_t i) {
            std::swap(in[i], in.back());
            n.drop(in.back());
            in.pop_back();
        };
        for (int phase = 0; phase < 12; ++phase) {
            const int kind = round < 2 ? phase % 2 : int(next(4));  // the first rounds: up and down again
            const uint64_t writes = round < 2 ? 40000 : 1 + next(4000);
            for (uint64_t i = 0; i < writes; ++i) {
                if (kind == 0) add();
                else if (kind == 1) { if (in.size() > 1) drop(next(in.size())); }
                else if (kind == 2) { add(); drop(next(in.size())); }
                else if (next(2)) add();
                else if (in.size() > 1) drop(next(in.size()));
                // Slots per member: at most the sparse mark's inverse in the front table, plus
                // the one before it, which was at most four times the size of its successor.
                if (!in.empty())
                    compact = compact && n.table.places() <= std::max<uint64_t>(48, 18 * in.size());
            }
            uint64_t seen = 0;
            n.table.for_each([&](uint64_t slot, uint32_t name) {
                ++seen;
                n.ok = n.ok && n.model.count(slot) && n.model[slot] == name && n.table[name] == slot;
            });
            uint64_t places = 0;
            for (uint32_t place = 0; place < n.table.places(); ++place)
                places += n.table.live_at(n.table.name_of(place));
            n.ok = n.ok && seen == n.model.size() && places == seen;
        }
        ok = ok && n.ok;
        most = std::max(most, n.most_moves);
    }
    char text[160];
    results.check(ok, "the shared table against a model: every number found where it was moved to, "
                      "no change started before the last one ended");
    std::snprintf(text, sizeof text, "a write moves at most 16 members, whatever came before it (most seen %u)", most);
    results.check(most && most <= 16, text);
    results.check(compact, "a table never keeps more than 18 slots per member it still has");

    // An array in segments: what it holds never moves, and it gives back what it does not need.
    SegmentedArray<uint32_t> array;
    bool array_ok = true;
    std::vector<uint32_t*> where;
    for (uint32_t i = 0; i < 100000; ++i) {
        require(array.reserve(i + 1), "segment");
        array[i] = i * 7;
        where.push_back(&array[i]);
    }
    for (uint32_t i = 0; i < 100000; ++i) array_ok = array_ok && array[i] == i * 7 && where[i] == &array[i];
    const auto full = array.bytes();
    array.fit(100);
    for (uint32_t i = 0; i < 100; ++i) array_ok = array_ok && array[i] == i * 7 && where[i] == &array[i];
    results.check(array_ok && full >= 400000 && full <= 1100000 && array.bytes() < 1500,
                  "a segmented array grows without moving an element and gives room back");
}
#else
void check_rule() { results.check(false, "there is one table for all collections (src/store/stepped_table.h)"); }
#endif

// ---- the set table ---------------------------------------------------------------------------

// Whether members are being moved from one table to another; the base commit never was.
template <class Table>
bool set_changing(const Table& table) {
    if constexpr (requires { table.changing(); })
        return table.changing();
    else
        return false;
}
auto set_insert(SetMemberTable& table, Slice member) {
    return table.insert(member, FlatStore::hash_key(member));
}
uint32_t set_find(const SetMemberTable& table, Slice member) {
    return table.find(member, FlatStore::hash_key(member));
}
bool set_erase(SetMemberTable& table, Slice member) {
    uint32_t bytes = 0;
    return table.erase(member, FlatStore::hash_key(member), bytes);
}

std::string member_name(uint32_t i) {
    // Short names stay inside the row; every seventh is long enough to need a block of its own.
    return i % 7 == 3 ? "member-with-a-long-name-" + std::to_string(i) : "m" + std::to_string(i);
}

// Every member of the model is in the table, at a dense index, and nothing else is.
bool same_members(const SetMemberTable& table, const std::map<std::string, int>& model) {
    if (table.size() != model.size()) return false;
    std::map<std::string, int> seen;
    for (uint32_t i = 0; i < table.size(); ++i) {
        const uint32_t slot = table.slot_for_dense(i);
        if (slot == SetMemberTable::npos || !table.live_at(slot)) return false;
        const Slice member = table.value_at(slot);
        ++seen[std::string(member.p, member.n)];
    }
    if (seen.size() != model.size()) return false;
    for (const auto& [name, count] : model)
        if (seen[name] != 1 || set_find(table, Slice(name)) == SetMemberTable::npos) return false;
    return true;
}

// One whole SSCAN traversal: every member at least once.
bool scan_covers(const SetMemberTable& table, const std::map<std::string, int>& model, uint64_t count) {
    std::map<std::string, int> seen;
    uint64_t cursor = 0;
    for (uint64_t calls = 0; calls < 100000000; ++calls) {
        std::vector<uint32_t> slots;
        cursor = table.scan(cursor, count, slots);
        for (uint32_t slot : slots) {
            const Slice member = table.value_at(slot);
            ++seen[std::string(member.p, member.n)];
        }
        if (!cursor) break;
    }
    if (cursor) return false;
    for (const auto& [name, at] : seen)
        if (!model.count(name)) return false;
    return seen.size() == model.size();
}

void check_set_table() {
    // Against a model: grow through several sizes of the index, shrink back, grow again, with
    // removals from every place and scans in every state.
    {
        SetMemberTable table;
        std::map<std::string, int> model;
        uint64_t state = 99;
        auto next = [&](uint32_t bound) {
            state = state * 6364136223846793005ull + 1442695040888963407ull;
            return static_cast<uint32_t>((state >> 33) % bound);
        };
        bool ok = true, moved_in_steps = false, shrank = false;
        uint32_t widest = 0;
        auto step = [&](bool adding, uint32_t universe) {
            const std::string name = member_name(next(universe));
            if (adding) {
                const auto result = set_insert(table, Slice(name));
                const bool fresh = model.emplace(name, 1).second;
                ok = ok && result == (fresh ? SetMemberTable::InsertResult::Inserted
                                            : SetMemberTable::InsertResult::Exists);
            } else if (next(4) == 0 && table.size()) {
                // A removal by place, as SPOP makes it.
                const uint32_t slot = table.random_slot(next(1u << 30));
                const Slice member = table.value_at(slot);
                const std::string gone(member.p, member.n);
                uint32_t bytes = 0;
                ok = ok && table.erase_at(slot, bytes) && bytes == gone.size() && model.erase(gone) == 1;
            } else {
                ok = ok && set_erase(table, Slice(name)) == (model.erase(name) == 1);
            }
            moved_in_steps |= set_changing(table);
        };
        const struct { int steps, adds_in_8; uint32_t universe; } phases[] = {
            {6000, 7, 5000}, {9000, 1, 5000}, {3000, 4, 300}, {20000, 7, 30000}, {40000, 1, 30000},
            {400, 8, 40}, {400, 0, 40}};
        for (const auto& phase : phases) {
            for (int i = 0; i < phase.steps && ok; ++i) {
                step(int(next(8)) < phase.adds_in_8, phase.universe);
                if (i % 97 == 0) ok = ok && same_members(table, model);
                widest = std::max(widest, table.slot_count());
                shrank |= table.slot_count() < widest;
            }
            ok = ok && same_members(table, model) && scan_covers(table, model, 1) &&
                 scan_covers(table, model, 10) && scan_covers(table, model, 100000);
        }
        results.check(ok, "set table against a model through growth, shrinking and removals");
        results.check(moved_in_steps && shrank,
                      "the set table changes in steps and takes a smaller one when it empties");
    }
    // A reader that goes on in slices holds a version and asks for it by position. Whatever the
    // table does in between, it reads the members that were there when it came.
    {
        bool ok = true;
        uint64_t state = 4711;
        auto next = [&](uint32_t bound) {
            state = state * 6364136223846793005ull + 1442695040888963407ull;
            return static_cast<uint32_t>((state >> 33) % bound);
        };
        for (const auto& [start, adds_in_8] : {std::pair{3000u, 7u}, {3000u, 1u}, {60000u, 0u}, {90u, 7u}}) {
            SetMemberTable table;
            for (uint32_t i = 0; i < start; ++i) set_insert(table, Slice(member_name(i)));
            auto text = [](Slice member) { return std::string(member.p, member.n); };
            std::vector<std::string> then;
            for (uint32_t i = 0; i < table.size(); ++i) then.push_back(text(table.value_at(table.slot_for_dense(i))));
            const auto version = table.pin();
            const uint32_t tables = table.generation();
            for (uint32_t i = 0; i < 2 * start + 20000 && table.size() > 1; ++i) {
                const std::string name = member_name(next(2 * start + 20000));
                if (next(8) < adds_in_8) set_insert(table, Slice(name));
                else if (next(2)) set_erase(table, Slice(name));
                else if (uint32_t bytes; table.size() > 1) table.erase_at(table.random_slot(next(1u << 30)), bytes);
            }
            ok = ok && table.generation() != tables;
            for (uint32_t i = 0; i < then.size() && ok; ++i) {
                const std::string* saved = version->lookup(i);
                ok = then[i] == (saved ? *saved : text(table.value_at(table.slot_for_dense(i))));
            }
        }
        results.check(ok, "a paused reader's members and their positions stay across changes of table");
    }
    // A member that is there for the whole of a traversal is reported, whatever the table does
    // between two calls: grow, shrink, or move its members about.
    {
        bool ok = true;
        for (int round = 0; round < 6 && ok; ++round) {
            SetMemberTable table;
            std::map<std::string, int> stable, seen;
            for (uint32_t i = 0; i < 3000; ++i) {
                const std::string name = "stable" + std::to_string(i);
                stable.emplace(name, 1);
                require(set_insert(table, Slice(name)) == SetMemberTable::InsertResult::Inserted, "stable");
            }
            uint32_t others = 0;
            if (round % 2)  // start large, so that the traversal sees the table shrink
                for (; others < 60000; ++others)
                    require(set_insert(table, Slice("other" + std::to_string(others))) ==
                                SetMemberTable::InsertResult::Inserted, "other");
            uint64_t cursor = 0;
            uint32_t calls = 0;
            do {
                std::vector<uint32_t> slots;
                cursor = table.scan(cursor, 5 + round * 40, slots);
                for (uint32_t slot : slots) {
                    const Slice member = table.value_at(slot);
                    ++seen[std::string(member.p, member.n)];
                }
                for (int k = 0; k < 40 + round * 100; ++k) {
                    if (round % 2) {
                        if (others) set_erase(table, Slice("other" + std::to_string(--others)));
                    } else {
                        set_insert(table, Slice("other" + std::to_string(others++)));
                    }
                }
            } while (cursor && ++calls < 10000000);
            for (const auto& [name, at] : stable) ok = ok && seen.count(name);
            ok = ok && !cursor;
        }
        results.check(ok, "a traversal reports every member that was there throughout, across changes of table");
    }
    // Shape, by count and not by clock. A table of 734,003 members that must grow is not moved
    // in the insertion that finds it full: each later insertion moves the members of two or three
    // slots, so it is still moving when 800,000 are in. It was moved whole (121 ms).
    {
        SetMemberTable table;
        uint32_t i = 0;
        bool whole = false;
        uint32_t steps = 0, at = 0;
        for (; i < 800000; ++i) {
            const uint32_t before = table.slot_count();
            require(set_insert(table, Slice(member_name(i))) == SetMemberTable::InsertResult::Inserted, "grow");
            const uint32_t after = table.slot_count();
            if (after != before && before >= 100000) {
                // The insertion that found the index full. Count how long the move lasts.
                at = i;
                whole = !set_changing(table);  // moved in one go
                for (; set_changing(table) && i + 1 < 800000; ++steps)
                    require(set_insert(table, Slice(member_name(++i))) == SetMemberTable::InsertResult::Inserted, "grow on");
            }
        }
        char text[160];
        std::snprintf(text, sizeof text,
                      "growing past %u members moves them over %u later insertions, not in one", at, steps);
        results.check(!whole && steps >= at / 16 && steps <= at, text);

        // And the same table, emptied to ten members, is the size of ten members.
        const uint64_t full = table.allocation_bytes();
        for (uint32_t k = 10; k < 800000; ++k) require(set_erase(table, Slice(member_name(k))), "empty");
        std::map<std::string, int> ten;
        for (uint32_t k = 0; k < 10; ++k) ten.emplace(member_name(k), 1);
        SetMemberTable fresh;
        for (uint32_t k = 0; k < 10; ++k) set_insert(fresh, Slice(member_name(k)));
        std::snprintf(text, sizeof text,
                      "a set table emptied from 800,000 to 10 members holds %lu bytes (%lu when full, %lu built fresh)",
                      table.allocation_bytes(), full, fresh.allocation_bytes());
        results.check(same_members(table, ten) && scan_covers(table, ten, 10) &&
                          table.allocation_bytes() <= 8 * fresh.allocation_bytes(), text);
    }
}

// The same through the commands, with and without a memory limit (the limit sends every SADD
// through the path that asks before it grows).
void check_set_commands() {
    for (bool finite : {false, true}) {
        Fixture f;
        if (finite)
            require(f.store.configure_maxmemory(true, SIZE_MAX, MaxmemoryPolicy::NoEviction, 1), "maxmemory");
        std::map<std::string, int> model;
        uint64_t state = 7 + finite;
        auto next = [&](uint32_t bound) {
            state = state * 6364136223846793005ull + 1442695040888963407ull;
            return static_cast<uint32_t>((state >> 33) % bound);
        };
        bool ok = true;
        auto bulks = [](const std::string& reply) {
            std::vector<std::string> out;
            for (size_t at = reply.find("$"); at != std::string::npos; at = reply.find("$", at + 1)) {
                const size_t end = reply.find("\r\n", at);
                const size_t n = std::stoul(reply.substr(at + 1, end - at - 1));
                out.push_back(reply.substr(end + 2, n));
                at = end + 1 + n;
            }
            return out;
        };
        auto check_all = [&] {
            auto members = bulks(f.call({"SMEMBERS", "s"}));
            std::sort(members.begin(), members.end());
            std::vector<std::string> want;
            for (const auto& [name, at] : model) want.push_back(name);
            ok = ok && members == want && f.call({"SCARD", "s"}) == number(model.size());
            if (const auto* object = f.lookup(Slice("s", 1)))
                ok = ok && kvobj_size(object) == kvobj_charged_size(object) &&
                     kvobj_size(object) == f.store.object_bytes();
            else
                ok = ok && model.empty();
        };
        const struct { int steps, adds_in_8; uint32_t universe; } phases[] = {
            {700, 7, 4000}, {1200, 1, 4000}, {900, 7, 20000}, {2500, 1, 20000}};
        for (const auto& phase : phases) {
            for (int i = 0; i < phase.steps && ok; ++i) {
                const bool adding = int(next(8)) < phase.adds_in_8;
                Args args{adding ? "SADD" : "SREM", "s"};
                int64_t changed = 0;
                std::map<std::string, int> named;
                for (uint32_t k = 0, n = 1 + next(12); k < n; ++k) {
                    const std::string name = member_name(next(phase.universe));
                    args.push_back(name);
                    if (!named.emplace(name, 1).second) continue;
                    changed += adding ? model.emplace(name, 1).second : model.erase(name);
                }
                ok = ok && f.call(args) == number(changed);
                if (i % 11 == 0 && !model.empty()) {
                    const std::string probe = member_name(next(phase.universe));
                    ok = ok && f.call({"SISMEMBER", "s", probe}) == number(model.count(probe));
                    const auto one = bulks(f.call({"SRANDMEMBER", "s"}));
                    ok = ok && one.size() == 1 && model.count(one[0]);
                    const auto some = bulks(f.call({"SRANDMEMBER", "s", "5"}));
                    ok = ok && some.size() == std::min<size_t>(5, model.size());
                    for (const auto& name : some) ok = ok && model.count(name);
                    const auto popped = bulks(f.call({"SPOP", "s"}));
                    ok = ok && popped.size() == 1 && model.erase(popped[0]) == 1;
                }
                if (i % 53 == 0) check_all();
            }
            check_all();
            // A traversal with SSCAN, as a client makes it.
            std::map<std::string, int> seen;
            std::string cursor = "0";
            for (int calls = 0; calls < 1000000; ++calls) {
                const auto parts = bulks(f.call({"SSCAN", "s", cursor, "COUNT", "37"}));
                if (parts.empty()) break;
                cursor = parts[0];
                for (size_t k = 1; k < parts.size(); ++k) ++seen[parts[k]];
                if (cursor == "0") break;
            }
            ok = ok && cursor == "0" && seen.size() == model.size();
        }
        results.check(ok, std::string("set commands against a model through growth and shrinking") +
                              (finite ? ", with a memory limit" : ""));
    }
    // Shape: SMEMBERS of a set that once had 60,000 members costs what its 10 members cost.
    Args few{"SADD", "few"}, big{"SADD", "s"}, drop{"SREM", "s"};
    for (uint32_t i = 0; i < 60000; ++i) {
        big.push_back(member_name(i));
        if (i < 10) few.push_back(member_name(i));
        else drop.push_back(member_name(i));
    }
    TypeLimits table;
    table.set = {0, 64};
    table.set_intset_max_entries = 0;
    Fixture g(table);
    require(g.call(few) == number(10) && g.call(big) == number(60000) && g.call(drop) == number(59990),
            "seed sets");
    require(CollectionRef(g.lookup(Slice("few", 3))).encoding() == CollectionEncoding::Hashtable &&
            CollectionRef(g.lookup(Slice("s", 1))).encoding() == CollectionEncoding::Hashtable, "tables");
    auto timed = [&](const Args& args) {
        return best_ns([&] {
            for (int i = 0; i < 100; ++i) (void)g.call(args);
        }) / 100;
    };
    shape("SMEMBERS of a set emptied from 60,000 to 10 members costs at most 3 times that of a set of 10",
          timed({"SMEMBERS", "s"}), timed({"SMEMBERS", "few"}), 3);
    char text[160];
    const auto emptied = kvobj_size(g.lookup(Slice("s", 1))), small = kvobj_size(g.lookup(Slice("few", 3)));
    std::snprintf(text, sizeof text, "that set holds %zu bytes, a set of 10 members %zu", emptied, small);
    results.check(emptied <= 6 * small, text);
}
}  // namespace

namespace {
std::vector<std::string> bulks_of(const std::string& reply) {
    std::vector<std::string> out;
    for (size_t at = reply.find("$"); at != std::string::npos; at = reply.find("$", at + 1)) {
        const size_t end = reply.find("\r\n", at);
        const size_t n = std::stoul(reply.substr(at + 1, end - at - 1));
        out.push_back(reply.substr(end + 2, n));
        at = end + 1 + n;
    }
    return out;
}

// One kind of collection: how to put, drop and read a member with a value, and to walk it.
struct Family {
    std::string name;
    std::function<Args(const std::vector<std::pair<std::string, std::string>>&)> put;
    std::function<Args(const std::vector<std::string>&)> drop;
    Args all;
    std::string scan, one, count;
    bool values;
};

// The rule for every table of a collection, seen from outside: after growing to 100,000 members one
// command at a time and losing all but ten, a collection is about as large as one that only
// ever had ten. And its contents stay right through all changes of table, with and without a
// memory limit (the limit sends every write through the path that asks before it grows).
void check_families() {
    auto pairs = [](const char* command, bool value_first) {
        return [=](const std::vector<std::pair<std::string, std::string>>& in) {
            Args args{command, "k"};
            for (const auto& [member, value] : in)
                args.insert(args.end(), {value_first ? value : member, value_first ? member : value});
            return args;
        };
    };
    auto names = [](const char* command) {
        return [=](const std::vector<std::string>& in) {
            Args args{command, "k"};
            args.insert(args.end(), in.begin(), in.end());
            return args;
        };
    };
    const std::vector<Family> families{
        {"hash", pairs("HSET", false), names("HDEL"), {"HGETALL", "k"}, "HSCAN", "HGET", "HLEN", true},
        {"sorted set", pairs("ZADD", true), names("ZREM"), {"ZRANGE", "k", "0", "-1", "WITHSCORES"}, "ZSCAN", "ZSCORE", "ZCARD", true},
        {"set", [](const std::vector<std::pair<std::string, std::string>>& in) {
             Args args{"SADD", "k"};
             for (const auto& [member, value] : in) args.push_back(member);
             return args;
         }, names("SREM"), {"SMEMBERS", "k"}, "SSCAN", "", "SCARD", false},
        {"field deadlines", [](const std::vector<std::pair<std::string, std::string>>& in) {
             Args args{"HPEXPIREAT", "k", "900000", "FIELDS", std::to_string(in.size())};
             for (const auto& [member, value] : in) args.push_back(member);
             return args;
         }, [](const std::vector<std::string>& in) {
             Args args{"HPERSIST", "k", "FIELDS", std::to_string(in.size())};
             args.insert(args.end(), in.begin(), in.end());
             return args;
         }, {}, "", "", "", false}};
    for (const auto& family : families) {
        const bool deadlines = family.all.empty();
        const uint32_t n = 100000;
        Fixture f, g;
        size_t under = 0;
        if (deadlines) {
            for (auto* fixture : {&f, &g}) {
                Args args{"HSET", "k"};
                for (uint32_t i = 0; i < n; ++i) args.insert(args.end(), {member_name(i), "v"});
                require(fixture->call(args) == number(n), "fields");
            }
            under = kvobj_size(f.lookup(Slice("k", 1)));
        }
        double worst = 0, total = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const Args args = family.put({{member_name(i), std::to_string(i)}});
            const auto start = std::chrono::steady_clock::now();
            const auto reply = f.call(args);
            const std::chrono::duration<double, std::nano> took = std::chrono::steady_clock::now() - start;
            require(reply == (deadlines ? "*1\r\n" : "") + number(1), "put one");
            total += took.count();
            if (i > n / 4) worst = std::max(worst, took.count());
        }
        const size_t full = kvobj_size(f.lookup(Slice("k", 1))) - under;
        std::vector<std::string> gone;
        for (uint32_t i = 10; i < n; ++i) {
            gone.push_back(member_name(i));
            if (gone.size() == 100 || i + 1 == n) {
                (void)f.call(family.drop(gone));
                gone.clear();
            }
        }
        std::vector<std::pair<std::string, std::string>> ten;
        for (uint32_t i = 0; i < 10; ++i) ten.push_back({member_name(i), std::to_string(i)});
        // The same ten in an expanded collection of their own: a member of 65 bytes makes it one.
        if (!deadlines) (void)g.call(family.put({{std::string(65, 'x'), "1"}}));
        (void)g.call(family.put(ten));
        const size_t left = kvobj_size(f.lookup(Slice("k", 1))) - under,
                     fresh = kvobj_size(g.lookup(Slice("k", 1))) - under;
        char text[220];
        std::snprintf(text, sizeof text, "%s: with ten of 100,000 left it holds %zu bytes (%zu when full, %zu for ten of its own)",
                      family.name.c_str(), left, full, fresh);
        results.check(left <= 4 * fresh + 1024, text);
        std::printf("     %s: mean write %.0f ns, longest %.0f ns\n", family.name.c_str(), total / n, worst);
        // Writes that stop in the middle of a change leave two tables. The owner's maintenance
        // empties the old one, as it does for the keyspace, and then has nothing left to do.
        {
            Fixture h;
            if (deadlines) {
                Args args{"HSET", "k"};
                for (uint32_t i = 0; i < n; ++i) args.insert(args.end(), {member_name(i), "v"});
                require(h.call(args) == number(n), "fields");
            }
            constexpr uint32_t members = 92000;
            constexpr auto capacity = std::bit_floor(table_rule::size_for(0, members) - 1);
            constexpr auto stride = table_rule::kSlotsPerWrite;
            constexpr auto sweep = (capacity + stride - 1) / stride;
            static_assert(members > table_rule::limit(capacity));
            for (uint32_t i = 0; i < members; ++i) (void)h.call(family.put({{member_name(i), std::to_string(i)}}));
            const KvObj* object = h.lookup(Slice("k", 1));
            const size_t before = kvobj_size(object);
            bool due = h.store.next_expiry_ms() == 0;
            // Not while a snapshot is captured: it may have written a part of this value.
            (void)h.capture();
            due = due && !h.store.active_expire(1) && kvobj_size(h.lookup(Slice("k", 1))) == before;
            h.store.snapshot_cancel();
            // Cancellation also leaves the keyspace to merge and shrink.
            // With zero TTL budget that work goes first. Each call must
            // advance its cursor, finish the table or start a smaller one.
            unsigned primary = 0;
            while (h.store.rehashing()) {
                const auto old = h.store.rehash_progress();
                require(h.store.active_expire(0) == 1, "primary work after capture");
                const auto next = h.store.rehash_progress();
                require(!next.old_capacity || next.cursor > old.cursor ||
                            next.current_capacity < old.current_capacity, "primary migration advances");
                ++primary;
            }
            require(h.store.collections_changing(), "collection still due after primary migration");
            uint64_t turns = 0;
            while (h.store.collections_changing() && turns < sweep) {
                require(h.store.next_expiry_ms() == 0 && h.store.active_expire(1) == 1,
                        "maintenance serves a pending collection");
                ++turns;
            }
            object = h.lookup(Slice("k", 1));
            const size_t after = kvobj_size(object);
            std::snprintf(text, sizeof text, "%s left in the middle of a change: %u primary and %lu collection steps (%zu -> %zu bytes)",
                          family.name.c_str(), primary, turns, before, after);
            results.check(due && turns > 1000 && !h.store.collections_changing() && after < before &&
                              after == kvobj_charged_size(object) && after == h.store.object_bytes() &&
                              h.store.next_expiry_ms() != 0, text);
            // Gone before its turn: the name is dropped, whatever stands there now.
            for (uint32_t i = members; i < members + n && h.store.next_expiry_ms(); ++i)
                (void)h.call(family.put({{deadlines ? member_name(i % n) : member_name(i), std::to_string(i)}}));
            require(h.call({"DEL", "k"}) == number(1), "DEL");
            if (h.store.next_expiry_ms() == 0) {
                require(h.call({"SET", "k", "a string now"}) == "+OK\r\n", "SET");
                // The keyspace shrinks its own table in the same rotation.
                for (int turn = 0; turn < 100000 && h.store.next_expiry_ms() == 0; ++turn)
                    (void)h.store.active_expire(1);
                results.check(h.store.next_expiry_ms() != 0 && h.call({"GET", "k"}) == bulk("a string now"),
                              family.name + " replaced in the middle of a change: its name is dropped");
            }
        }
        if (deadlines) continue;

        for (bool finite : {false, true}) {
            Fixture h;
            if (finite)
                require(h.store.configure_maxmemory(true, SIZE_MAX, MaxmemoryPolicy::NoEviction, 1), "maxmemory");
            std::map<std::string, std::string> model;
            uint64_t state = 77 + finite;
            auto next = [&](uint32_t bound) {
                state = state * 6364136223846793005ull + 1442695040888963407ull;
                return static_cast<uint32_t>((state >> 33) % bound);
            };
            bool ok = true;
            auto contents = [&] {
                std::map<std::string, std::string> got;
                const auto parts = bulks_of(h.call(family.all));
                for (size_t i = 0; i < parts.size(); i += family.values ? 2 : 1)
                    got[parts[i]] = family.values ? parts[i + 1] : "";
                return got;
            };
            auto check_all = [&] {
                ok = ok && contents() == model && h.call({family.count, "k"}) == number(model.size());
                const auto* object = h.lookup(Slice("k", 1));
                ok = ok && (object ? kvobj_size(object) == kvobj_charged_size(object) &&
                                         kvobj_size(object) == h.store.object_bytes()
                                   : model.empty());
                std::map<std::string, std::string> seen;
                std::string cursor = "0";
                for (int calls = 0; calls < 1000000 && !model.empty(); ++calls) {
                    const auto parts = bulks_of(h.call({family.scan, "k", cursor, "COUNT", "29"}));
                    if (parts.empty()) break;
                    cursor = parts[0];
                    for (size_t i = 1; i < parts.size(); i += family.values ? 2 : 1)
                        seen[parts[i]] = family.values ? parts[i + 1] : "";
                    if (cursor == "0") break;
                }
                ok = ok && cursor == "0" && seen == model;
            };
            const struct { int steps, adds_in_8; uint32_t universe; } phases[] = {
                {500, 7, 3000}, {900, 1, 3000}, {700, 7, 15000}, {1800, 1, 15000}, {300, 4, 200}};
            for (const auto& phase : phases) {
                for (int i = 0; i < phase.steps && ok; ++i) {
                    std::map<std::string, std::string> named;
                    for (uint32_t k = 0, count = 1 + next(12); k < count; ++k)
                        named[member_name(next(phase.universe))] = family.values ? std::to_string(next(100000)) : "";
                    int64_t changed = 0;
                    if (int(next(8)) < phase.adds_in_8) {
                        std::vector<std::pair<std::string, std::string>> in(named.begin(), named.end());
                        for (const auto& [member, value] : in) {
                            changed += !model.count(member);
                            model[member] = value;
                        }
                        ok = ok && h.call(family.put(in)) == number(changed);
                    } else {
                        std::vector<std::string> in;
                        for (const auto& [member, value] : named) {
                            in.push_back(member);
                            changed += model.erase(member);
                        }
                        ok = ok && h.call(family.drop(in)) == number(changed);
                    }
                    if (family.values && !named.empty()) {
                        const auto& probe = named.begin()->first;
                        ok = ok && h.call({family.one, "k", probe}) ==
                                       (model.count(probe) ? bulk(model[probe]) : std::string("$-1\r\n"));
                    }
                    if (i % 97 == 0) check_all();
                }
                check_all();
            }
            results.check(ok, family.name + " commands against a model through growth and shrinking" +
                                  (finite ? ", with a memory limit" : ""));
        }
    }
}
}  // namespace

// ---- a push costs what it pushes ------------------------------------------------------------------

std::vector<std::string> bulk_strings(const std::string& reply) {
    std::vector<std::string> out;
    for (size_t at = reply.find("$"); at != std::string::npos; at = reply.find("$", at)) {
        const size_t end = reply.find("\r\n", at);
        const size_t n = std::stoul(reply.substr(at + 1, end - at - 1));
        out.push_back(reply.substr(end + 2, n));
        at = end + 2 + n;
    }
    return out;
}

// The memory of a list's nodes and what stands in them, counted anew.
bool list_counts(const KvObj* object, const std::deque<std::string>& model) {
    const CollectionRef list(const_cast<KvObj*>(object));
    uint64_t payload = 0;
    for (const auto& text : model) payload += text.size();
    if (list.entries() != model.size() || list.payload_bytes() != payload) return false;
    const auto counted = [](const auto& pack) {
        uint64_t bytes = Compact::kListpackFrame;
        for (const auto& entry : pack) bytes += Compact::listpack_entry_bytes(entry.value);
        return pack.listpack_bytes() == bytes;
    };
    if (list.encoding() == CollectionEncoding::Compact) return counted(list.compact());
    const auto& value = *list.external_as<ListVal>();
    uint64_t bytes = 0, entries = 0;
    const ListNode* before = nullptr;
    for (const ListNode* node = value.head; node; before = node, node = node->next) {
        if (node->prev != before || node->values.empty() || !counted(node->values)) return false;
        bytes += good_size(sizeof(ListNode)) + node->values.capacity_bytes();
        entries += node->values.size();
    }
    return value.tail == before && entries == model.size() && bytes == value.node_allocation_bytes;
}

// The size of a pack as one of Redis's listpacks is counted once, and then every change keeps it: an edit in
// the middle of a list of 1,000 does not walk the list.
void check_pack_count() {
    std::mt19937_64 random(7);
    const auto value = [&]() -> std::string {
        const uint64_t bits = random();
        switch (bits % 6) {
            case 0: return std::to_string(static_cast<int64_t>(random()) >> (bits >> 8) % 64);
            case 1: return std::string(62 + (bits >> 8) % 4, 'a');      // the two edges of the header of a text
            case 2: return std::string(4094 + (bits >> 8) % 4, 'b');
            case 3: return "0" + std::to_string(bits >> 40);            // no canonical number
            default: return std::string((bits >> 8) % 200, 'c');
        }
    };
    for (const uint32_t most : {12u, 150u}) {  // without the index of offsets, and with it
        Compact pack;
        std::vector<std::string> model;
        bool ok = pack.listpack_bytes() == Compact::kListpackFrame;
        for (int step = 0; step < 20000 && ok; ++step) {
            const std::string text = value();
            const Slice in(text);
            const uint32_t n = pack.size(), at = n ? static_cast<uint32_t>(random() % n) : 0;
            Compact::Entry entry, last;
            const bool some = pack.at(at, entry);
            const auto place = model.begin() + at;
            switch (random() % (n < most ? 11 : 15)) {
                case 0: case 1: ok = pack.append(in); model.push_back(text); break;
                case 2: case 3: ok = pack.prepend(in); model.insert(model.begin(), text); break;
                case 4: if (some) ok = pack.insert(pack.logical(entry), in), model.insert(place, text); break;
                case 5: if (some) ok = pack.insert_before(entry, in), model.insert(place, text); break;
                case 6: if (some) ok = pack.insert_after(entry, in), model.insert(place + 1, text); break;
                case 7: case 8: if (some) ok = pack.replace(entry, in), *place = text; break;
                case 9: if (some) ok = pack.pop_front(), model.erase(model.begin()); break;
                case 10: if (some) ok = pack.pop_back(), model.pop_back(); break;
                case 11: case 12: ok = pack.erase(entry); model.erase(place); break;
                default: {
                    const uint32_t gone = 1 + static_cast<uint32_t>(random() % std::min(n - at, 5u));
                    const bool tail = !pack.at(at + gone, last);
                    ok = pack.erase_range(pack.logical(entry), tail ? pack.encoded_bytes() : pack.logical(last));
                    model.erase(place, place + gone);
                }
            }
            uint64_t bytes = Compact::kListpackFrame, i = 0;
            for (const auto& each : model) bytes += Compact::listpack_entry_bytes(Slice(each));
            ok = ok && pack.size() == model.size() && pack.listpack_counted() && pack.listpack_bytes() == bytes;
            if (step % 97 == 0)
                for (const auto& each : pack) ok = ok && std::string_view(each.value.p, each.value.n) == model[i++];
        }
        char text[200];
        std::snprintf(text, sizeof text, "20000 edits of a pack of up to %u entries: its listpack size is kept and right", most);
        results.check(ok, text);
    }
}

void check_list_pushes() {
    char text[200];
    // The value stands where it stood. A copy of up to 8 KiB per push would show as another one.
    for (bool left : {false, true}) {
        Fixture h;
        const char* push = left ? "LPUSH" : "RPUSH";
        const std::string element(150, 'e');
        Args args{push, "k"};
        for (int i = 0; i < 20; ++i) args.push_back(element);
        require(h.call(args) == number(20), "a packed list");
        unsigned moved = 0;
        const KvObj* at = h.lookup(Slice("k"));
        for (int i = 0; i < 20; ++i) {
            require(h.call({push, "k", element}) == number(21 + i), "push");
            moved += std::exchange(at, h.lookup(Slice("k"))) != at;
        }
        std::snprintf(text, sizeof text, "%s: 20 pushes into a packed list of 3 KB leave its value in place (%u new ones)", push, moved);
        results.check(!moved && h.call({"OBJECT", "ENCODING", "k"}) == bulk("listpack"), text);

        for (int i = 0; i < 60; ++i) (void)h.call({push, "k", element});
        const auto edge = [&] {
            const auto& list = *CollectionRef(h.lookup(Slice("k"))).external_as<ListVal>();
            return left ? list.head : list.tail;
        };
        require(h.call({"OBJECT", "ENCODING", "k"}) == bulk("quicklist"), "a list of nodes");
        moved = 0;
        const ListNode* node = edge();
        for (int i = 0; i < 540; ++i) {
            require(h.call({push, "k", element}) == number(101 + i), "push");
            moved += std::exchange(node, edge()) != node;
        }
        // 53 elements of 152 bytes fill a node of 8 KiB.
        std::snprintf(text, sizeof text, "%s: 540 pushes into a list of nodes open a node when one is full and not else (%u new ones)", push, moved);
        results.check(moved >= 10 && moved <= 11, text);
    }
    // A push that the memory limit refuses leaves the list as it was, wherever its elements would go.
    for (uint32_t have : {3u, 30u, 200u}) {
        Fixture h;
        std::deque<std::string> model;
        for (uint32_t i = 0; i < have; ++i) {
            model.push_back(std::string(100, char('a' + i % 26)));
            require(h.call({"RPUSH", "k", model.back()}) == number(i + 1), "fill");
        }
        const size_t bytes = h.store.object_bytes();
        require(h.store.configure_maxmemory(true, h.store.accounted_bytes() + 2000, MaxmemoryPolicy::NoEviction, 1), "maxmemory");
        const std::string reply = h.call({"RPUSH", "k", "small", std::string(3000, 'x'), std::string(3000, 'y')});
        const std::string moved = h.call({"LPUSH", "k", std::string(3000, 'x'), "small"});
        const auto left = bulk_strings(h.call({"LRANGE", "k", "0", "-1"}));
        std::snprintf(text, sizeof text, "a refused push leaves a list of %u elements as it was", have);
        results.check(reply.starts_with("-OOM") && moved.starts_with("-OOM") && std::equal(left.begin(), left.end(), model.begin(), model.end()) &&
                          h.store.object_bytes() == bytes && list_counts(h.lookup(Slice("k")), model), text);
    }
    // Every form of push, pop and rotation against a model, with nodes of 8 KiB and with small ones.
    for (const CompactLimit limit : {TypeLimits{}.list, CompactLimit{UINT32_MAX, 512}, CompactLimit{5, 8192}})
        for (bool finite : {false, true}) {
            TypeLimits types;
            types.list = limit;
            Fixture h(types);
            if (finite)
                require(h.store.configure_maxmemory(true, SIZE_MAX, MaxmemoryPolicy::NoEviction, 1), "maxmemory");
            std::deque<std::string> model;
            uint64_t state = 11 + finite + limit.max_value;
            const auto next = [&](uint32_t bound) {
                state = state * 6364136223846793005ull + 1442695040888963407ull;
                return static_cast<uint32_t>((state >> 33) % bound);
            };
            bool ok = true;
            for (int step = 0; step < 6000 && ok; ++step) {
                const uint32_t what = next(16);
                const bool growing = step / 1500 % 2 == 0, left = what & 1;
                if (what < (growing ? 9 : 5)) {
                    Args args{left ? "LPUSH" : "RPUSH", "k"};
                    for (uint32_t i = 0, n = 1 + next(5); i < n; ++i) {
                        const uint32_t size = next(40) ? next(200) : next(12000);
                        args.push_back(next(4) ? std::string(size, char('a' + next(26)))
                                               : std::to_string(static_cast<int64_t>(state) >> next(64)));
                        left ? model.push_front(args.back()) : model.push_back(args.back());
                    }
                    ok = h.call(args) == number(model.size());
                } else if (what < 13) {
                    if (model.empty()) continue;
                    const std::string want = left ? model.front() : model.back();
                    left ? model.pop_front() : model.pop_back();
                    ok = h.call({left ? "LPOP" : "RPOP", "k"}) == bulk(want);
                } else if (!model.empty()) {
                    std::string moved, want = left ? model.front() : model.back();
                    if (left) { model.push_back(want); model.pop_front(); }
                    else { model.push_front(want); model.pop_back(); }
                    KvObj* object = h.lookup(Slice("k"));
                    if (CollectionRef(object).is_embedded()) {
                        left ? model.push_front(want) : model.push_back(want);  // moves of small lists take another way
                        left ? model.pop_back() : model.pop_front();
                    } else {
                        ok = xshard_rotate_list(h.sh, object, left, !left, moved) == XshardElementResult::Ok && moved == want;
                    }
                }
                const KvObj* object = h.lookup(Slice("k"));
                ok = ok && !object == model.empty();
                if (object)
                    ok = ok && list_counts(object, model) && kvobj_size(object) == kvobj_charged_size(object) &&
                         kvobj_size(object) == h.store.object_bytes();
                if (step % 97 == 0 && object) {
                    const auto all = bulk_strings(h.call({"LRANGE", "k", "0", "-1"}));
                    ok = ok && std::equal(all.begin(), all.end(), model.begin(), model.end());
                }
            }
            std::snprintf(text, sizeof text, "6000 pushes, pops and rotations against a model (packs of %u entries, %u bytes%s)",
                          limit.max_entries, limit.max_value, finite ? ", with a memory limit" : "");
            results.check(ok, text);
        }
}

// ---- a move between shards leaves older versions alone -------------------------------------------------

// Every order of moves in and out, moves that are given up, older versions that go, and plain
// writes, on the real values. After each step every version that is left must read as it did when it
// was made, in every way there is to read it. `Kind` makes, changes and reads one type.
template <class Kind>
struct Versions {
    struct Version {
        KvObj* object;
        typename Kind::Model model;
    };
    Shard& shard;
    std::vector<Version> all;
    uint32_t serial = 0;
    bool ok = true;
    std::string why;

    Versions(Shard& s) : shard(s) { all.push_back(Kind::start()); }
    ~Versions() {
        for (auto& version : all) kvobj_free(version.object);
    }
    void step(uint32_t action) {
        const uint32_t moves = Kind::kMoves;
        if (action < 2 * moves) {
            // Half of them are given up before anybody else sees them.
            Version next{nullptr, {}};
            if (!Kind::move(shard, all.back().object, all.back().model, next.object, next.model, action % moves, serial++)) return;
            verify();
            if (!Kind::reads(next.object, next.model)) fail("a new version");
            if (action < moves) all.push_back(std::move(next));
            else kvobj_free(next.object);
        } else if (action == 2 * moves) {
            if (all.size() == 1) return;
            kvobj_free(all.front().object);
            all.erase(all.begin());
        } else {
            Kind::write(shard, all.back().object, all.back().model, serial++);
        }
        verify();
    }
    void verify() {
        for (const auto& version : all)
            if (!Kind::reads(version.object, version.model)) fail("an older version");
    }
    void fail(const char* what) {
        ok = false;
        if (why.empty()) why = what;
    }
};

std::vector<uint8_t> image_of(const std::vector<std::string>& items) {
    std::vector<uint8_t> out;
    for (const auto& item : items) {
        uint8_t length[4];
        snapshot_put_u32(length, static_cast<uint32_t>(item.size()));
        out.insert(out.end(), length, length + 4);
        out.insert(out.end(), item.begin(), item.end());
    }
    return out;
}
Slice as_text(const std::vector<uint8_t>& bytes) {
    return Slice(reinterpret_cast<const char*>(bytes.data()), static_cast<uint32_t>(bytes.size()));
}
std::string text_of(Slice s) { return std::string(s.p, s.n); }

struct SetVersions {
    using Model = std::vector<std::string>;  // in the order of the dense positions
    static constexpr uint32_t kMoves = 5;
    static std::string name(uint32_t i) { return i == 2 ? std::string(40, 'c') : std::string(1, char('a' + i)); }
    static SetVal& value(KvObj* object) { return *CollectionRef(object).external_as<SetVal>(); }
    static Versions<SetVersions>::Version start() {
        TypeLimits limits;
        limits.set = {1, 64};
        limits.set_intset_max_entries = 0;
        KvObj* object = nullptr;
        const auto image = image_of({name(0), name(1), name(2)});
        require(set_snapshot_hooks().load(Slice("k"), 0, -1, as_text(image), limits, 0, object) == SnapshotHookStatus::Ok &&
                    CollectionRef(object).encoding() == CollectionEncoding::Hashtable, "a set with a table");
        return {object, order(object)};
    }
    static Model order(KvObj* object) {
        Model out;
        const auto& table = value(object).members();
        for (uint32_t i = 0; i < table.size(); ++i) out.push_back(text_of(table.value_at(table.slot_for_dense(i))));
        return out;
    }
    // Member `which` moves out if it is there, and in if not. As in a table of its own, the last
    // member takes the position that falls free.
    static bool move(Shard& shard, KvObj* object, Model& current, KvObj*& next, Model& model, uint32_t which, uint32_t) {
        const std::string member = name(which);
        const bool there = std::find(current.begin(), current.end(), member) != current.end();
        if (there && current.size() == 1) return false;  // the key would go
        const bool based = value(object).members().has_base();
        require(xshard_set_candidate(shard, object, Slice(member), !there, next), "candidate");
        // A version that has the table for itself joins its changes to it first. Then, and only
        // then, its members may stand at other positions.
        if (based && !value(object).members().has_base()) {
            const Model now = order(object);
            if (std::multiset<std::string>(now.begin(), now.end()) == std::multiset<std::string>(current.begin(), current.end()))
                current = now;
        }
        model = current;
        const auto at = std::find(model.begin(), model.end(), member);
        if (at == model.end()) model.push_back(member);
        else { *at = model.back(); model.pop_back(); }
        return true;
    }
    static void write(Shard& shard, KvObj* object, Model& model, uint32_t serial) {
        auto& set = value(object);
        const std::string member = name(serial % kMoves);
        ObjectSizeTracker tracker(shard.store(), object);
        require(set.writable(), "writable");
        auto& table = set.members();
        const auto hash = FlatStore::hash_key(Slice(member));
        uint32_t bytes = 0;
        if (std::find(model.begin(), model.end(), member) == model.end()) {
            require(table.insert(Slice(member), hash) == SetMemberTable::InsertResult::Inserted, "insert");
            set.note_expanded_insert(static_cast<uint32_t>(member.size()), table.allocation_bytes());
        } else if (model.size() > 1) {
            require(table.erase(Slice(member), hash, bytes), "erase");
            set.note_expanded_delete(bytes, table.allocation_bytes());
        }
        model = order(object);  // joining the changes may give the members other positions
    }
    static bool reads(KvObj* object, const Model& model) {
        const auto& set = value(object);
        const auto& table = set.members();
        uint64_t payload = 0;
        for (const auto& member : model) payload += member.size();
        if (table.size() != model.size() || set.entries() != model.size() || set.payload_bytes() != payload ||
            order(object) != model) return false;
        const std::set<std::string> want(model.begin(), model.end());
        if (want.size() != model.size()) return false;
        for (uint32_t i = 0; i < kMoves; ++i) {
            const std::string member = name(i);
            const uint32_t slot = table.find(Slice(member), FlatStore::hash_key(Slice(member)));
            if ((slot != SetMemberTable::npos) != (want.count(member) != 0)) return false;
            if (slot != SetMemberTable::npos && (!table.live_at(slot) || text_of(table.value_at(slot)) != member)) return false;
        }
        std::multiset<std::string> walked, placed, scanned;
        table.for_each([&](Slice member) { walked.insert(text_of(member)); });
        for (uint32_t i = 0; i < table.slot_count(); ++i) {
            bool live;
            const Slice member = table.member_at_place(i, live);
            if (live) placed.insert(text_of(member));
        }
        std::vector<uint32_t> slots;
        for (uint64_t cursor = table.scan(0, 1, slots); cursor; cursor = table.scan(cursor, 1, slots)) {}
        for (const uint32_t slot : slots) scanned.insert(text_of(table.value_at(slot)));
        const std::multiset<std::string> once(model.begin(), model.end());
        return walked == once && placed == once && scanned == once;
    }
};

struct ListVersions {
    using Model = std::deque<std::string>;
    static constexpr uint32_t kMoves = 4;
    static constexpr CompactLimit kLimit{3, 64};
    static ListVal& value(KvObj* object) { return *CollectionRef(object).external_as<ListVal>(); }
    static Versions<ListVersions>::Version start() {
        TypeLimits limits;
        limits.list = kLimit;
        KvObj* object = nullptr;
        std::vector<std::string> items;
        for (int i = 0; i < 8; ++i) items.push_back("s" + std::to_string(i));
        const auto image = image_of(items);
        require(list_snapshot_hooks().load(Slice("k"), 0, -1, as_text(image), limits, 0, object) == SnapshotHookStatus::Ok &&
                    CollectionRef(object).encoding() == CollectionEncoding::Deque, "a list of nodes");
        return {object, Model(items.begin(), items.end())};
    }
    static bool move(Shard& shard, KvObj* object, const Model& current, KvObj*& next, Model& model, uint32_t which, uint32_t serial) {
        const bool push = which & 1, left = which & 2;
        model = current;
        // Shorter lists are one pack, which moves take another way with.
        if (CollectionRef(object).encoding() != CollectionEncoding::Deque || (!push && model.size() < 3)) return false;
        const std::string text = push ? "p" + std::to_string(serial) + (serial % 5 ? "" : std::string(70, 'x'))
                                      : left ? model.front() : model.back();
        require(xshard_list_candidate(shard, object, next) &&
                    xshard_finish_list_candidate(next, kLimit, push, left, Slice(text)), "candidate");
        if (push) left ? model.push_front(text) : model.push_back(text);
        else left ? model.pop_front() : model.pop_back();
        return true;
    }
    static void write(Shard& shard, KvObj* object, Model& model, uint32_t serial) {
        if (CollectionRef(object).encoding() != CollectionEncoding::Deque) return;
        std::string moved;
        const bool left = serial & 1;
        require(xshard_rotate_list(shard, object, left, !left, moved) == XshardElementResult::Ok, "rotation");
        if (left) { model.push_back(model.front()); model.pop_front(); }
        else { model.push_front(model.back()); model.pop_back(); }
    }
    static bool reads(KvObj* object, const Model& model) {
        const auto& list = value(object);
        uint64_t payload = 0;
        for (const auto& text : model) payload += text.size();
        if (list.entries() != model.size() || list.payload_bytes() != payload) return false;
        Model there, back;
        if (list.encoding() == CollectionEncoding::Compact) {
            for (const auto& entry : list.compact()) there.push_back(text_of(entry.value));
            return there == model;
        }
        uint64_t bytes = 0;
        for (const ListNode* node = list.head; node; node = list.next(node)) {
            if (node->values.empty()) return false;
            bytes += good_size(sizeof(ListNode)) + node->values.capacity_bytes();
            for (const auto& entry : node->values) there.push_back(text_of(entry.value));
        }
        for (const ListNode* node = list.tail; node; node = list.prev(node)) {
            Model pack;
            for (const auto& entry : node->values) pack.push_back(text_of(entry.value));
            back.insert(back.begin(), pack.begin(), pack.end());
        }
        return there == model && back == model && bytes == list.node_allocation_bytes;
    }
};

template <class Kind>
void check_versions(const char* type, uint32_t length) {
    Fixture h;
    const uint32_t actions = 2 * Kind::kMoves + 2;
    uint64_t sequences = 1, steps = 0;
    for (uint32_t i = 0; i < length; ++i) sequences *= actions;
    std::string wrong;
    size_t most = 0;
    for (uint64_t n = 0; n < sequences && wrong.empty(); ++n) {
        Versions<Kind> versions(h.sh);
        uint64_t rest = n;
        std::string done;
        for (uint32_t i = 0; i < length && versions.ok; ++i, rest /= actions, ++steps) {
            versions.step(static_cast<uint32_t>(rest % actions));
            done += " " + std::to_string(rest % actions);
            most = std::max(most, versions.all.size());
        }
        if (!versions.ok) wrong = versions.why + " after" + done;
    }
    char text[240];
    std::snprintf(text, sizeof text, "%s: %lu orders of %u steps, up to %zu versions at once, each reads as when it was made%s%s",
                  type, sequences, length, most, wrong.empty() ? "" : ": ", wrong.c_str());
    results.check(wrong.empty(), text);
}

// The same with many moves: a version costs what differs from the table or the nodes that all share.
void check_long_moves() {
    Fixture h;
    {
        Args args{"SADD", "s"};
        for (int i = 0; i < 20000; ++i) args.push_back("m" + std::to_string(i));
        require(h.call(args) == number(20000), "a large set");
        KvObj* newest = h.lookup(Slice("s"));
        std::vector<KvObj*> versions;
        const size_t base = kvobj_size(newest);
        bool ok = true, shared = true;
        for (int i = 0; i < 400; ++i) {
            const std::string member = (i & 1 ? "n" : "m") + std::to_string(i * 7 % 300);
            const auto hash = FlatStore::hash_key(Slice(member));
            const auto& table = SetVersions::value(newest).members();
            KvObj* next = nullptr;
            const bool add = table.find(Slice(member), hash) == SetMemberTable::npos;
            const uint32_t size = table.size();
            ok = ok && xshard_set_candidate(h.sh, newest, Slice(member), add, next) &&
                 (SetVersions::value(next).members().find(Slice(member), hash) != SetMemberTable::npos) == add &&
                 SetVersions::value(next).members().size() == (add ? size + 1 : size - 1);
            if (!ok) break;
            shared = shared && kvobj_size(next) < base + 60000 && SetVersions::value(next).members().has_base();
            versions.push_back(newest = next);
        }
        results.check(ok && shared, "set: 400 moves in a row while every version is still read share one table of 20,000 members");
        for (size_t i = 0; i + 1 < versions.size(); ++i) kvobj_free(versions[i]);
        (void)h.call({"DEL", "s"});
        while (h.store.reclaim_due()) h.store.reclaim_step();
        const auto model = SetVersions::order(newest);
        require(SetVersions::value(newest).writable(), "writable");
        results.check(!SetVersions::value(newest).members().has_base() &&
                          std::multiset<std::string>(model.begin(), model.end()) == [&] {
                              const auto now = SetVersions::order(newest);
                              return std::multiset<std::string>(now.begin(), now.end());
                          }(), "set: when the older versions have gone, the last one has the table with all changes");
        kvobj_free(newest);
    }
    {
        Args args{"RPUSH", "l"};
        for (int i = 0; i < 20000; ++i) args.push_back("element" + std::to_string(i));
        require(h.call(args) == number(20000), "a long list");
        KvObj* newest = h.lookup(Slice("l"));
        std::vector<KvObj*> versions;
        std::deque<std::string> model(args.begin() + 2, args.end());
        bool ok = true, shared = true;
        for (int i = 0; i < 400; ++i) {
            const bool push = i % 3 != 0, left = i / 7 & 1;
            const std::string text = push ? "moved" + std::to_string(i) : left ? model.front() : model.back();
            KvObj* next = nullptr;
            ok = ok && xshard_list_candidate(h.sh, newest, next) &&
                 xshard_finish_list_candidate(next, TypeLimits{}.list, push, left, Slice(text));
            if (!ok) break;
            if (push) left ? model.push_front(text) : model.push_back(text);
            else left ? model.pop_front() : model.pop_back();
            auto& list = ListVersions::value(next);
            size_t own = 0;
            for (const ListNode* node = list.head; node; node = list.next(node))
                own += node != list.from && node != list.to && (node == list.head || node == list.tail || node == list.before || node == list.behind);
            shared = shared && list.chain && own <= 6;
            versions.push_back(newest = next);
        }
        results.check(ok && shared && ListVersions::reads(newest, model),
                      "list: 400 moves in a row while every version is still read share the nodes between the ends");
        for (size_t i = 0; i + 1 < versions.size(); ++i) kvobj_free(versions[i]);
        (void)h.call({"DEL", "l"});
        while (h.store.reclaim_due()) h.store.reclaim_step();
        results.check(ListVersions::value(newest).take_chain() && !ListVersions::value(newest).chain &&
                          ListVersions::reads(newest, model), "list: when the older versions have gone, the last one is an ordinary list");
        kvobj_free(newest);
    }
}

int main() {
    require(command_registry_init(false), "registry");
    check_loader();
    check_hash_writes();
    check_reply_only_reads();
    check_rule();
    check_set_table();
    check_set_commands();
    check_families();
    check_pack_count();
    check_list_pushes();
    check_versions<SetVersions>("set", 5);
    check_versions<ListVersions>("list", 6);
    check_long_moves();
    return results.finish();
}
