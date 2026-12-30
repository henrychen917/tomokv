// Every order of the steps of a few owners on one memory budget (docs/design/memory-and-eviction.md).
// The rules are the real ones: src/store/memory_budget.h, over an atomic type of the model.
//
// Whole passes: every state that any sequence of writes, deletes, unsized growth, maintenance
// turns, sleeps and changes of the limit can reach, by any owner in any order, with every choice
// of victims.
// Single accesses: from states of that kind, two passes of two owners in every order of their
// atomic accesses. Two orders that only swap neighbouring accesses which do not touch the same
// word are one order (sleep sets), so nothing is left out.
// Without: each named rule taken out in turn. The model has to find a broken property, or the
// rule would not be needed.
#undef _FORTIFY_SOURCE  // its longjmp refuses to leave for another stack
#include <algorithm>
#include <array>
#include <atomic>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <ucontext.h>
#include <unordered_set>
#include <vector>

namespace rules {
enum Name { ReturnWhenShort, PayOnlyExcess, PassOn, BorrowerKeeps, DecideFirst, LookBeforeEvicting,
            ExactWhenFull, HearOfLoans, CountOnSleepers, ChargeFirst, PayFirst,
            PublishDestroyed, PublishFirst, LeavingInLease, PublishCovered, DataFirst, Count };
const char* const names[] = {"ReturnWhenShort", "PayOnlyExcess", "PassOn", "BorrowerKeeps",
                             "DecideFirst", "LookBeforeEvicting", "ExactWhenFull", "HearOfLoans",
                             "CountOnSleepers", "ChargeFirst", "PayFirst", "PublishDestroyed",
                             "PublishFirst", "LeavingInLease", "PublishCovered",
                             "DataFirst"};
bool off[Count];
}  // namespace rules
#define TOMO_MEMORY_RULE(name) (!rules::off[rules::name])
#include "src/store/memory_budget.h"

using namespace tomo;

namespace {

// ---- the atomic type: before an access another owner may run -------------------------------------
void (*access_point)(const void* word, bool write) = nullptr;
template <class T>
struct ModelAtomic {
    T v{};
    ModelAtomic() = default;
    ModelAtomic(T x) : v(x) {}
    void at(bool write) const { if (access_point) access_point(&v, write); }
    T load(std::memory_order) const { at(false); return v; }
    void store(T x, std::memory_order) { at(true); v = x; }
    T fetch_add(T x, std::memory_order) { at(true); return std::exchange(v, T(v + x)); }
    T fetch_sub(T x, std::memory_order) { at(true); return std::exchange(v, T(v - x)); }
    bool compare_exchange_weak(T& expected, T x, std::memory_order) {
        at(true);
        if (v == expected) { v = x; return true; }
        expected = v;
        return false;
    }
};
using Budget = BasicMemoryBudget<ModelAtomic>;
using Lease = BasicMemoryLease<ModelAtomic>;
constexpr auto relaxed = std::memory_order_relaxed;

// ---- the world --------------------------------------------------------------------------------
constexpr unsigned kMaxStores = 3, kMaxKeys = 10;
constexpr uint8_t kPersistent = 0x80;  // a key that the policy may not evict

struct Store {
    Lease lease;
    uint8_t keys[kMaxKeys] = {};  // sizes, sorted; the high bit marks a persistent key
    uint8_t count = 0;
    uint8_t garbage = 0;          // deleted or evicted, not yet destroyed; charged until then
    uint8_t versions = 0;         // displaced, not charged; garbage once nobody can read them
    ModelAtomic<uint8_t> published_evictable;
    unsigned live() const {
        unsigned n = 0;
        for (unsigned i = 0; i < count; ++i) n += keys[i] & 0x7f;
        return n;
    }
    unsigned used() const { return live() + garbage; }
    StoreUse use() const { return {used(), garbage}; }
    unsigned evictable() const {
        unsigned n = 0;
        for (unsigned i = 0; i < count; ++i) n += keys[i] & kPersistent ? 0 : keys[i];
        return n;
    }
    void add(uint8_t key) {
        keys[count++] = key;
        std::sort(keys, keys + count);
    }
    void remove(unsigned i, uint8_t Store::*left) {
        if (left) this->*left += keys[i] & 0x7f;
        std::move(keys + i + 1, keys + count, keys + i);
        keys[--count] = 0;
    }
};

struct Setup {
    const char* name;
    unsigned stores;
    std::array<unsigned, kMaxStores> owner;   // who owns each store
    uint64_t limit, other_limit;              // CONFIG SET moves between the two
    std::vector<uint8_t> writes;              // sizes to write
    bool evicts;                              // false: noeviction
    bool looks;                               // a look before evicting is due (or never)
    bool busy;                                // owners stay awake after a pass; sleep is a step
    bool unsized;                             // keys may grow without admission
    bool rows;                                // values are destroyed row by row, after they left
    bool strict() const { return !evicts && !unsized && limit == other_limit; }
};

struct World {
    Budget budget;
    Store stores[kMaxStores];
    ModelAtomic<uint8_t> asleep[kMaxStores];  // by owner
};

struct Broken { std::string what; };
void require(bool ok, const char* what) { if (!ok) throw Broken{what}; }

// Choices inside a step (which victim, who runs next): explored one path at a time.
struct Choices {
    std::vector<std::pair<unsigned, unsigned>> path;  // taken, of
    size_t at = 0;
    unsigned pick(unsigned n) {
        if (at == path.size()) path.push_back({0, n});
        return path[at++].first;
    }
    bool next() {
        while (!path.empty() && path.back().first + 1 == path.back().second) path.pop_back();
        if (path.empty()) return false;
        ++path.back().first;
        return true;
    }
};

struct Model {
    const Setup& setup;
    World w;
    Choices* choices = nullptr;
    unsigned evicted = 0;               // keys evicted by the step
    unsigned evicted_from[kMaxStores] = {};
    bool refused[kMaxStores] = {};      // a write to the store, by the step
    bool pinned = false;                // readers hold the garbage

