// Every order of what can happen to a few keys and the steps of their last uses (docs/design/memory-and-eviction.md,
// "Proof"). The rules are the real ones: src/store/use_steps.h, with four or eight names instead of 32.
//
// The world: keys in the slots of a table, a clock, a walk that goes from slot to slot. Any key can be
// used, written, written by a client with NO-TOUCH, deleted, evicted, moved to another slot, given an idle time by
// RESTORE, read by another worker whose report comes at once or late, or taken back when a transaction
// that had replaced it is refused; time can pass while the owner is awake or asleep; the limit can be
// switched off, with everything that goes on meanwhile, and on again. The search follows every sequence
// of these, of any length, until nothing new comes up. It ends because times beyond a horizon are taken
// for one: which neighbours a walk joins goes by the times, and nothing that is checked here may depend
// on it.
//
// In every state:
//   1  No name is free that a key carries.
//   2  No name is carried by more keys than it counts.
//   3  A key counts as older than another only if it was used earlier.
//   4  OBJECT IDLETIME says no more than the true idle time.
//   5  When no name is left a walk is under way or due.
// Without: each named rule is taken out in turn, and one of these has to break.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace rules {
// In the class.
enum Name { NamesOfNobody, AlsoByOtherNames, CountTheRenamed, SeenWhenEntered, OnlyWhatWasClosed,
            AwayUntilWalked, LastWhenNoted, GoOnWithout, UntilTheySay,
            // In the store: FlatStore::name_moving, restore_meta, atomic_find_tracked, install_meta,
            // configure_eviction.
            NameWhatMoves, DateWhatComesBack, DateWhatIsThere, InheritTheMeaning, WalkAnew, CountWhoComes,
            FirstInThenOut,
            // For the readers: FlatStore::silent_use, note_report, date_back.
            SilentUntil, TimeOfTheReport, SayWhatIsTaken, Count };
const char* const names[] = {"NamesOfNobody", "AlsoByOtherNames", "CountTheRenamed", "SeenWhenEntered",
                             "OnlyWhatWasClosed", "AwayUntilWalked", "LastWhenNoted", "GoOnWithout",
                             "UntilTheySay", "NameWhatMoves",
                             "DateWhatComesBack", "DateWhatIsThere", "InheritTheMeaning", "WalkAnew", "CountWhoComes",
                             "FirstInThenOut", "SilentUntil", "TimeOfTheReport", "SayWhatIsTaken"};
bool off[Count];
}  // namespace rules
#define TOMO_USE_RULE(name) (!rules::off[rules::name])
#include "src/store/use_steps.h"

using namespace tomo;
#define RULE(name) (!rules::off[rules::name])

namespace {

constexpr unsigned kMaxKeys = 3;
constexpr int64_t kStep = UseSteps::kUnitMs;

struct Setup {
    const char* name;
    unsigned keys, samples;
    int64_t halves;     // times further back than so many halves of a second are all one
    unsigned readers;   // how many of the keys other workers read
    bool refuses;       // transactions are refused
    bool switches;      // the limit goes off and on
    bool restores;      // RESTORE names idle times
    bool garbage;       // it begins with bits that meant something else (LFU counts)
    bool lost;          // a key can leave without being counted out
};

template <unsigned Bits>
struct World {
    using Steps = UseStepsOf<Bits>;
    struct Key {
        bool there = false, known = false;   // known: the time of its last recorded use has a place in the order
        uint8_t slot = 0, carried = 0;
        uint32_t recorded = 0;               // a counter of recorded uses: the order of them
        uint32_t moment = 0;                 // and the time of it, as a count of how often time has passed
        bool late = false;                   // recorded by a report: only the time counts
        int64_t used = 0;                    // when it was last used, recorded or not
        bool exact = true;                   // `used` is known (not told by RESTORE)
        bool parked = false;                 // a transaction has replaced it and is not decided
        uint8_t parked_name = 0;
        bool given = false;                  // RESTORE has said when it was used, and no name was free for it
        int64_t given_at = 0;
        bool reported = false;               // another worker has read it, and the owner has not heard of it yet
        int64_t reported_at = 0;
        uint32_t reported_moment = 0;
    };
    Steps steps;
    Key key[kMaxKeys];
    static constexpr int64_t kNow = 1000000;
    int64_t now = kNow, before = now;  // `before`: when the owner last looked at its clock
    typename Steps::Names said = 0;    // what other workers have been told of the silent steps,
    int64_t said_until = now;          // and until when it holds
    uint32_t clock = 0, moment = 0;
    uint8_t walk = 0;   // the next slot
    bool rich = false;  // evictions have paid for much, or for nothing: any of the two at any time
    bool on = true;
    uint32_t path = 0;  // how it came to this, for the report (Search::steps)

