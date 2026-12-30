// Every order of writes on a small stepped table, over the real header (src/store/stepped_table.h).
//
// A state is all there is to a table: both slot arrays, the cursor and the counts. From each state
// that was reached, every member of a small set is put and removed, and the owner's maintenance
// takes a step. The search ends when no new state turns up; at the limit it says INCOMPLETE.
// tests/v13_tables_model.py takes out each rule of the header in turn. Every removal must fail here.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>
#define private public
#include "stepped_table.h"
#undef private

namespace tomo {
#include "scan_order.h"  // scan_cursor_next, cut out of flatstore.h by the driver
}  // namespace tomo

using namespace tomo;

namespace {

constexpr unsigned kMost = 8;
constexpr unsigned kCalm = 4;  // enough writes in a row for any table of up to 64 slots
std::array<uint8_t, kMost> homes;
unsigned members;

struct Small {
    using Slot = uint8_t;  // 0 free, 1 a tombstone, 2 + i member i
    static bool free(const Slot& slot) { return !slot; }
    static bool live(const Slot& slot) { return slot > 1; }
    static uint64_t home(const Slot& slot) { return homes[slot - 2]; }
    static void bury(Slot& slot) { slot = 1; }
    static void clear(Slot& slot) { slot = 0; }
    static void move(Slot& to, Slot& from) { to = from; }
};
using Table = SteppedTable<Small>;

// A walk over the table that goes on between the writes, for members 0 and 1, which stay.
struct State {
    Table table;
    uint8_t calm = 0;       // writes since the last table was installed, as far as it matters
    uint8_t walking = 0;    // bit 7: a walk is under way, 6: with writes; 0 and 1: not reported yet
    uint8_t cursor = 0;
    uint8_t looked = 0;     // slots that the last step looked at (not part of the state)
    bool counted = false;   // ... if it was a write that must keep to the bound
};

std::string pack(const State& s) {
    std::string out;
    const Table& t = s.table;
    out.push_back(static_cast<char>(t.front().cap));
    out.push_back(static_cast<char>(t.behind().cap));
    out.push_back(static_cast<char>(t.cursor_));
    out.push_back(static_cast<char>(s.calm));
    out.push_back(static_cast<char>(s.walking));
    out.push_back(static_cast<char>(s.cursor));
    out.push_back(static_cast<char>(t.front().mark >> 31));
    for (const auto& part : t.table_)
        out.append(reinterpret_cast<const char*>(part.at.get()), part.cap);
    return out;
}

void unpack(const std::string& in, State& s) {
    Table& t = s.table;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(in.data());
    const uint32_t cap[2] = {p[0], p[1]};
    t.cursor_ = p[2];
    s.calm = p[3];
    s.walking = p[4];
    s.cursor = p[5];
    const uint32_t mark = uint32_t(p[6]) << 31;
    p += 7;
    t.size_ = 0;
    for (int which : {0, 1}) {
        auto& part = t.table_[which];
        part.allocate(cap[which]);
        part.mark = which ? mark ^ Table::kMark : mark;
        for (uint32_t i = 0; i < part.cap; ++i) {
            part.at[i] = *p++;
            part.live += part.at[i] > 1;
            part.tombs += part.at[i] == 1;
        }
        t.size_ += part.live;
    }
    t.grow_at_ = table_rule::limit(cap[0]);
    t.shrink_at_ = table_rule::sparse(cap[0]);
    t.generation_ = 1;
    t.bytes_ = t.front().bytes() + t.behind().bytes();
}

const char* broken = nullptr;
bool must(bool holds, const char* what) {
    if (!holds && !broken) broken = what;
    return holds;
}

constexpr auto kNobody = [](uint8_t&, uint32_t) {};

uint32_t name_of(const Table& t, unsigned i) {
    return t.find(homes[i], [&](uint8_t slot) { return slot == 2 + i; });
}

// What must be true of every table that a write can leave.
void check(const State& s, unsigned present) {
    const Table& t = s.table;
    uint32_t live = 0;
    for (const auto& part : t.table_) {
        uint32_t here = 0, tombs = 0, free = 0;
        for (uint32_t i = 0; i < part.cap; ++i) {
            here += part.at[i] > 1;
            tombs += part.at[i] == 1;
            free += !part.at[i];
        }
        must(here == part.live && tombs == part.tombs, "the counts of a table are those of its slots");
        must(!part.cap || free, "a table keeps a free slot, where probes end");
        live += here;
    }
    must(live == t.size_ && live == static_cast<uint32_t>(std::popcount(present)), "each member stands in one slot");
    if (broken) return;  // a probe might not end
    for (unsigned i = 0; i < members; ++i) {
        const uint32_t name = name_of(t, i);
        const uint8_t* slot = t.seek(homes[i], [&](uint8_t at) { return at == 2 + i; });
        const bool there = present >> i & 1;
        must((name != Table::npos) == there && (slot != nullptr) == there, "a lookup finds a member if it is there");
        if (there && !broken) must(t[name] == 2 + i && slot == &t[name] && t.live_at(name), "its name leads to its slot");
    }
    must(!t.changing() || t.behind().live, "an empty table is not kept behind");
    for (uint32_t i = 0; t.changing() && i < t.cursor_; ++i)
        must(t.behind().at[i] < 2, "no member behind the cursor");
    must(t.size_ + t.front().tombs <= t.grow_at_, "the front table is not overfull");
    must(!t.changing() || t.size_ + t.front().tombs < t.grow_at_,
         "a change is over when an insertion asks for the next");
    must(t.size_ == 0 || (t.changing() ? t.size_ >= t.shrink_at_ : t.size_ > t.shrink_at_),
         "a change is over when a removal asks for the next, and a sparse table is left at once");
}

// The table behind as the write found it, to see how much of it the write looked at: up to the
// cursor, or, if the table is gone, up to the last member that was moved out of it.
struct Work {
    std::vector<uint8_t> was;
    uint32_t cursor;
    explicit Work(const Table& t) : cursor(t.cursor_) {
        if (t.changing()) was.assign(t.behind().at.get(), t.behind().at.get() + t.behind().cap);
    }
    uint32_t done(const Table& t) const {
        if (was.empty()) return 0;
        if (t.changing()) return t.cursor_ - cursor;
        for (uint32_t i = static_cast<uint32_t>(was.size()); i > cursor; --i)
            if (was[i - 1] > 1 && name_of(t, was[i - 1] - 2u) != Table::npos) return i - cursor;
        return 0;
    }
};

void installed(State& s, uint32_t before) {
    const Table& t = s.table;
    if (t.generation_ == before) {
        s.calm = static_cast<uint8_t>(std::min<unsigned>(s.calm + 1, kCalm));
        return;
    }
    // Between two sizes, or at one size again and again, a table must not swing: it takes at least
    // three writes in forty slots until the next. (The first table has no predecessor.)
    if (t.behind().cap) must((s.calm + 1) * 40 >= 3 * t.behind().cap, "tables do not swing");
    s.calm = 0;
}

bool put(State& s, unsigned i) {
    Table& t = s.table;
    s.counted = true;
    if (s.walking) s.walking |= 0x40;
    const Work work(t);
    if (name_of(t, i) != Table::npos) {
        t.nudge(kNobody);
        s.looked = static_cast<uint8_t>(work.done(t));
        return true;
    }
    const uint32_t before = t.generation_;
    Table::Growth growth;
    if (!must(t.prepare(1, growth), "there is a table for one member more")) return false;
    must(!growth || !t.changing(), "a single insertion never finds the last change unfinished");
    t.install(growth, kNobody);
    installed(s, before);
    const uint32_t name = t.take(homes[i], kNobody);
    t[name] = static_cast<uint8_t>(2 + i);
    s.looked = static_cast<uint8_t>(before == t.generation_ ? work.done(t) : 0);
    return true;
}

bool drop(State& s, unsigned i) {
    Table& t = s.table;
    s.counted = true;
    const Work work(t);
    const uint32_t name = name_of(t, i);
    if (name == Table::npos) return false;
    const uint32_t before = t.generation_;
    if (s.walking) s.walking |= 0x40;
    t.remove(name, kNobody);
    installed(s, before);
    s.looked = static_cast<uint8_t>(before == t.generation_ ? work.done(t) : 0);
    return true;
}

// A step of the walk: members 0 and 1 were there from its start, and at its end both were reported.
bool walk(State& s) {
    Table& t = s.table;
    if (!s.walking) {
        if (name_of(t, 0) == Table::npos || name_of(t, 1) == Table::npos) return false;
        s.walking = 0x83;
        s.cursor = 0;
    }
    uint64_t homes_seen = 0, slots = 0;
    const uint64_t next = t.scan_step(s.cursor, [&](uint8_t slot, uint32_t) {
        if (slot >= 4) return;
        const uint8_t bit = static_cast<uint8_t>(1u << (slot - 2));
        must(s.walking & (0x40 | bit), "a walk without writes reports a member once");
        s.walking &= static_cast<uint8_t>(~bit);
    }, homes_seen, slots);
    s.cursor = static_cast<uint8_t>(next);
    if (next) return true;
    must(!(s.walking & 3), "a walk reports every member that was there all the time");
    s.walking = 0;
    return true;
}

unsigned present_in(const State& s) {
    unsigned present = 0;
    for (const auto& part : s.table.table_)
        for (uint32_t i = 0; i < part.cap; ++i)
            if (part.at[i] > 1) present |= 1u << (part.at[i] - 2);
    return present;
}

struct Outcome {
    size_t states = 0;
    unsigned most = 0;  // slots looked at by one write
    bool complete = true;
};

Outcome explore(bool walks, size_t limit) {
    Outcome out;
    std::unordered_set<std::string> seen;
    std::vector<std::string> todo;
    {
        State empty;
        empty.calm = kCalm;
        todo.push_back(pack(empty));
        seen.insert(todo.back());
    }
    while (!todo.empty() && !broken) {
        const std::string from = std::move(todo.back());
        todo.pop_back();
        const unsigned actions = 2 * members + 1 + walks;
        for (unsigned action = 0; action < actions && !broken; ++action) {
            State s;
            unpack(from, s);
            s.counted = false;
            unsigned present = present_in(s);
            if (action < members) {
                if (!put(s, action)) break;
                present |= 1u << action;
            } else if (action < 2 * members) {
                const unsigned i = action - members;
                if (s.walking && i < 2) continue;  // they stay while the walk is under way
                if (!drop(s, i)) continue;
                present &= ~(1u << i);
            } else if (action == 2 * members) {
                if (!s.table.changing()) continue;
                if (s.walking) s.walking |= 0x40;
                s.table.nudge(kNobody);
            } else if (!walk(s)) {
                continue;
            }
            if (broken) break;
            check(s, present);
            if (s.counted) {
                out.most = std::max<unsigned>(out.most, s.looked);
                must(s.looked <= 16, "a write looks at sixteen slots of the table behind at most");
            }
            if (!s.table.size_) s.table = Table{}, s.calm = kCalm;  // an empty collection is no collection
            std::string to = pack(s);
            if (seen.insert(to).second) {
                if (seen.size() > limit) {
                    out.complete = false;
                    out.states = seen.size();
                    return out;
                }
                todo.push_back(std::move(to));
            }
        }
    }
    out.states = seen.size();
    return out;
}

// The inequalities of the proof, with the header's own functions, for every size of table. When the
// table in front has just been installed, `takes` insertions fit before the next change, and
// `gives` removals. The write's share, slots left over writes left, never rises above its first value.
bool sizes() {
    using namespace table_rule;
    uint64_t most = 0;
    for (uint64_t cap = kMinCapacity; cap <= kMaxCapacity; cap *= 2) {
        const auto look = [&](uint64_t live) {
            if (!live || live < sparse(cap) || live > limit(cap)) return;
            const uint64_t next = size_for(live, live + 1);
            // Above half a billion members the last size cannot be doubled any more. There the
            // share is that size over the room that is left: 8 slots at 600 million members, 21
            // at 700, and the whole table for the very last member (751,619,276).
            if (2 * live > kMaxCapacity) return;
            const int64_t takes = int64_t(limit(next)) - int64_t(live);
            const int64_t gives = int64_t(live) - int64_t(sparse(next));
            if (!must(takes > 0 && gives > 0, "a new table has room to both sides")) return;
            most = std::max({most, (cap + uint64_t(takes) - 1) / uint64_t(takes),
                             (cap + uint64_t(gives) - 1) / uint64_t(gives)});
        };
        if (cap <= 1u << 16) {
            for (uint64_t live = sparse(cap); live <= limit(cap); ++live) look(live);
        } else {
            // In between, takes and gives are straight lines: the ends of each decide.
            for (uint64_t live : {sparse(cap), cap / 4, cap / 2, limit(cap)})
                for (int64_t by : {-1, 0, 1}) look(uint64_t(int64_t(live) + by));
        }
    }
    must(most <= 16, "a write's share is never more than sixteen slots");
    std::printf("%s collections of any size up to 2^%d members: a write's share is %lu slots at most%s%s\n",
                broken ? "FAIL" : "PASS", std::countr_zero(kMaxCapacity) - 1, most, broken ? ": " : "", broken ? broken : "");
    return !broken;
}

}  // namespace