    explicit Model(const Setup& s) : setup(s) {
        w.budget.limit.v = s.limit;
        w.budget.holders = s.stores;
        for (unsigned i = 0; i < s.stores; ++i) {
            w.stores[i].lease.join(w.budget, {});
            w.asleep[i].v = 1;
        }
    }
    void set(const World& from) {
        w = from;
        for (auto& s : w.stores) if (s.lease.budget) s.lease.budget = &w.budget;
    }

    unsigned live() const {
        unsigned n = 0;
        for (unsigned i = 0; i < setup.stores; ++i) n += w.stores[i].live();
        return n;
    }
    unsigned evictable() const {
        unsigned n = 0;
        if (setup.evicts) for (unsigned i = 0; i < setup.stores; ++i) n += w.stores[i].evictable();
        return n;
    }
    bool awake(unsigned store) const { return !w.asleep[setup.owner[store]].v; }
    bool evict_one(unsigned s) {
        Store& store = w.stores[s];
        if (!setup.evicts) return false;
        unsigned victims[kMaxKeys], n = 0;
        for (unsigned i = 0; i < store.count; ++i)
            if (!(store.keys[i] & kPersistent) && (!i || store.keys[i] != store.keys[i - 1]))
                victims[n++] = i;
        if (!n) return false;
        store.remove(victims[choices ? choices->pick(n) : 0], setup.rows ? &Store::garbage : nullptr);
        ++evicted;
        ++evicted_from[s];
        return true;
    }

    // Shard::publish_size, for what one owner holds.
    void publish(unsigned owner) {
        for (unsigned i = 0; i < setup.stores; ++i) {
            if (setup.owner[i] != owner) continue;
            Store& s = w.stores[i];
            s.lease.published(s.use());
            if (s.published_evictable.load(relaxed) != s.evictable())
                s.published_evictable.store(uint8_t(s.evictable()), relaxed);
        }
    }
    // ThreadCtx::clear_blocked, and ExLoop::hear_of_loans at the start of the first pass after a sleep.
    void begin(unsigned owner) {
        if (!w.asleep[owner].v) return;
        w.asleep[owner].store(0, relaxed);
        uint64_t returned = 0;
        for (unsigned i = 0; i < setup.stores; ++i)
            if (setup.owner[i] == owner) w.stores[i].lease.hear(w.stores[i].use(), returned);
        if (returned) w.budget.give(returned);
    }
    // ThreadCtx::arm_blocked, behind the figures of the last batch.
    void sleep(unsigned owner) {
        publish(owner);
        w.asleep[owner].store(1, relaxed);
    }
    // Server::memory_look.
    struct Shards {
        const Model& m;
        unsigned self;
        bool counted(unsigned i) const {
            return m.setup.owner[i] == self || m.w.asleep[m.setup.owner[i]].load(std::memory_order_seq_cst);
        }
        uint64_t unused(unsigned i) const { return m.w.stores[i].lease.unused.load(std::memory_order_acquire); }
        uint64_t leaving(unsigned i) const { return m.w.stores[i].lease.leaving.load(std::memory_order_seq_cst); }
        uint64_t evictable(unsigned i) const {
            return m.setup.evicts ? m.w.stores[i].published_evictable.load(relaxed) : 0;
        }
    };
    MemoryLook look(unsigned owner, bool trusting) {
        return memory_look(w.budget, Shards{*this, owner}, trusting);
    }