    UseChoice choice(const Setup& s) const {
        uint64_t n = 0;
        for (const Key& k : key) n += k.there;
        return {n, s.samples, true, s.readers != 0};
    }
    bool free_slot(uint8_t slot) const {
        for (const Key& k : key)
            if (k.there && k.slot == slot) return false;
        return true;
    }
    // ---- as in FlatStore ----
    void say() {
        said = steps.silent();
        said_until = steps.silent_until();
    }
    void entered(Key& k, const Setup& s) {
        if (k.carried != steps.open()) {
            steps.enter_closed(k.carried);
        } else if (RULE(CountWhoComes) ? steps.enter() : false) {
            steps.close(now, choice(s));
            say();
        }
    }
    // First in, then out: the step that a key stays in must not be forgotten in between.
    void exchange(Key& k, uint8_t name, const Setup& s) {
        const uint8_t was = k.carried;
        if (!RULE(FirstInThenOut)) steps.leave(was);
        k.carried = name;
        entered(k, s);
        if (RULE(FirstInThenOut)) steps.leave(was);
    }
    void recorded(Key& k) {
        k.recorded = ++clock;
        k.moment = moment;
        k.known = true;
        k.late = false;
        k.used = now;
        k.exact = true;
    }
    void use(Key& k, const Setup& s) {
        k.used = now;
        k.exact = true;
        if (!on) { k.known = false; return; }
        if (k.carried != steps.open()) exchange(k, steps.open(), s);
        recorded(k);
    }
    void write(Key& k, const Setup& s, bool no_touch) {
        const bool was = k.there;
        // A report on its way is of an object that is gone now. The read ran beside this write, and
        // nobody hears of it. A write with NO-TOUCH goes by what is known.
        if (std::exchange(k.reported, false) && no_touch) k.exact = false;
        const uint8_t name = !on ? 0 : !no_touch || !was ? steps.open()
                                 : RULE(InheritTheMeaning) ? steps.means(k.carried) : k.carried;
        if (!was) {
            k.there = true;
            k.slot = 0;
            while (!free_slot_but(k)) ++k.slot;
        }
        if (!on) {
            k.carried = name;
            k.used = now;
            k.exact = true;
            k.known = false;
            return;
        }
        if (was) {
            exchange(k, name, s);
        } else {
            k.carried = name;
            entered(k, s);
        }
        if (!no_touch || !was) recorded(k);
    }
    bool free_slot_but(const Key& me) const {
        for (const Key& k : key)
            if (&k != &me && k.there && k.slot == me.slot) return false;
        return true;
    }
    // Time passes. It is all the others that go back, and nothing further than the horizon.
    void time(int64_t ms, const Setup& s) {
        const auto shift = [&](int64_t& t) { t = std::max(t - ms, now - s.halves * kStep / 2); };
        steps.each_time(shift);
        shift(before), shift(said_until);
        for (Key& k : key) shift(k.used), shift(k.given_at), shift(k.reported_at);
        ++moment;
    }
    // The owner looks at its clock before it does anything else.
    void look(const Setup& s) {
        if (on && now >= steps.due()) steps.tick(now, before, choice(s)), say();
        before = now;
    }
    // Another worker reads the key, and tells the owner if it has to.
    void read(Key& k) {
        k.used = now;
        k.exact = true;
        if (said >> k.carried & 1 && (!RULE(SilentUntil) || now <= said_until)) return;
        k.reported = true;
        k.reported_at = now;
        k.reported_moment = moment;
    }
    // As FlatStore::note_report. The owner can have slept until now, and not looked at its clock.
    void hear(Key& k, const Setup& s) {
        k.reported = false;
        const int64_t instant = k.reported_at;
        if (RULE(TimeOfTheReport) && instant >= steps.due()) steps.tick(instant, before, choice(s)), say();
        steps.reported();
        if (!idle(k, instant)) return;
        exchange(k, steps.at(instant), s);
        k.moment = k.reported_moment;
        k.known = k.late = true;
    }
    void name(Key& k) { k.carried = steps.visited(k.carried); }
    // As FlatStore::date_back, set_restored_score, and walk_uses at the end of a walk.
    void date_back(Key& k, int64_t idle, const Setup& s) {
        const uint8_t step = steps.idle_for(idle, now);
        if (RULE(SayWhatIsTaken)) say();
        if (step != k.carried) exchange(k, step, s);
    }
    void restore(Key& k, int64_t idle, const Setup& s) {
        const bool later = steps.starting_over() && idle >= kStep;
        if (!later) date_back(k, idle, s);
        else if (k.carried != Steps::kUnrecorded) exchange(k, Steps::kUnrecorded, s);
        k.given = later;
        k.given_at = now - idle;
        k.known = k.exact = k.reported = false;
    }
    void end_walk(const Setup& s) {
        steps.end_walk(now, choice(s));
        say();
        for (Key& k : key) {
            if (k.there && k.given && k.carried == Steps::kUnrecorded) date_back(k, now - k.given_at, s);
            k.given = false;
        }
    }
    int64_t idle(const Key& k, int64_t at) const {
        if (k.given && steps.means(k.carried) == Steps::kUnrecorded) return std::max<int64_t>(0, at - k.given_at);
        return steps.idle_ms(k.carried, at);
    }