int main(int argc, char** argv) {
    const size_t limit = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 30000000;
    // Low bits of the hashes: all in one cluster, two clusters that a larger table separates, one
    // that runs over the end of either table, and spread out.
    const std::array<uint8_t, kMost> patterns[] = {
        {3, 3, 3, 3, 3, 3, 3, 3},
        {0, 8, 0, 8, 1, 9, 0, 8},
        {7, 15, 6, 7, 15, 14, 7, 15},
        {0, 1, 2, 3, 4, 5, 6, 7},
        {15, 0, 7, 8, 15, 0, 7, 8},
    };
    int failed = !sizes();
    for (bool walks : {false, true}) {
        members = walks ? 6 : 7;
        for (const auto& pattern : patterns) {
            homes = pattern;
            broken = nullptr;
            const Outcome out = explore(walks, limit);
            std::string where;
            for (unsigned i = 0; i < members; ++i) where += (i ? "," : "") + std::to_string(homes[i]);
            const bool ok = !broken && out.complete;
            failed += !ok;
            std::printf("%s %zu states, every order of %u members with homes %s%s: %s\n",
                        ok ? "PASS" : broken ? "FAIL" : "INCOMPLETE", out.states, members, where.c_str(),
                        walks ? " and a walk" : "",
                        broken ? broken : ("a write looks at " + std::to_string(out.most) + " slots at most").c_str());
        }
    }
    return failed != 0;
}