    // FlatStore::Admission and FlatStore::TurnEviction.
    struct Means {
        Model& m;
        const unsigned s;
        const uint8_t size;
        Store& store() { return m.w.stores[s]; }
        unsigned owner() const { return m.setup.owner[s]; }
        uint64_t wanted() { return store().used() + size; }
        bool ask(bool pinned) { return store().lease.extend(wanted(), store().use(), m.setup.evicts, pinned); }
        uint64_t data() { return store().live() + size; }
        uint64_t short_by() { return data() > store().lease.bytes ? data() - store().lease.bytes : 0; }
        // Headroom and garbage of the owner's other stores, then rows of this one, as many as needed.
        bool free_unused() {
            const uint64_t need = wanted() > store().lease.bytes ? wanted() - store().lease.bytes : 0;
            uint64_t returned = 0;
            for (unsigned i = 0; i < m.setup.stores; ++i) {
                Store& other = m.w.stores[i];
                if (i == s || m.setup.owner[i] != owner()) continue;
                returned += other.lease.surrender(other.use());
                if (returned >= need) continue;
                if (!other.garbage || m.pinned) continue;
                other.garbage -= std::min<uint64_t>(other.garbage, need - returned);
                other.lease.published(other.use());
                returned += other.lease.surrender(other.use());
            }
            if (returned) m.w.budget.give(returned);
            if (returned || !store().garbage || m.pinned) return returned != 0;
            store().garbage -= std::min<uint64_t>(store().garbage, std::max<uint64_t>(need, 1));
            if (TOMO_MEMORY_RULE(PublishDestroyed)) store().lease.published(store().use());
            return true;
        }
        uint64_t evictable() { return m.setup.evicts ? store().evictable() : 0; }
        uint64_t only_own() {
            const uint64_t cap = m.w.budget.limit.load(relaxed);
            return data() > cap ? data() - cap : 0;
        }
        bool in_debt() { return store().lease.in_debt(store().use()); }
        // FlatStore::lease_lend and ExLoop::lend_memory.
        MemoryVerdict lend(uint64_t rest, MemoryVerdict most) {
            const uint64_t held = store().lease.bytes, wants = data() - rest;
            const uint64_t need = wants > held ? wants - held : 0;
            if (TOMO_MEMORY_RULE(PublishFirst)) m.publish(owner());
            return store().lease.lend(need, store().use(), size, most, [&] {
                MemoryLook look = m.look(owner(), m.setup.evicts);
                if (TOMO_MEMORY_RULE(ChargeFirst)) look.used -= std::min(look.used, need);
                return look.judge(m.w.budget.limit.load(relaxed), size, rest);
            });
        }
        bool look_due() { return m.setup.looks && TOMO_MEMORY_RULE(LookBeforeEvicting); }
        bool covered() { return store().lease.cover(store().use()); }
        bool evict_one() { return m.evict_one(s); }
    };
    bool write(unsigned s, uint8_t key, bool stay = false) {
        begin(setup.owner[s]);
        Means means{*this, s, uint8_t(key & 0x7f)};
        const uint64_t lease = w.stores[s].lease.bytes;
        const bool admitted = memory_admit(means);
        refused[s] = !admitted;
        if (admitted) w.stores[s].add(key);
        const Store& now = w.stores[s];
        require(!admitted || now.lease.bytes <= lease || now.lease.leaving.v >= std::min<uint64_t>(now.garbage, now.lease.bytes - now.live()),
                "a running owner's garbage counts as leaving as soon as its lease covers it");
        if (!setup.busy && !stay) sleep(setup.owner[s]);
        return admitted;
    }
    void remove(unsigned s, unsigned key, bool version = false) {
        begin(setup.owner[s]);
        w.stores[s].remove(key, setup.rows ? version ? &Store::versions : &Store::garbage : nullptr);
        if (!setup.busy) sleep(setup.owner[s]);
    }
    // FlatStore::atomic_sweep.
    void sweep(unsigned s) {
        begin(setup.owner[s]);
        w.stores[s].garbage += std::exchange(w.stores[s].versions, 0);
        if (!setup.busy) sleep(setup.owner[s]);
    }

    // ExLoop::spend_maintenance and FlatStore::evict_over_limit. Garbage is destroyed behind the
    // look at the leases: all of it, or none in this turn.
    void turn(unsigned owner, bool destroy) {
        begin(owner);
        publish(owner);
        MemoryTurn found;
        found.free = w.budget.free_bytes();
        found.full = w.budget.full.load(relaxed);
        found.debt = w.budget.debt() != 0;
        found.evicts = setup.evicts;
        bool due[kMaxStores] = {};
        for (unsigned i = 0; i < setup.stores; ++i)
            if (setup.owner[i] == owner && !w.stores[i].lease.at_rest(found))
                // The store knows whether anything may go, not how much of it (evictable_bytes).
                due[i] = w.stores[i].lease.settle(
                    w.stores[i].use(), found, [&] { return look(owner, true).used; },
                    [&] { return w.stores[i].evictable() ? w.stores[i].used() : 0u; });
        if (found.returned) w.budget.give(found.returned);
        for (unsigned i = 0; i < setup.stores; ++i) {
            if (setup.owner[i] != owner) continue;
            Means means{*this, i, 0};
            while (due[i] && memory_evict(means)) {}
            if (due[i]) means.covered();
            if (destroy) w.stores[i].garbage = 0;
        }
        publish(owner);
        if (!setup.busy) sleep(owner);
    }