    // ---- what must hold ----
    const char* broken(const Setup& s) const {
        unsigned count[Steps::kNames] = {};
        for (const Key& k : key) {
            if (!k.there) continue;
            if (!(steps.used() >> k.carried & 1)) return "1: a key carries a free name";
            ++count[k.carried];
        }
        if (!on) return nullptr;
        for (unsigned n = 0; n < Steps::kNames; ++n)
            if (count[n] > steps.held(uint8_t(n))) return "2: a name is carried by more keys than it counts";
        for (const Key& a : key)
            for (const Key& b : key)
                if (a.there && b.there && a.known && b.known && steps.order(a.carried) < steps.order(b.carried) &&
                    (a.late || b.late ? a.moment > b.moment : a.recorded > b.recorded))
                    return "3: a key counts as older that was used later";
        World answers = *this;
        answers.look(s);
        for (const Key& k : answers.key)
            if (k.there && k.exact && !k.reported && answers.idle(k, now) > now - k.used)
                return "4: idle for longer than the key has been";
        if (steps.used() == (1u << (Steps::kNames - 1)) * 2 - 1 && !steps.walking() && !steps.walk_wanted())
            return "5: no name is left and nobody walks";
        return nullptr;
    }

    // How many keys have left without being counted out, since the last walk.
    unsigned uncounted() const {
        unsigned n = 0;
        for (unsigned name = 0; name < Steps::kNames; ++name)
            if (steps.used() >> name & 1) n += steps.held(uint8_t(name));
        for (const Key& k : key) n -= k.there && n;
        return n;
    }

