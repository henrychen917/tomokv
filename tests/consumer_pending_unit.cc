// A consumer's own pending rows (src/cmd/stream_pending.h), without a server.
//
// "index": ConsumerPending against an ordered set through random inserts, erases and moves between
// consumers, with the shape of the tree checked from outside, and its depth after ascending IDs.
// "commands": the consumer-group commands through the real handlers against a model kept here; after
// every step each consumer's own list must be the group's list filtered by its name.
// "failures": every allocation of a claim fails once; the group and every index stay as they were.
#include "v13_local_fixture.h"
#include "src/cmd/stream_pending.h"
#include "src/cmd/t_stream.h"

#include <bit>
#include <map>
#include <random>
#include <set>

using namespace data_test;
namespace {
size_t calls, fault;
bool armed, hit;
}  // namespace
void* operator new(size_t n) {
    if (armed && ++calls == fault) {
        hit = true;
        throw std::bad_alloc();
    }
    if (auto* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }
void* operator new(size_t n, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(n);
    } catch (...) {
        return nullptr;
    }
}
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }

namespace {
struct Less {
    bool operator()(const StreamID& a, const StreamID& b) const {
        return a.ms != b.ms ? a.ms < b.ms : a.seq < b.seq;
    }
};
bool same(const StreamID& a, const StreamID& b) { return a.ms == b.ms && a.seq == b.seq; }
using Rows = std::map<StreamID, StreamPending, Less>;
using Ids = std::set<StreamID, Less>;

// The tree from outside: every row once, in ID order between its bounds, below a row of higher
// rank that it names as its parent. No recursion, so a tree that degenerated is still measured.
struct Shape {
    uint64_t rows = 0;
    unsigned depth = 0;
    bool sound = true;
};
Shape shape(const ConsumerPending& index) {
    struct Visit {
        const StreamPendingRow *row, *parent, *above, *below;
        unsigned depth;
    };
    Shape s;
    std::vector<Visit> todo;
    if (index.root()) todo.push_back({index.root(), nullptr, nullptr, nullptr, 1});
    while (!todo.empty()) {
        const Visit v = todo.back();
        todo.pop_back();
        ++s.rows;
        s.depth = std::max(s.depth, v.depth);
        s.sound &= v.row->second.up == v.parent &&
                   (!v.above || Less()(v.above->first, v.row->first)) &&
                   (!v.below || Less()(v.row->first, v.below->first)) &&
                   (!v.parent || ConsumerPending::rank(v.parent) > ConsumerPending::rank(v.row));
        if (auto* low = v.row->second.low)
            todo.push_back({low, v.row, v.above, v.row, v.depth + 1});
        if (auto* high = v.row->second.high)
            todo.push_back({high, v.row, v.row, v.below, v.depth + 1});
    }
    return s.rows == index.size() ? s : Shape{s.rows, s.depth, false};
}

bool equal(const ConsumerPending& index, const Ids& model, std::mt19937_64& random) {
    if (!shape(index).sound || index.size() != model.size()) return false;
    auto expected = model.begin();
    for (auto* row = index.first(); row; row = ConsumerPending::next(row), ++expected)
        if (expected == model.end() || !same(*expected, row->first)) return false;
    if (expected != model.end()) return false;
    for (unsigned probe = 0; probe < 64; ++probe) {
        // IDs between, on and beyond the rows, and both ends of the ID space.
        const StreamID id = probe == 0   ? StreamID{}
                            : probe == 1 ? StreamID{UINT64_MAX, UINT64_MAX}
                                         : StreamID{random() % 40, random() % 6};
        const auto at = model.lower_bound(id), past = model.upper_bound(id);
        const auto* from = index.from(id);
        const auto* after = index.after(id);
        if ((at == model.end()) != !from || (from && !same(from->first, *at))) return false;
        if ((past == model.end()) != !after || (after && !same(after->first, *past))) return false;
    }
    return true;
}

void index(Results& results) {
    constexpr unsigned kHolders = 3;
    Rows rows;  // stands for the group's map: its nodes are the rows of every index
    ConsumerPending held[kHolders];
    Ids model[kHolders];
    std::mt19937_64 random(20261224);
    bool ok = true;
    auto holder_of = [&](const StreamID& id) {
        for (unsigned h = 0; h < kHolders; ++h)
            if (model[h].contains(id)) return h;
        return kHolders;
    };
    for (unsigned step = 0; step < 300000 && ok; ++step) {
        // A small ID space: most steps meet a row that exists, and neighbours are close.
        const StreamID id{random() % 40, random() % 6};
        const unsigned to = random() % kHolders, from = holder_of(id);
        const auto found = rows.find(id);
        switch (random() % 4) {
            case 0:
            case 1:  // insert, or move to another holder
                if (found == rows.end()) {
                    held[to].insert(&*rows.emplace(id, StreamPending{}).first);
                    model[to].insert(id);
                } else if (from != to) {
                    held[from].erase(&*found);
                    held[to].insert(&*found);
                    model[from].erase(id);
                    model[to].insert(id);
                }
                break;
            default:  // erase
                if (found == rows.end()) break;
                held[from].erase(&*found);
                model[from].erase(id);
                rows.erase(found);
        }
        if (step % 257 == 0)
            for (unsigned h = 0; h < kHolders; ++h) ok &= equal(held[h], model[h], random);
    }
    for (unsigned h = 0; h < kHolders; ++h) ok &= equal(held[h], model[h], random);
    results.check(ok, "index equals an ordered set through 300,000 inserts, moves and erases");

    // IDs arrive ascending, and a consumer acknowledges its oldest first: the two orders that
    // degenerate a plain search tree. The depth must stay within a small multiple of log2(rows).
    constexpr unsigned kRows = 1u << 17;
    Rows ascending;
    ConsumerPending one;
    unsigned deepest = 0;
    for (unsigned i = 1; i <= kRows; ++i)
        one.insert(&*ascending.emplace(StreamID{i, 0}, StreamPending{}).first);
    deepest = shape(one).depth;
    bool sound = shape(one).sound;
    for (unsigned i = 1; i <= kRows / 2; ++i) {
        const auto oldest = ascending.begin();
        one.erase(&*oldest);
        ascending.erase(oldest);
    }
    const Shape after = shape(one);
    sound &= after.sound && after.rows == kRows / 2 &&
             same(one.first()->first, StreamID{kRows / 2 + 1, 0});
    deepest = std::max(deepest, after.depth);
    const unsigned log2 = std::bit_width(kRows) - 1;
    std::printf("index rows=%u depth after ascending inserts and oldest-first erases=%u log2=%u\n",
                kRows, deepest, log2);
    results.check(sound && deepest <= 8 * log2, "ascending IDs keep the depth logarithmic");
}

// ---- the commands ------------------------------------------------------------------------------

struct Reply {
    char kind = 0;  // + - : $ * or _ for a null
    std::string text;
    std::vector<Reply> items;
    const Reply& at(const char* name) const {  // the value after a name in a flat name/value list
        for (size_t i = 0; i + 1 < items.size(); i += 2)
            if (items[i].text == name) return items[i + 1];
        require(false, name);
        return *this;
    }
};
Reply parse(const std::string& bytes, size_t& at) {
    Reply r;
    r.kind = bytes.at(at);
    const size_t end = bytes.find("\r\n", at);
    require(end != std::string::npos, "reply line");
    const std::string head = bytes.substr(at + 1, end - at - 1);
    at = end + 2;
    if (r.kind == '$' || r.kind == '*') {
        const long n = std::stol(head);
        if (n < 0) {
            r.kind = '_';
        } else if (r.kind == '$') {
            r.text = bytes.substr(at, n);
            at += n + 2;
        } else {
            for (long i = 0; i < n; ++i) r.items.push_back(parse(bytes, at));
        }
    } else {
        r.text = head;
    }
    return r;
}
Reply parse(const std::string& bytes) {
    size_t at = 0;
    Reply r = parse(bytes, at);
    require(at == bytes.size(), "whole reply");
    return r;
}

// ID -> (holder, deliveries), as the group's own list in XINFO STREAM FULL states it. False when a
// consumer's own list or count is not that list filtered by its name.
using Pending = std::map<std::string, std::pair<std::string, std::string>>;
bool read_pending(Fixture& f, Pending& pending, std::string* whole = nullptr) {
    const std::string bytes = f.call({"XINFO", "STREAM", "s", "FULL", "COUNT", "0"});
    if (whole) *whole = bytes;
    const Reply group = parse(bytes).at("groups").items.at(0);
    pending.clear();
    std::map<std::string, std::vector<std::string>> by_holder;
    for (const Reply& row : group.at("pending").items) {
        pending[row.items[0].text] = {row.items[1].text, row.items[3].text};
        by_holder[row.items[1].text].push_back(row.items[0].text + " " + row.items[2].text + " " +
                                               row.items[3].text);
    }
    if (group.at("pel-count").text != std::to_string(pending.size())) return false;
    size_t listed = 0;
    for (const Reply& consumer : group.at("consumers").items) {
        const auto& expected = by_holder[consumer.at("name").text];
        const auto& own = consumer.at("pending").items;
        if (consumer.at("pel-count").text != std::to_string(expected.size()) ||
            own.size() != expected.size())
            return false;
        for (size_t i = 0; i < own.size(); ++i)
            if (own[i].items[0].text + " " + own[i].items[1].text + " " + own[i].items[2].text !=
                expected[i])
                return false;
        listed += own.size();
    }
    return listed == pending.size();  // no row is held by a consumer that the group does not list
}

std::vector<std::string> ids_of(const Reply& rows) {
    std::vector<std::string> ids;
    for (const Reply& row : rows.items)
        ids.push_back(row.kind == '*' ? row.items[0].text : row.text);
    return ids;
}

std::string id_text(unsigned i) { return std::to_string(i) + "-0"; }

void seed(Fixture& f, unsigned entries) {
    for (unsigned i = 1; i <= entries; ++i)
        require(f.call({"XADD", "s", id_text(i), "f", "v"}).starts_with('$'), "XADD");
    require(f.call({"XGROUP", "CREATE", "s", "g", "0"}) == "+OK\r\n", "XGROUP");
}

void commands(Results& results) {
    constexpr unsigned kEntries = 600, kConsumers = 10;
    Fixture f;
    seed(f, kEntries);
    // What the test expects: ID -> (holder, deliveries).
    std::map<unsigned, std::pair<std::string, unsigned>> model;
    auto name = [](unsigned c) { return "c" + std::to_string(c); };
    bool ok = true;
    auto agrees = [&](const char* step) {
        Pending pending;
        bool good = read_pending(f, pending) && pending.size() == model.size();
        for (const auto& [id, row] : model) {
            const auto found = pending.find(id_text(id));
            good = good && found != pending.end() && found->second.first == row.first &&
                   found->second.second == std::to_string(row.second);
        }
        // The same again through the commands that ask one consumer.
        const Reply consumers = parse(f.call({"XINFO", "CONSUMERS", "s", "g"}));
        std::map<std::string, std::vector<std::string>> own;
        for (const auto& [id, row] : model) own[row.first].push_back(id_text(id));
        size_t holders = 0;
        for (const Reply& consumer : consumers.items) {
            const std::string who = consumer.at("name").text;
            good = good && consumer.at("pending").text == std::to_string(own[who].size());
            good = good && ids_of(parse(f.call({"XPENDING", "s", "g", "-", "+", "100000", who}))) ==
                               own[who];
            holders += !own[who].empty();
        }
        const Reply summary = parse(f.call({"XPENDING", "s", "g"}));
        good = good && summary.items.at(0).text == std::to_string(model.size()) &&
               (model.empty() ? summary.items.at(3).kind == '_'
                              : summary.items.at(3).items.size() == holders);
        if (!good) std::printf("FAIL after %s\n", step);
        ok &= good;
    };

    // Ten consumers take turns, five entries a turn: every consumer's rows are spread over the stream.
    for (unsigned next = 1, turn = 0; next <= kEntries; ++turn) {
        const std::string who = name(turn % kConsumers);
        const Reply got =
            parse(f.call({"XREADGROUP", "GROUP", "g", who, "COUNT", "5", "STREAMS", "s", ">"}));
        for (const std::string& id : ids_of(got.items.at(0).items.at(1))) {
            ok &= id == id_text(next);
            model[next++] = {who, 1};
        }
    }
    agrees("delivery");

    // History: a consumer reads its own rows after an ID, and each read counts as a delivery.
    for (unsigned c : {0u, 3u, 9u})
        for (unsigned after : {0u, 1u, 299u, 300u, 599u, 600u}) {
            std::vector<std::string> expected;
            for (auto& [id, row] : model)
                if (row.first == name(c) && id > after && expected.size() < 7) {
                    expected.push_back(id_text(id));
                    ++row.second;
                }
            const std::string reply = f.call({"XREADGROUP", "GROUP", "g", name(c), "COUNT", "7",
                                              "STREAMS", "s", id_text(after)});
            ok &= ids_of(parse(reply).items.at(0).items.at(1)) == expected;
        }
    agrees("history");
    // A consumer that holds nothing, and one that this very command creates.
    require(f.call({"XGROUP", "CREATECONSUMER", "s", "g", "idle"}) == ":1\r\n", "consumer");
    for (const char* who : {"idle", "new"})
        ok &= f.call({"XREADGROUP", "GROUP", "g", who, "STREAMS", "s", "0"}) ==
              "*1\r\n*2\r\n$1\r\ns\r\n*0\r\n";
    agrees("empty history");

    // XCLAIM moves rows between consumers, to one that exists, to itself and to a new one.
    const std::vector<std::pair<std::string, unsigned>> claims{
        {"c1", 10}, {"c1", 11}, {"taker", 100}, {"c7", 590}};
    for (const auto& [to, first] : claims) {
        std::vector<std::string> args{"XCLAIM", "s", "g", to, "0"};
        for (unsigned id = first; id < first + 9; ++id) {
            args.push_back(id_text(id));
            model[id] = {to, model[id].second + 1};
        }
        ok &= ids_of(parse(f.call(args))).size() == 9;
        agrees("XCLAIM");
    }
    // JUSTID keeps the count; FORCE makes a row for an acknowledged entry.
    ok &= f.call({"XACK", "s", "g", id_text(20), id_text(21), id_text(22), id_text(22),
                  "9999-0"}) == ":3\r\n";
    for (unsigned id : {20u, 21u, 22u}) model.erase(id);
    agrees("XACK");
    ok &= ids_of(parse(f.call(
                     {"XCLAIM", "s", "g", "c2", "0", id_text(20), id_text(23), "JUSTID", "FORCE"})))
              .size() == 2;
    model[20] = {"c2", 1};
    model[23] = {"c2", model[23].second};
    agrees("XCLAIM FORCE JUSTID");

    // XAUTOCLAIM walks the group in ID order and hands rows to one consumer.
    for (const char* start : {"0-0", "200-0", "595-0"}) {
        const Reply claimed =
            parse(f.call({"XAUTOCLAIM", "s", "g", "auto", "0", start, "COUNT", "25"}));
        for (const std::string& id : ids_of(claimed.items.at(1))) {
            auto& row = model[std::stoul(id)];
            row = {"auto", row.second + 1};
        }
        ok &= !claimed.items.at(1).items.empty();
        agrees("XAUTOCLAIM");
    }
    // Entries that are gone: XAUTOCLAIM drops their rows whoever holds them.
    ok &= f.call({"XDEL", "s", id_text(300), id_text(301), id_text(302)}) == ":3\r\n";
    const Reply swept =
        parse(f.call({"XAUTOCLAIM", "s", "g", "auto", "0", "300-0", "COUNT", "3", "JUSTID"}));
    ok &= ids_of(swept.items.at(2)) ==
          std::vector<std::string>{id_text(300), id_text(301), id_text(302)};
    for (unsigned id : {300u, 301u, 302u}) model.erase(id);
    agrees("XAUTOCLAIM over deleted entries");

    // A saved group comes back with the same rows in every consumer's own list.
    {
        std::string before, after;
        Pending pending;
        ok &= read_pending(f, pending, &before);
        auto& value = *static_cast<StreamVal*>(f.lookup(Slice("s"))->external_ptr());
        std::string image(stream_groups_snapshot_size(value.groups), '\0');
        SnapshotSaveCursor cursor;
        SnapshotElementEmitter e{reinterpret_cast<uint8_t*>(image.data()), image.size()};
        require(stream_groups_snapshot_emit(value.groups, cursor, e) && e.out == image.size(),
                "save");
        StreamVal loaded;
        require(stream_groups_snapshot_load(loaded, Slice(image)), "load");
        std::swap(loaded.groups, value.groups);
        ok &= read_pending(f, pending, &after) && before == after;
        agrees("reload");
    }

    // XGROUP DELCONSUMER answers with the consumer's own count and leaves the others alone.
    for (const char* who : {"c5", "auto", "idle", "nobody"}) {
        size_t own = 0;
        for (auto it = model.begin(); it != model.end();)
            if (it->second.first == who) {
                it = model.erase(it);
                ++own;
            } else {
                ++it;
            }
        ok &=
            f.call({"XGROUP", "DELCONSUMER", "s", "g", who}) == ":" + std::to_string(own) + "\r\n";
        agrees("XGROUP DELCONSUMER");
    }
    // Acknowledge everything that is left, the oldest first.
    while (!model.empty()) {
        std::vector<std::string> args{"XACK", "s", "g"};
        for (unsigned n = 0; n < 50 && !model.empty(); ++n) {
            args.push_back(id_text(model.begin()->first));
            model.erase(model.begin());
        }
        ok &= f.call(args) == ":" + std::to_string(args.size() - 3) + "\r\n";
    }
    agrees("XACK of the rest");
    results.check(ok, "group commands answer from each consumer's own rows");
}

// ---- allocation failures -------------------------------------------------------------------------

void failures(Results& results) {
    auto setup = [](Fixture& f) {
        seed(f, 40);
        for (const char* who : {"a", "b", "a", "b"})
            require(f.call({"XREADGROUP", "GROUP", "g", who, "COUNT", "10", "STREAMS", "s", ">"})
                        .starts_with('*'),
                    "delivery");
    };
    const std::vector<Args> cases{
        {"XCLAIM", "s", "g", "a", "0", "11-0", "12-0", "13-0", "35-0"},     // b's rows move to a
        {"XCLAIM", "s", "g", "fresh", "0", "1-0", "11-0", "21-0", "31-0"},  // to a new consumer
        {"XAUTOCLAIM", "s", "g", "b", "0", "0-0", "COUNT", "15"},           // a's rows move to b
        {"XAUTOCLAIM", "s", "g", "fresh", "0", "5-0", "COUNT", "30", "JUSTID"},
        {"XREADGROUP", "GROUP", "g", "a", "COUNT", "8", "STREAMS", "s", "3-0"},  // history of a
    };
    unsigned bad = 0, sites_total = 0;
    for (const Args& args : cases) {
        auto run = [&](Fixture& f, size_t fail_at) -> std::string {
            Request command(args);
            calls = 0;
            fault = fail_at;
            hit = false;
            armed = true;
            try {
                command.run(f.sh);
            } catch (const std::bad_alloc&) {
                armed = false;
                return "throw";
            }
            armed = false;
            return command.reply();
        };
        Fixture control;
        setup(control);
        const std::string done = run(control, 0);
        const size_t sites = calls;
        require(sites && done.starts_with('*'), "claim control");
        Pending pending;
        std::string expected;
        require(read_pending(control, pending, &expected), "control index");
        for (size_t site = 1; site <= sites; ++site) {
            Fixture f;
            setup(f);
            std::string before, after;
            require(read_pending(f, pending, &before), "index before");
            const auto charge = f.store.accounted_bytes();
            const std::string reply = run(f, site);
            require(hit, "allocation reached");
            const bool indexed = read_pending(f, pending, &after);
            if (reply == done) {
                bad +=
                    !indexed || after != expected;  // the failure was absorbed: all of it happened
                continue;
            }
            // Refused: nothing happened, and the same command then does all of it.
            bad += !reply.starts_with('-') || !indexed || after != before ||
                   f.store.accounted_bytes() != charge;
            bad += run(f, 0) != done || !read_pending(f, pending, &after) || after != expected;
        }
        sites_total += sites;
    }
    std::printf("failures: %zu commands, %u allocation sites, bad=%u\n", cases.size(), sites_total,
                bad);
    results.check(!bad,
                  "a failed allocation leaves the group and every consumer's rows as they were");
}
}  // namespace

int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    Results results;
    const std::string focus = argc > 1 ? argv[1] : "";
    if (focus.empty() || focus == "index") index(results);
    if (focus.empty() || focus == "commands") commands(results);
    if (focus.empty() || focus == "failures") failures(results);
    return results.ran ? results.finish() : 2;
}