    // ---- what holds in every state ----
    void check() const {
        uint64_t leased = 0, over = 0, kept = 0;
        uint32_t keepers = 0;
        for (unsigned i = 0; i < setup.stores; ++i) {
            const Store& s = w.stores[i];
            leased += s.lease.bytes;
            over += s.lease.over;
            kept += s.lease.keeps;
            keepers += s.lease.keeps != 0;
            require(awake(i) || s.lease.unused.v == s.lease.bytes - std::min<uint64_t>(s.lease.bytes, s.live()),
                    "a sleeping owner's figure is what its store does not need for data");
        }
        require(w.budget.leased.v == leased, "conservation: leased is the sum of the leases");
        require(w.budget.overdue.v == over, "conservation: overdue is the sum of what stores hold above their leases");
        require(w.budget.kept.v == kept && w.budget.keepers.v == keepers, "conservation: keepers");
        require(!setup.strict() || live() <= w.budget.limit.v, "noeviction: the server never holds more than its limit");
    }
    std::string pack() const {
        std::string out;
        const auto put = [&](uint64_t v) { out.push_back(char(v)); };
        put(w.budget.limit.v); put(w.budget.leased.v); put(w.budget.overdue.v);
        put(w.budget.kept.v); put(w.budget.full.v);
        for (unsigned i = 0; i < setup.stores; ++i) {
            const Store& s = w.stores[i];
            put(w.asleep[i].v);
            put(s.lease.bytes); put(s.lease.mark); put(s.lease.over); put(s.lease.keeps);
            put(s.lease.unused.v); put(s.published_evictable.v); put(s.count); put(s.lease.rests);
            if (setup.rows) { put(s.garbage); put(s.versions); put(s.lease.leaving.v); }
            out.append(reinterpret_cast<const char*>(s.keys), s.count);
        }
        return out;
    }
};

std::string describe(const World& w, const Setup& setup) {
    char text[256];
    std::snprintf(text, sizeof(text), "limit %llu leased %llu overdue %llu kept %llu/%u%s;",
                  (unsigned long long)w.budget.limit.v, (unsigned long long)w.budget.leased.v,
                  (unsigned long long)w.budget.overdue.v, (unsigned long long)w.budget.kept.v,
                  unsigned(w.budget.keepers.v), w.budget.full.v ? " full" : "");
    std::string out = text;
    for (unsigned i = 0; i < setup.stores; ++i) {
        const Store& s = w.stores[i];
        std::snprintf(text, sizeof(text), " store %u%s: lease %llu mark %llu over %llu keeps %llu room %llu keys", i,
                      w.asleep[setup.owner[i]].v ? " (asleep)" : "",
                      (unsigned long long)s.lease.bytes, (unsigned long long)s.lease.mark,
                      (unsigned long long)s.lease.over, (unsigned long long)s.lease.keeps,
                      (unsigned long long)s.lease.unused.v);
        out += text;
        for (unsigned k = 0; k < s.count; ++k)
            out += " " + std::to_string(s.keys[k] & 0x7f) + (s.keys[k] & kPersistent ? "p" : "");
        if (s.garbage) out += " garbage " + std::to_string(s.garbage);
        if (s.versions) out += " versions " + std::to_string(s.versions);
        out += ";";
    }
    return out;
}

// ---- whole passes, every reachable state -----------------------------------------------------
struct Enough {};      // a rule is out: this setup grows beyond bounds, look in the next one
bool without = false;
struct Search {
    const Setup& setup;
    std::unordered_set<std::string> seen;
    std::deque<World> frontier;
    std::vector<World> kept, tight, beyond;  // samples for the single accesses
    uint64_t steps = 0, refused = 0, lent = 0, evictions = 0, settled = 0, groups = 0;

    explicit Search(const Setup& s) : setup(s) {}
    // A server that has been full, and since then every owner had its turn: all of them sleep,
    // nobody holds headroom, and nobody is given any. What has left is held by readers: bytes that
    // an owner is just giving back count as used for a few instructions (surrender).
    static bool exact(const Model& m) {
        if (m.setup.evicts || !m.w.budget.full.v || m.w.budget.leased.v > m.w.budget.limit.v) return false;
        for (unsigned i = 0; i < m.setup.stores; ++i)
            if (m.awake(i) || m.w.stores[i].lease.unused.v != m.w.stores[i].lease.leaving.v) return false;
        return true;
    }
    void reach(const Model& m) {
        m.check();
        if (!seen.insert(m.pack()).second) return;
        if (seen.size() > 6000000) {
            if (without) throw Enough{};
            std::printf("INCOMPLETE: state limit\n");
            std::exit(2);
        }
        frontier.push_back(m.w);
        if (seen.size() % 13 == 0 && kept.size() < 20000) kept.push_back(m.w);
        if (!exact(m)) return;
        bool garbage = false;  // beyond the lease
        for (const Store& s : m.w.stores) garbage |= s.garbage > s.lease.leaving.v;
        auto& list = garbage ? beyond : tight;
        if (list.size() < 20000) list.push_back(m.w);
    }
    template <class Step>
    void each(const World& from, const std::string& name, Step step) try {
        Choices choices;
        do {
            Model m(setup);
            m.set(from);
            choices.at = 0;
            m.choices = &choices;
            step(m);
            ++steps;
            evictions += m.evicted;
            reach(m);
        } while (choices.next());
    } catch (Broken& b) {
        if (b.what.find(" | ") == std::string::npos) b.what += " | " + name + " from " + describe(from, setup);
        throw;
    }