    // Two worlds are one if they differ only in the numbers of times and counters, or in which free name
    // comes next: what counts is the place of a step in the line, and what a key's name means.
    // Of what only a minimum is taken, the smaller one is enough. 128 bits stand for all of it.
    std::array<uint64_t, 2> print(const Setup& s) const {
        std::array<uint64_t, 2> out{0x9e3779b97f4a7c15, 0xc2b2ae3d27d4eb4f};
        const auto put = [&](int64_t x) {
            out[0] = std::rotl((out[0] ^ uint64_t(x)) * 0xff51afd7ed558ccd, 29);
            out[1] = std::rotl((out[1] + uint64_t(x)) * 0x87c37b91114253d5, 31) ^ out[0];
        };
        const auto place = [&](uint8_t name) {
            unsigned i = 0;
            while (steps.step(i) != name) ++i;
            return i;
        };
        for (unsigned i = 0; i < steps.steps(); ++i) {
            const uint8_t n = steps.step(i);
            if (!on) {  // UseSteps::start sets all but this anew
                put(std::min(now - steps.began(n), s.halves * kStep / 2) << 1 | (n == 0));
                continue;
            }
            put(int64_t(said >> n & 1) << 32 |
                steps.held(n) | (steps.silent() >> n & 1) << 6 | (steps.counted() >> n & 1) << 7 |
                std::min(steps.seen(n), steps.held(n)) << 8 | (n == 0) << 14);
            put(std::min(now - steps.began(n), s.halves * kStep / 2));
            put(now - steps.last(n));
        }
        put(-1);
        for (unsigned name = 0; name < Steps::kNames && on; ++name)  // who is away, for which step, how many
            if (steps.away() >> name & 1) put(steps.held(uint8_t(name)) << 4 | place(steps.means(uint8_t(name))));
        put(__builtin_popcount(steps.away()) | __builtin_popcount(steps.used()) << 4);
        const bool paced = steps.part() != UINT32_MAX;  // otherwise the open step takes any number of keys
        if (on) put(paced ? steps.left() : -1), put(steps.part()), put(rich | steps.looks_again() << 1);
        // With other readers the owner's own clock (`before`) is behind what it has told them.
        put(!on ? 0 : s.readers ? steps.silent_until() - now : steps.due() - now);
        put(!on ? 0 : s.readers ? steps.due() - steps.silent_until() : now - before);
        if (s.readers && on) {
            put(steps.silent_until() - said_until);
            for (unsigned n = 0; n < Steps::kNames; ++n)  // a free name that is still said to be silent
                if (!(steps.used() >> n & 1)) put(said >> n & 1);
        }
        put(on | steps.walking() << 1 | walk << 2);
        for (const Key& k : key) {
            unsigned rank = 0;
            for (const Key& other : key) rank += other.there && other.known && other.recorded < k.recorded;
            // Of names that are away and mean the same step it matters which are the same.
            unsigned same = 0;
            while (key[same].carried != k.carried || !key[same].there) if (&key[same++] == &k) break;
            put(!k.there ? 0 : 1 | k.known << 1 | k.exact << 2 | k.slot << 3 | (steps.away() >> k.carried & 1) << 6 |
                               place(steps.means(k.carried)) << 7 | (k.known ? rank : 0) << 12 | same << 18 |
                               k.late << 16 | k.reported << 17);
            put(k.there && k.exact ? now - k.used : 0);
            put(k.there && k.reported ? now - k.reported_at : 0);
            for (const Key& b : key) {
                const auto order = [](uint32_t x, uint32_t y) { return 1 + (x > y) - (x < y); };
                if (!k.there || !b.there || &b == &k || !k.known) continue;
                put((b.known && (k.late || b.late) ? order(k.moment, b.moment) : 0) << 2 |
                    (b.reported ? order(k.moment, b.reported_moment) : 0));
            }
            // The name of a value that is out of the table: nobody keeps it from being given away.
            const bool by_name = k.parked && !(RULE(DateWhatComesBack) && RULE(DateWhatIsThere));
            put(!by_name ? k.parked : 1 | k.parked_name << 1);
            if (by_name) for (unsigned i = 0; i < steps.steps(); ++i) put(steps.step(i));
            put(k.there && k.given ? now - k.given_at : -1);
        }
        return out;
    }
};

struct Seen {
    std::vector<std::array<uint64_t, 2>> table = std::vector<std::array<uint64_t, 2>>(1 << 12);
    size_t size = 0;
    bool insert(const std::array<uint64_t, 2>& state) {
        if (2 * size >= table.size()) {
            auto old = std::exchange(table, std::vector<std::array<uint64_t, 2>>(4 * table.size()));
            for (const auto& s : old)
                if (s != std::array<uint64_t, 2>{}) place(s) = s;
        }
        auto& at = place(state);
        if (at == state) return false;
        at = state;
        ++size;
        return true;
    }
    std::array<uint64_t, 2>& place(const std::array<uint64_t, 2>& state) {
        for (size_t i = state[1];; ++i) {
            auto& at = table[i & (table.size() - 1)];
            if (at == state || at == std::array<uint64_t, 2>{}) return at;
        }
    }
};

template <unsigned Bits>
struct Search {
    using W = World<Bits>;
    using Steps = typename W::Steps;
    const Setup& s;
    std::deque<W> open;
    Seen seen;
    struct Step { uint32_t from; uint8_t key; const char* name; };
    std::vector<Step> steps;  // that led to each state for the first time
    uint64_t steps_taken = 0, walks = 0, blocked = 0;
    const char* found = nullptr;
    std::string path;