    // Owners take turns and nobody writes: the debt ends, and it costs no key more than needed.
    void settle(const World& from) try {
        std::array<unsigned, kMaxStores> order{};
        unsigned owners = 0;
        for (unsigned i = 0; i < setup.stores; ++i) owners = std::max(owners, setup.owner[i] + 1);
        for (unsigned i = 0; i < owners; ++i) order[i] = i;
        do {
            Choices choices;
            do {
                Model m(setup);
                m.set(from);
                choices.at = 0;
                m.choices = &choices;
                // What the owners can know: a running owner may not have published yet what it freed.
                unsigned before = 0;
                for (unsigned i = 0; i < setup.stores; ++i) {
                    const Store& s = m.w.stores[i];
                    const uint64_t unused = s.lease.unused.v;
                    before += std::max<unsigned>(s.live(), unsigned(s.lease.bytes - std::min(s.lease.bytes, unused)));
                }
                const unsigned cap = unsigned(m.w.budget.limit.v);
                const unsigned borrower = [&] {
                    for (unsigned i = 0; i < setup.stores; ++i) if (m.w.stores[i].lease.keeps) return i;
                    return kMaxStores;
                }();
                const unsigned others = borrower == kMaxStores ? 0 : m.evictable() - m.w.stores[borrower].evictable();
                // A store may find out that it cannot evict what it took over, and pass it on: that
                // costs a round per store. The last one gives back what a victim larger than the
                // need left over.
                for (unsigned round = 0; round < setup.stores + 2; ++round)
                    for (unsigned i = 0; i < owners; ++i) m.turn(order[i], true);
                m.check();
                ++settled;
                require(!m.w.budget.debt() || !m.evictable(), "a debt ends after a turn of every owner per store, and two more");
                if (before <= cap) require(!m.evicted, "no key goes while the server is within its limit");
                // Not for what it grew by itself beyond that, without a sized command.
                if (before > cap && borrower != kMaxStores &&
                    from.stores[borrower].used() <= from.stores[borrower].lease.bytes &&
                    from.budget.keepers.v == 1 && others >= before - cap)
                    require(!m.evicted_from[borrower], "the store that was lent room keeps its keys while others can pay");
                const unsigned now = m.live(), room = now < cap ? cap - now : 0;
                require(m.w.budget.debt() || m.w.budget.free_bytes() >= room / (setup.stores + 1),
                        "one more turn, and the budget has for anybody an equal part of what the server does not use");
                for (unsigned i = 0; i < setup.stores; ++i) {
                    const Store& s = m.w.stores[i];
                    if (s.used() > s.lease.bytes)
                        require(!setup.evicts || !s.evictable(), "a store above its lease has evicted all it may");
                }
                const unsigned after = m.live();
                require(after <= cap || !setup.evicts || !m.evictable(),
                        "the server is within its limit, or nothing is left to evict");
                group(m, now, cap);
            } while (choices.next());
        } while (std::next_permutation(order.begin(), order.begin() + owners));
    } catch (Broken& b) {
        b.what += " | turns from " + describe(from, setup);
        throw;
    }
    // The same when readers hold what has left, for the whole time.
    void pinned(const World& from) {
        if (setup.evicts || !setup.rows) return;
        Model m(setup);
        m.set(from);
        m.pinned = true;
        for (unsigned round = 0; round < 2; ++round)
            for (unsigned i = 0; i < setup.stores; ++i) m.turn(setup.owner[i], false);
        group(m, m.live(), unsigned(m.w.budget.limit.v));
    }
    // One command with a part for each of two shards, on a server that has been full: the parts
    // run at the same time. If they fit together, neither is refused.
    void group(const Model& at, unsigned now, unsigned cap) {
        if (setup.evicts || !at.w.budget.full.v || setup.owner[0] == setup.owner[1]) return;
        for (uint8_t a : setup.writes) for (uint8_t b : setup.writes) {
            if (now + a + b > cap || at.w.stores[0].count == kMaxKeys || at.w.stores[1].count == kMaxKeys) continue;
            if (cap - now - a >= at.w.budget.split()) continue;  // full no more (take)
            Model m(setup);
            m.set(at.w);
            m.pinned = at.pinned;
            m.begin(1);
            const bool first = m.write(0, a, true), second = m.write(1, b, true);
            ++groups;
            require(first && second, "after the limit was reached, a multi-key write that fits is admitted");
        }
    }