    explicit Search(const Setup& setup) : s(setup) {}
    void reach(W w, const char* name = "", unsigned key = kMaxKeys) {
        ++steps_taken;
        if (found) return;
        found = w.broken(s);
        if (!found && !seen.insert(w.print(s))) return;
        steps.push_back({w.path, uint8_t(key), name});
        w.path = uint32_t(steps.size() - 1);
        if (!found) return open.push_back(std::move(w));
        for (uint32_t at = w.path; steps[at].from != at && *steps[at].name; at = steps[at].from)
            path = std::string(" ") + steps[at].name + (steps[at].key < kMaxKeys ? std::string(1, char('a' + steps[at].key)) : "") + path;
    }
    void begin() {
        W w;
        w.steps.start(w.now, 0, w.choice(s));
        w.say();
        if (!s.garbage) return reach(w);
        // Every key there, with whatever bits.
        const unsigned names = Steps::kNames;
        unsigned all = 1;
        for (unsigned i = 0; i < s.keys; ++i) all *= names;
        for (unsigned bits = 0; bits < all; ++bits) {
            W g;
            for (unsigned i = 0, b = bits; i < s.keys; ++i, b /= names) {
                g.key[i].there = true;
                g.key[i].slot = uint8_t(i);
                g.key[i].carried = uint8_t(b % names);
                g.key[i].used = g.now;
            }
            g.steps.start_over(g.now, s.keys, g.choice(s));
            g.say();
            reach(g);
        }
    }
    void expand(const W& w) {
        const auto other = [&](const char* name, unsigned i, auto&& what) {
            W next = w;
            next.steps.grant(w.rich ? 1u << 30 : 0);
            what(next);
            next.steps.grant(0);
            reach(std::move(next), name, i);
        };
        const auto act = [&](const char* name, unsigned i, auto&& what) {
            other(name, i, [&](W& n) { n.look(s); what(n); });
        };
        constexpr unsigned none = kMaxKeys;
        other("second", none, [&](W& n) { n.time(kStep, s); });
        other("moment", none, [&](W& n) { n.time(kStep / 2, s); });
        act("look", none, [&](W&) {});
        other(w.rich ? "poor" : "rich", none, [&](W& n) { n.rich = !n.rich; });
        for (unsigned i = 0; i < s.keys; ++i) {
            const auto& k = w.key[i];
            act("write:", i, [&](W& n) { n.write(n.key[i], s, false); });
            if (!k.there) continue;
            act("use:", i, [&](W& n) { n.use(n.key[i], s); });
            // While the table grows the new object goes into the other one.
            for (uint8_t slot = 0; slot < s.keys + 1; ++slot)
                if (slot == k.slot || w.free_slot(slot)) act("write-no-touch:", i, [&](W& n) {
                    n.key[i].slot = slot;
                    n.write(n.key[i], s, true);
                });
            for (bool evict : {false, true})
                if (!evict || w.on) act(evict ? "evict:" : "delete:", i, [&](W& n) {
                    if (n.on) n.steps.leave(n.key[i].carried);
                    n.key[i].there = false;
                    if (evict && n.steps.evicted(n.now, n.choice(s))) n.say();
                });
            if (s.lost && !w.uncounted()) act("lose:", i, [&](W& n) { n.key[i].there = false; });
            for (uint8_t slot = 0; slot < s.keys + 1; ++slot)
                if (w.free_slot(slot)) act("move:", i, [&](W& n) {
                    if (n.on && n.steps.walking() && RULE(NameWhatMoves)) n.name(n.key[i]);
                    n.key[i].slot = slot;
                });
            if (s.restores && w.on)
                for (int64_t idle : {kStep / 2, 2 * kStep})
                    act("restore:", i, [&](W& n) { n.restore(n.key[i], idle, s); });
            if (i < s.readers && w.on) {
                if (!k.reported) other("read:", i, [&](W& n) { n.read(n.key[i]); });
                else other("report:", i, [&](W& n) { n.hear(n.key[i], s); });
            }
            if (s.refuses && w.on && !k.parked) act("replace:", i, [&](W& n) {
                n.key[i].parked = true;
                n.key[i].parked_name = n.key[i].carried;
                n.write(n.key[i], s, false);
            });
        }
        for (unsigned i = 0; i < s.keys; ++i) {
            if (!w.key[i].parked) continue;
            act("decided:", i, [&](W& n) { n.key[i].parked = false; });
            // A read that is to see the old value.
            if (w.key[i].there && w.on) act("read-old:", i, [&](W& n) {
                auto& key = n.key[i];
                if (RULE(DateWhatIsThere)) return n.use(key, s);
                const uint8_t was = std::exchange(key.parked_name, n.steps.open());
                if (n.steps.enter()) n.steps.close(n.now, n.choice(s));
                n.steps.leave(was);
            });
            if (w.key[i].there && w.on) act("refused:", i, [&](W& n) {
                auto& key = n.key[i];
                key.parked = false;
                n.exchange(key, RULE(DateWhatComesBack) ? n.steps.open() : key.parked_name, s);
                n.recorded(key);
            });
        }
        if (w.on && (w.steps.walking() || w.steps.walk_wanted())) act("walk", none, [&](W& n) {
            if (!n.steps.walking()) {
                n.steps.begin_walk(n.now, n.choice(s));
                n.walk = 0;
            }
            for (auto& key : n.key)
                if (key.there && key.slot == n.walk) n.name(key);
            if (++n.walk == s.keys + 1) {
                n.end_walk(s);
                n.walk = 0;
                ++walks;
            }
        });
        if (s.switches) act("switch", none, [&](W& n) {
            if (n.on) { n.on = false; return; }
            n.on = true;
            uint64_t keys = 0;
            for (auto& key : n.key) keys += key.there, key.reported = false;
            n.steps.start(n.now, keys, n.choice(s));
            n.say();
            if (RULE(WalkAnew)) n.walk = 0;
            for (auto& key : n.key) key.known = key.given = false;
        });
        blocked += w.steps.used() == (1u << (Steps::kNames - 1)) * 2 - 1;
    }
    // The states, or the first broken property.
    const char* run() {
        begin();
        while (!open.empty() && !found) {
            const W w = std::move(open.front());
            open.pop_front();
            expand(w);
        }
        return found;
    }
};

struct Row { unsigned bits; Setup s; bool quick; };
const Row rows[] = {
    //                                              keys samples halves readers refuses switches restores garbage lost
    {2, {"4 names, 2 keys", 2, 1, 2, 0, false, false, false, false, false}, true},
    {2, {"4 names, 2 keys, refused writes", 2, 1, 2, 0, true, false, false, false, false}, true},
    {2, {"4 names, 2 keys, idle times given", 2, 1, 2, 0, false, false, true, false, false}, true},
    {2, {"4 names, 1 key, limit off and on", 1, 1, 3, 0, false, true, false, false, false}, true},
    {2, {"4 names, 1 key, others read it", 1, 1, 3, 1, false, false, false, false, false}, true},
    {2, {"4 names, 2 keys, some not counted out", 2, 1, 2, 0, false, false, false, false, true}, true},
    {2, {"4 names, 1 key, bits of another kind", 1, 1, 3, 0, false, false, false, true, false}, true},
    {2, {"4 names, 1 key, everything", 1, 1, 2, 1, true, true, true, true, true}, true},
    {2, {"4 names, 2 keys, twice as far back", 2, 1, 4, 0, false, false, false, false, false}, false},
    {2, {"4 names, 2 keys, refused writes, further back", 2, 1, 3, 0, true, false, false, false, false}, false},
    {2, {"4 names, 2 keys, idle times given, further back", 2, 1, 3, 0, false, false, true, false, false}, false},
    {2, {"4 names, 2 keys, others read one", 2, 1, 2, 1, false, false, false, false, false}, false},
    {2, {"4 names, 2 keys, others read both", 2, 1, 2, 2, false, false, false, false, false}, false},
    {2, {"4 names, 2 keys, limit off and on", 2, 1, 2, 0, false, true, false, false, false}, false},
    {2, {"4 names, 2 keys, bits of another kind", 2, 1, 2, 0, false, false, false, true, false}, false},
    {2, {"4 names, 2 keys, idle times given, others read one", 2, 1, 2, 1, false, false, true, false, false}, false},
    {2, {"4 names, 3 keys", 3, 1, 2, 0, false, false, false, false, false}, false},
    {3, {"8 names, 1 key, bits of another kind", 1, 2, 3, 0, false, false, false, true, false}, false},
    {3, {"8 names, 2 keys, bits of another kind", 2, 2, 2, 0, false, false, false, true, false}, false},
};
// Each rule, and a row in which its absence breaks something soon.
const unsigned breaks_in[rules::Count] = {0, 13, 0, 0, 0, 0, 0, 0, 11, 0, 1, 1, 0, 3, 0, 0, 11, 11, 7};

std::string path;
const char* run(const Row& row, uint64_t& states, uint64_t& taken, uint64_t& walks, uint64_t& blocked) {
    const auto go = [&](auto&& search) {
        const char* found = search.run();
        states = search.seen.size;
        taken = search.steps_taken;
        walks = search.walks;
        blocked = search.blocked;
        path = search.path;
        return found;
    };
    return row.bits == 2 ? go(Search<2>(row.s)) : go(Search<3>(row.s));
}

}  // namespace