    void run() {
        reach(Model(setup));
        while (!frontier.empty()) {
            const World from = frontier.front();
            frontier.pop_front();
            settle(from);
            pinned(from);
            Model at(setup);
            at.set(from);
            const unsigned used = at.live(), can = at.evictable();
            const uint64_t cap = from.budget.limit.v;
            for (unsigned s = 0; s < setup.stores; ++s) {
                // What running owners hold beside this one, as far as others may not count on it or
                // do not know of it yet.
                unsigned reserved = 0;
                for (unsigned i = 0; i < setup.stores; ++i) {
                    if (setup.owner[i] == setup.owner[s] || !at.awake(i)) continue;
                    // What the others see of it, less the data.
                    const Lease& lease = from.stores[i].lease;
                    reserved += unsigned(lease.bytes + lease.over - std::min(lease.bytes + lease.over, lease.leaving.v)) -
                                std::min(from.stores[i].live(), unsigned(lease.bytes + lease.over - std::min(lease.bytes + lease.over, lease.leaving.v)));
                }
                for (uint8_t key : setup.writes) {
                    if (from.stores[s].count == kMaxKeys) continue;
                    const unsigned size = key & 0x7f;
                    // Within the lease nobody is asked. That is only more than the rule allows for one
                    // pass after a lower limit, when a store writes again what it just deleted.
                    const bool within = from.stores[s].used() + size <= from.stores[s].lease.bytes && !from.budget.debt();
                    each(from, "write " + std::to_string(size) + " to store " + std::to_string(s), [&](Model& m) {
                        const uint64_t leased = m.w.budget.leased.v;
                        const bool admitted = m.write(s, key);
                        refused += !admitted;
                        lent += admitted && m.w.budget.leased.v > leased && m.w.budget.leased.v > cap;
                        if (!admitted) require(!m.evicted, "a refused write has evicted nothing");
                        const bool could = used - can + size <= cap;
                        if (!setup.busy) {
                            require(admitted || !could, "refused only if it would not fit after evicting all that may go");
                            require(!admitted || within || could, "and admitted only if it would");
                            if (admitted && used >= cap && from.stores[s].evictable() + from.stores[s].lease.bytes >=
                                                               from.stores[s].used() + size + m.w.budget.debt())
                                require(m.live() <= used + size, "a store with keys to give makes its own room");
                            if (setup.looks && used + size <= cap)
                                require(!m.evicted, "a write evicts nothing while the server has room for it");
                        } else if (!setup.evicts)
                            require(admitted || used + reserved + size > cap,
                                    "refused only if it would not fit beside what running passes hold");
                    });
                }
                for (unsigned i = 0; i < from.stores[s].count; ++i)
                    if (!i || from.stores[s].keys[i] != from.stores[s].keys[i - 1])
                        for (bool version : {false, true})
                            if (!version || (setup.rows && !from.stores[s].versions))
                                // An owner destroys before a whole limit of garbage waits.
                                if (!setup.rows || from.stores[s].garbage + from.stores[s].versions < cap)
                                each(from, std::string(version ? "transactional " : "") + "delete in store " + std::to_string(s),
                                     [&](Model& m) { m.remove(s, i, version); });
                if (from.stores[s].versions)
                    each(from, "sweep of store " + std::to_string(s), [&](Model& m) { m.sweep(s); });
                if (setup.unsized && used < cap + 1 && from.stores[s].count)
                    each(from, "growth of store " + std::to_string(s), [&](Model& m) {
                        m.begin(setup.owner[s]);
                        ++m.w.stores[s].keys[m.w.stores[s].count - 1];
                        if (!setup.busy) m.sleep(setup.owner[s]);
                    });
            }
            for (unsigned o = 0; o < setup.stores; ++o)
                if (std::find(setup.owner.begin(), setup.owner.begin() + setup.stores, o) !=
                    setup.owner.begin() + setup.stores) {
                    each(from, "turn of owner " + std::to_string(o), [&](Model& m) {
                        m.turn(o, !setup.rows || m.choices->pick(2));
                    });
                    if (setup.busy && !from.asleep[o].v)
                        each(from, "sleep of owner " + std::to_string(o), [&](Model& m) { m.sleep(o); });
                }
            if (setup.limit != setup.other_limit)
                each(from, "CONFIG SET", [&](Model& m) {
                    m.w.budget.limit.v = cap == setup.limit ? setup.other_limit : setup.limit;
                    // FlatStore::configure_maxmemory, on every owner before CONFIG SET answers.
                    for (unsigned i = 0; i < setup.stores; ++i) {
                        if (m.w.budget.debt())
                            m.w.budget.give(m.w.stores[i].lease.surrender(m.w.stores[i].use()));
                        if (!m.awake(i)) m.publish(setup.owner[i]);
                    }
                });
        }
    }
};

// ---- single accesses: two passes of two owners, every order ------------------------------------
struct Fiber {
    ucontext_t context;          // for the start; from then on `at`, which costs no system call
    jmp_buf at;
    std::unique_ptr<char[]> stack{new char[1 << 16]};
    std::function<void()> body;
    const void* word = nullptr;  // the access that comes next
    bool write = false, started = false, done = false;
};
Fiber fibers[2];
jmp_buf scheduler;
int running = -1;
void before_access(const void* word, bool write) {
    Fiber& f = fibers[running];
    f.word = word;
    f.write = write;
    if (!_setjmp(f.at)) _longjmp(scheduler, 1);
}
void fiber_entry() {
    fibers[running].body();
    fibers[running].done = true;
    _longjmp(scheduler, 1);
}
void resume(int which) {
    running = which;
    access_point = before_access;
    if (!_setjmp(scheduler)) {
        Fiber& f = fibers[which];
        if (std::exchange(f.started, true)) _longjmp(f.at, 1);
        setcontext(&f.context);
    }
    access_point = nullptr;
}
void prepare(Fiber& f, std::function<void()> body) {
    f.body = std::move(body);
    f.started = f.done = false;
    getcontext(&f.context);
    f.context.uc_stack.ss_sp = f.stack.get();
    f.context.uc_stack.ss_size = 1 << 16;
    f.context.uc_link = nullptr;
    makecontext(&f.context, fiber_entry, 0);
}

struct Pass {
    std::string name;
    std::function<void(Model&)> run;
    unsigned size = 0;  // of a write
};
std::string word_name(const Model& m, const void* word) {
    const auto is = [&](const auto& atomic) { return word == &atomic.v; };
    const Budget& b = m.w.budget;
    if (is(b.leased)) return "leased";
    if (is(b.limit)) return "limit";
    if (is(b.overdue)) return "overdue";
    if (is(b.kept)) return "kept";
    if (is(b.keepers)) return "keepers";
    if (is(b.full)) return "full";
    for (unsigned i = 0; i < kMaxStores; ++i) {
        const Store& s = m.w.stores[i];
        const char* const what = is(s.lease.unused) ? "room" : is(s.lease.leaving) ? "leaving" :
            is(s.published_evictable) ? "evictable" : is(m.w.asleep[i]) ? "asleep" : nullptr;
        if (what) return what + std::to_string(i);
    }
    return "?";
}
// `switches`: how often the owner that runs may be interrupted while it could go on.
uint64_t interleave(const Setup& setup, const World& from, const Pass& a, const Pass& b, bool fit,
                    unsigned switches) {
    Choices order;
    uint64_t runs = 0;
    do {
        Model m(setup);
        m.set(from);
        m.pinned = fit;
        order.at = 0;
        const Pass* const passes[] = {&a, &b};
        for (int i = 0; i < 2; ++i) {
            prepare(fibers[i], [&m, pass = passes[i]] { pass->run(m); });
            resume(i);  // up to its first access
        }
        // `skip`: this owner's next access was tried before the other's at an earlier point, and
        // nothing that depends on it has happened since. Running it now would repeat an order.
        int skip = -1, last = -1;
        unsigned interrupted = 0;
        bool repeated = false;
        std::vector<std::pair<int, std::pair<const void*, bool>>> trace;
        while (!fibers[0].done || !fibers[1].done) {
            int next;
            if (skip >= 0) next = 1 - skip;
            else if (fibers[0].done || fibers[1].done) next = fibers[0].done;
            else if (last >= 0 && interrupted == switches) next = last;
            else {
                next = int(order.pick(2));
                const bool apart = fibers[0].word != fibers[1].word || (!fibers[0].write && !fibers[1].write);
                if (next == 1 && apart) skip = 0;
            }
            if (fibers[next].done) { repeated = true; break; }
            interrupted += last >= 0 && next != last && !fibers[last].done;
            last = next;
            const void* const word = fibers[next].word;
            const bool write = fibers[next].write;
            trace.push_back({next, {word, write}});
            resume(next);
            if (skip >= 0 && word == fibers[skip].word && (write || fibers[skip].write)) skip = -1;
        }
        running = -1;
        if (repeated) continue;
        ++runs;
        try {
            m.check();
            require(!fit || !(m.refused[0] || m.refused[1]),
                    "in a server that has been full two writes at once are both admitted if they fit together");
        } catch (Broken& broken) {
            broken.what += " | at once: " + a.name + " and " + b.name + " from " + describe(from, setup) + " in the order";
            for (const auto& [who, access] : trace)
                broken.what += std::string(who ? " B:" : " A:") + word_name(m, access.first) + (access.second ? "*" : "");
            throw;
        }
    } while (order.next());
    return runs;
}

struct Result { bool ok; std::string what; };
Result explore(const Setup& setup, unsigned samples, unsigned switches, bool print) {
    Search search(setup);
    uint64_t runs = 0, pairs = 0, fits = 0;
    try {
        search.run();
        for (const auto* from : {&search.kept, &search.tight, &search.beyond})
            for (size_t i = 0; samples && i < from->size(); i += 1 + from->size() / samples) {
                const World& at = (*from)[i];
                std::vector<Pass> passes[2];
                bool room = true;
                for (unsigned o : {0u, 1u}) {
                    // A store of each of two owners: one owner runs one pass at a time.
                    const unsigned s = unsigned(std::find(setup.owner.begin(), setup.owner.end(), o) - setup.owner.begin());
                    room &= at.stores[s].count < kMaxKeys;
                    for (uint8_t key : setup.writes)
                        passes[o].push_back({"write of " + std::to_string(key & 0x7f),
                                             [s, key](Model& m) { m.write(s, key); }, unsigned(key & 0x7f)});
                    passes[o].push_back({"turn", [o](Model& m) { m.turn(o, true); }});
                    if (at.stores[s].count) passes[o].push_back({"delete", [s](Model& m) { m.remove(s, 0); }});
                    if (at.stores[s].versions) passes[o].push_back({"sweep", [s](Model& m) { m.sweep(s); }});
                }
                if (!room) continue;
                Model m(setup);
                m.set(at);
                const uint64_t live = m.live(), cap = at.budget.limit.v;
                for (const Pass& a : passes[0]) for (const Pass& b : passes[1]) {
                    const bool fit = Search::exact(m) && a.size && b.size && live + a.size + b.size <= cap &&
                        cap - live - std::min(a.size, b.size) < at.budget.split();
                    runs += interleave(setup, at, a, b, fit, setup.evicts ? switches : ~0u);
                    ++pairs;
                    fits += fit;
                }
            }
    } catch (const Broken& b) {
        return {false, b.what};
    } catch (const Enough&) {
        return {true, ""};
    }
    if (print) {
        std::printf("%-34s %8zu states %9llu passes %8llu refused %8llu lent %8llu evictions %9llu settlings", setup.name,
                    search.seen.size(), (unsigned long long)search.steps, (unsigned long long)search.refused,
                    (unsigned long long)search.lent, (unsigned long long)search.evictions,
                    (unsigned long long)search.settled);
        if (search.groups) std::printf(" %llu groups", (unsigned long long)search.groups);
        if (runs) std::printf(" %llu orders of %llu pairs, %llu of them fit", (unsigned long long)runs,
                              (unsigned long long)pairs, (unsigned long long)fits);
        std::printf("\n");
        std::fflush(stdout);
    }
    return {true, ""};
}

const std::vector<Setup> setups = {
    // name, stores, owners, limit, other limit, writes, evicts, looks, busy, unsized, rows
    {"noeviction", 2, {0, 1}, 6, 6, {1, 2, 3, 6}, false, true, false, false, false},
    {"noeviction, running owners", 2, {0, 1}, 5, 5, {1, 2}, false, true, true, false, false},
    {"noeviction, rows, running owners", 2, {0, 1}, 3, 3, {1, 2}, false, true, true, false, true},
    {"noeviction, rows", 2, {0, 1}, 4, 4, {1, 2}, false, true, false, false, true},
    {"noeviction, limit moves", 2, {0, 1}, 5, 2, {1, 3}, false, true, false, false, false},
    {"allkeys, 2 owners", 2, {0, 1}, 4, 4, {1, 3, 5}, true, true, false, false, false},
    {"allkeys, limit moves", 2, {0, 1}, 4, 2, {1, 3}, true, true, false, false, false},
    {"allkeys, rows", 2, {0, 1}, 3, 3, {1, 2}, true, true, false, false, true},
    {"allkeys, unsized growth", 2, {0, 1}, 4, 4, {1, 3}, true, true, false, true, false},
    {"allkeys, no look due", 2, {0, 1}, 5, 5, {1, 2, 4}, true, false, false, false, false},
    {"some keys may not go", 2, {0, 1}, 4, 4, {1, 3, 2 | kPersistent}, true, true, false, false, false},
    {"allkeys, running owners", 2, {0, 1}, 3, 3, {1, 2}, true, true, true, false, false},
    {"allkeys, one owner has 2 stores", 3, {0, 0, 1}, 3, 3, {1, 2}, true, true, false, false, false},
    {"noeviction, 3 owners", 3, {0, 1, 2}, 4, 4, {1, 2}, false, true, false, false, false},
    {"noeviction, 3 running owners", 3, {0, 1, 2}, 3, 3, {1, 2}, false, true, true, false, false},
    {"allkeys, 3 owners", 3, {0, 1, 2}, 3, 3, {1, 2}, true, true, false, false, false},
};

}  // namespace