// "quick": the setups that take a second to a quarter of a minute each. A number: only that one.
int main(int argc, char** argv) {
    const bool quick = argc > 1 && !std::strcmp(argv[1], "quick");
    const int only = argc > 1 && !quick ? std::atoi(argv[1]) : -1;
    uint64_t states, taken, walks, blocked;
    bool ok = true, ran_out = false;
    for (const Row& row : rows) {
        if ((quick && !row.quick) || (only >= 0 && &row != rows + only)) continue;
        const char* found = run(row, states, taken, walks, blocked);
        std::printf("%-52s %9llu states, %10llu steps, %7llu walks, %8llu without a free name: %s\n",
                    row.s.name, (unsigned long long)states, (unsigned long long)taken, (unsigned long long)walks,
                    (unsigned long long)blocked, found ? found : "holds");
        if (found) std::printf("   %s\n", path.c_str());
        std::fflush(stdout);
        ok &= !found && walks;
        ran_out |= blocked != 0;
    }
    if (only >= 0) return !ok;
    ok &= ran_out;
    for (unsigned rule = 0; rule < rules::Count; ++rule) {
        rules::off[rule] = true;
        const char* found = run(rows[breaks_in[rule]], states, taken, walks, blocked);
        rules::off[rule] = false;
        std::printf("without %-18s %s\n", rules::names[rule],
                    found ? (std::string(found) + "\n   " + path).c_str() : "NOTHING BREAKS");
        ok &= found != nullptr;
    }
    std::puts(ok ? "use_steps_model: PASS" : "use_steps_model: FAIL");
    return !ok;
}