// memory_budget_model [quick | states | "<setup>" | without <rule>] [samples] [interruptions]
int main(int argc, char** argv) {
    const std::string what = argc > 1 ? argv[1] : "";
    const bool states = what == "states", quick = states || what == "quick", one = what == "without";
    const bool all = what.empty() || quick;
    const char* const rule_only = one && argc > 2 ? argv[2] : nullptr;
    const unsigned samples = argc > 2 && !one ? unsigned(std::atoi(argv[2])) : states ? 0 : quick ? 20 : 200;
    const unsigned switches = argc > 3 ? unsigned(std::atoi(argv[3])) : quick ? 2 : 4;
    for (const Setup& setup : setups) {
        // Rows that are destroyed one by one multiply the states: one such setup is enough there.
        const bool large = setup.stores > 2 || (setup.rows && (setup.busy || setup.evicts));
        if (one || (quick && large) || (!all && what != setup.name)) continue;
        const Result r = explore(setup, samples, switches, true);
        if (!r.ok) {
            std::printf("FAIL %s: %s\n", setup.name, r.what.c_str());
            return 1;
        }
    }
    bool needed = true;
    for (int rule = 0; rule < rules::Count && (all || one); ++rule) {
        if (rule_only && std::strcmp(rule_only, rules::names[rule])) continue;
        // The quick run shows only that the search finds what it has to find, of each kind.
        if (quick && !states && rule != rules::DecideFirst && rule != rules::HearOfLoans && rule != rules::ChargeFirst)
            continue;
        rules::off[rule] = without = true;
        Result found{true, ""};
        const char* where = "";
        for (const Setup& setup : setups) {
            if (setup.stores > 2) continue;
            found = explore(setup, rule >= rules::ChargeFirst ? 100 : 0, 2, false);
            where = setup.name;
            if (!found.ok) break;
        }
        rules::off[rule] = false;
        std::printf("without %-20s %s\n", rules::names[rule],
                    found.ok ? "NOTHING BREAKS: the rule is not needed"
                             : (std::string("breaks (") + where + "): " + found.what).c_str());
        std::fflush(stdout);
        needed &= !found.ok;
    }
    std::printf(needed ? "memory_budget_model: ok\n" : "memory_budget_model: FAIL\n");
    return needed ? 0 : 1;
}
