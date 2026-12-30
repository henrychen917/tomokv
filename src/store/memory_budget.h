// memory_budget.h — the one memory budget of the server (docs/design/memory-and-eviction.md).
//
// `maxmemory` is one figure for the whole server. Every shard's store holds a LEASE on part of it:
// bytes that the store may account without asking anybody. A lease changes only on the store's
// owner thread, and only when a command does not fit it or at the owner's maintenance turn. A
// command that fits its lease touches nothing here. Without `maxmemory` nothing here is read.
//
// `limit - leased - overdue` is free. More than the limit leased and overdue is DEBT: the limit was
// lowered, data that was there came under a limit, a collection grew in place, or room was lent.
// Owners work it off at their turns (settle):
// everybody gives back what it does not use, and for what the server really uses above its limit
// the stores above an equal split give what they hold above it, as far as they may evict it. Such
// a store is above its lease until its eviction has freed the bytes; those bytes are OVERDUE.
//
// The shared words are counters: every step is one atomic add or compare-exchange. What the server
// uses is what its stores have leased less what they leave unused of it (`unused`, published by each
// store). `leased` is exact at any time. The figure falls before the bytes go back to the budget,
// and who adds up reads `leased` first, so nothing in use is ever missed. The rules are templates over
// the atomic type so that tests/memory_budget_model.cc can run this very code through every order
// of the steps of several owners, and take each named rule out in turn to show that it is needed.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <utility>

#ifndef TOMO_MEMORY_RULE
#define TOMO_MEMORY_RULE(name) true
#endif

namespace tomo {

template <template <class> class Atomic>
struct BasicMemoryBudget {
    static constexpr auto relaxed = std::memory_order_relaxed;
    // One line: a store that asks, and an owner at its turn, read most of it. Only takes, gives
    // and the changes they cause write it; boot and CONFIG SET write `limit`.
    alignas(64) Atomic<uint64_t> leased{0};
    Atomic<uint64_t> limit{0};    // the live `maxmemory`, 0: none
    Atomic<uint64_t> overdue{0};  // held above their leases, as the stores published it
    // The stores that do not pay the present debt, because they were lent the room or have
    // nothing that may be evicted: the sum of their leases, and how many they are.
    Atomic<uint64_t> kept{0};
    Atomic<uint32_t> keepers{0};
    // The server has been at its limit, and not an equal split has become free since (take).
    Atomic<uint32_t> full{0};
    uint32_t holders = 1;         // the shards

    uint64_t held() const {
        return leased.load(std::memory_order_seq_cst) + overdue.load(std::memory_order_acquire);
    }
    uint64_t free_bytes() const {
        const uint64_t cap = limit.load(relaxed), now = held();
        return now < cap ? cap - now : 0;
    }
    uint64_t debt() const {
        const uint64_t cap = limit.load(relaxed), now = held();
        return cap && now > cap ? now - cap : 0;
    }
    // An equal split of the limit among the shards. Not a quota: a shard may hold more while it
    // is free. It is the measure of who makes room once the server is full.
    uint64_t split() const { return limit.load(relaxed) / holders; }
    // Down to where the others pay a debt: an equal split of what the keepers left. What they
    // hold above it, and what the keepers hold above the limit all by themselves (kept_over),
    // always covers the debt: the sum of (lease - level) is at least leased - kept - (limit -
    // kept).
    uint64_t level() const {
        const uint64_t cap = limit.load(relaxed), taken = kept.load(relaxed);
        const uint32_t apart = keepers.load(relaxed);
        return taken < cap && apart < holders ? (cap - taken) / (holders - apart) : 0;
    }

    // A store is `need` bytes short and has grown by `grown` since it last gave room back. It
    // gets the whole need or nothing: a part would not save it the eviction, and would travel
    // from store to store. On top comes headroom for growth like the last, at most an equal
    // split of what then stays free, and none when not every shard could have a write like this
    // one: so headroom never empties the budget, and shrinks as the server fills. A server that
    // has been full hands out what is needed and no more, until an equal split is free again:
    // there one shard's headroom would be the room that another shard's part of the same command
    // needs.
    uint64_t take(uint64_t need, uint64_t grown) {
        const uint64_t cap = limit.load(relaxed), over = overdue.load(relaxed);
        uint64_t now = leased.load(relaxed);
        for (;;) {
            if (now + over >= cap || cap - now - over < need) {
                if (!full.load(relaxed)) full.store(1, relaxed);
                return 0;
            }
            const uint64_t left = cap - now - over - need, spare = left / holders;
            bool exact = full.load(relaxed) && TOMO_MEMORY_RULE(ExactWhenFull);
            if (exact && left >= split()) {
                full.store(0, relaxed);
                exact = false;
            }
            const uint64_t grant = need + (!exact && spare >= need ? std::min(grown, spare) : 0);
            if (leased.compare_exchange_weak(now, now + grant, relaxed)) return grant;
        }
    }
    // A store holds `bytes` above its lease already. Returns how many of them the leases can
    // take in: no new memory, so what others are overdue does not stand in the way.
    uint64_t cover(uint64_t bytes) {
        const uint64_t cap = limit.load(relaxed);
        uint64_t now = leased.load(relaxed);
        for (;;) {
            if (now >= cap) return 0;
            const uint64_t grant = std::min(bytes, cap - now);
            if (leased.compare_exchange_weak(now, now + grant, relaxed)) return grant;
        }
    }
    void give(uint64_t bytes) { leased.fetch_sub(bytes, std::memory_order_release); }
    // Bytes come under the budget although they may not be free: data that exists already, or
    // room for a write that asks whether it may be lent any. This can make debt.
    void charge(uint64_t bytes) { leased.fetch_add(bytes, std::memory_order_seq_cst); }
    uint64_t kept_over() const {
        const uint64_t cap = limit.load(relaxed), taken = kept.load(relaxed);
        return taken > cap ? taken - cap : 0;
    }
    // Of the bytes that the server uses (`used`), those above the limit for which no store evicts
    // yet. The rest of a debt is headroom on its way back.
    uint64_t uncovered(uint64_t used) const {
        const uint64_t settled = limit.load(relaxed) + overdue.load(relaxed);
        return used > settled ? used - settled : 0;
    }
    // Gives up to `want` bytes of a lease back, as far as the leases are above the limit.
    uint64_t repay(uint64_t want) {
        const uint64_t cap = limit.load(relaxed);
        uint64_t now = leased.load(relaxed);
        for (;;) {
            if (!cap || now <= cap) return 0;
            const uint64_t pay = std::min(want, now - cap);
            if (leased.compare_exchange_weak(now, now - pay, relaxed)) return pay;
        }
    }
};

// Who may write, given what the server uses. One rule for every write and every policy: it is
// refused only if it would not fit after everything that may be evicted is gone.
enum class MemoryVerdict : uint8_t { Spare, Lend, Refuse };
struct MemoryLook {
    uint64_t used = 0;       // what all stores use, without what is on its way out
    uint64_t evictable = 0;  // what the policy could evict of it
    // The write adds `more` bytes. `rest` of them come from its own store's keys, which it will
    // evict; those are among `evictable`, too.
    MemoryVerdict judge(uint64_t limit, uint64_t more, uint64_t rest) const {
        if (used <= limit && more - rest <= limit - used) return MemoryVerdict::Spare;
        const uint64_t kept = used - std::min(used, evictable);
        return kept <= limit && more <= limit - kept ? MemoryVerdict::Lend : MemoryVerdict::Refuse;
    }
};

// The sum of the shards' published figures. `shards` gives for each: unused(i) and leaving(i)
// (BasicMemoryLease), evictable(i), and counted(i): nobody can use its room without hearing of a
// loan first, because the shard is the asking owner's or its owner sleeps. Room that another
// running owner holds counts as free only when `trusting`: when what that owner then uses all the
// same can be evicted for. What is on its way out always counts: its owner hears of the loan
// before it writes on the room that becomes of it (extend, hear). One figure per shard, so what
// moves from the one to the other is never counted twice.
template <class Budget, class Shards>
MemoryLook memory_look(const Budget& budget, const Shards& shards, bool trusting) {
    MemoryLook look;
    look.used = budget.held();
    std::atomic_thread_fence(std::memory_order_seq_cst);  // pairs with ExLoop::hear_of_loans
    for (uint32_t i = 0; i < budget.holders; ++i) {
        const bool counted = trusting || shards.counted(i) || !TOMO_MEMORY_RULE(CountOnSleepers);
        look.used -= std::min(look.used, counted ? shards.unused(i) : shards.leaving(i));
        look.evictable += shards.evictable(i);
    }
    return look;
}

// The budget as an owner's maintenance turn found it, for all the stores it looks at.
struct MemoryTurn {
    uint64_t free = 0;
    bool full = false;       // MemoryBudget::full: the last bytes have to be where they are needed
    bool debt = false;
    bool evicts = false;     // the policy may evict at all
    uint64_t returned = 0;   // what the stores give back, for one update at the end
    bool passed_on = false;  // a store passed debt on to the others: they need a turn of theirs
};

// What a store holds: all bytes that are charged to it, and how many of them are on their way out,
// unlinked and waiting for their destruction.
struct StoreUse {
    uint64_t all = 0, leaving = 0;
    uint64_t data() const { return all - leaving; }
};

// One store's side of the budget. Owner thread only.
template <template <class> class Atomic>
struct BasicMemoryLease {
    using Budget = BasicMemoryBudget<Atomic>;
    static constexpr auto relaxed = std::memory_order_relaxed;
    Budget* budget = nullptr;  // null: a store with a fixed limit of its own, outside any server
    uint64_t bytes = 0;        // the lease
    uint64_t mark = 0;         // what the store held when it last gave its headroom back
    uint64_t over = 0;         // data above the lease, as published in budget->overdue
    uint64_t keeps = 0;        // the lease as counted in budget->kept; 0: no keeper
    uint64_t look_gap = 0;     // keys to evict between two looks at the whole server
    uint64_t look_in = 0;      // and before the next one
    bool rests = false;        // nothing has changed since the last turn, which found it in order
    // What others may count on: the part of the lease that holds no data, and how much of that
    // part is taken by what is leaving. Who looks reads one of the two (memory_look).
    Atomic<uint64_t> unused{0}, leaving{0};

    // What the store holds comes under the budget as it is; that can make debt.
    void join(Budget& to, StoreUse use) {
        budget = &to;
        bytes = mark = use.all;
        budget->charge(use.all);
    }
    void leave() {
        if (!budget) return;
        unused.store(0, relaxed);
        leaving.store(0, relaxed);
        budget->overdue.fetch_sub(over, relaxed);
        budget->give(bytes);
        keep_no_more();
        budget = nullptr;
        bytes = mark = over = look_gap = look_in = 0;
        rests = false;
    }
    // A write needs the store to hold `wanted` bytes in all; it holds `use`. True when the lease
    // covers them. Without eviction only what is freed can pay a debt, so it goes there first:
    // a store must not write again on garbage that others were lent room for.
    // The last free bytes of a full server are for data. There what is leaving gets none of them: it
    // is destroyed first, and if readers hold it (`pinned`) it will go without.
    bool extend(uint64_t wanted, StoreUse use, bool evicts, bool pinned) {
        if (!evicts && TOMO_MEMORY_RULE(PayFirst)) {
            // Garbage that was just destroyed has left the figures (published) before this look at
            // the budget: whoever counted on it has charged the budget before he read them.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (in_debt(use)) return false;
        }
        if (wanted <= bytes) return true;
        const uint64_t data = wanted - std::min(wanted, use.leaving);
        if (use.leaving && TOMO_MEMORY_RULE(DataFirst) && (pinned || budget->full.load(relaxed))) {
            if (!pinned) return false;
            if (data <= bytes) return true;
            wanted = data;
        }
        const uint64_t need = wanted - bytes;
        const uint64_t got = budget->take(need, wanted > mark ? wanted - mark : 0);
        bytes += got;
        if (got) {
            rests = false;
            covered(use, data);
        }
        if (got > need) look_gap = look_in = 0;
        return got != 0;
    }
    // The lease has grown, and the store will hold `data`. Those who add up see the bytes at once,
    // so they have to see at once how many of them garbage takes.
    void covered(StoreUse use, uint64_t data) {
        if (use.leaving && TOMO_MEMORY_RULE(PublishCovered))
            set(leaving, std::min(use.leaving, bytes - std::min(bytes, data)));
    }
    // In debt nobody has headroom: that of a store that asks for more goes back too, or it would
    // write on room that the server does not have.
    bool in_debt(StoreUse use) {
        if (!budget->debt()) return false;
        if (const uint64_t slack = surrender(use)) budget->give(slack);
        return true;
    }
    // Before a store evicts a key it looks whether the server is full at all, or whether others
    // only hold the room as headroom. A look reads every shard's figures. After one that found
    // nothing the store evicts as many keys as there are shards before the next, then twice as
    // many, and so on: the looks cost less than the evictions on any machine, and next to
    // nothing for a cache that stays at its limit. It starts over when the budget had headroom
    // to give, because that is where the headroom of others comes from.
    bool look_due() {
        if (look_in) --look_in;
        return !look_in && TOMO_MEMORY_RULE(LookBeforeEvicting);
    }
    void looked(bool found) {
        look_gap = found ? 0 : std::max<uint64_t>(2 * look_gap, budget->holders);
        look_in = look_gap;
    }
    // Nothing is free: may the write be lent the `need` bytes that its lease lacks for the store's
    // data and the `more` that it adds? `look` tells
    // what the server uses and may evict (MemoryLook); `most`: the most that the caller takes.
    // The bytes come under the budget before the look. So two owners that ask in the same
    // instant see each other's, and an owner that wakes up after its room was counted on sees
    // the debt before it can use that room (hear).
    // Spare: others hold the bytes unused and give them back at their next turn. Lend: somebody
    // has to evict for them. A store that then holds more than an equal split keeps its lease:
    // the value it was lent room for is one of its keys.
    template <class Look>
    MemoryVerdict lend(uint64_t need, StoreUse use, uint64_t more, MemoryVerdict most, Look look) {
        if (TOMO_MEMORY_RULE(ChargeFirst)) budget->charge(need);
        const MemoryVerdict verdict = look();
        looked(verdict == MemoryVerdict::Spare);
        if (!TOMO_MEMORY_RULE(ChargeFirst)) budget->charge(need);
        if (verdict > most) {
            budget->give(need);
            return verdict;
        }
        bytes += need;
        rests = false;
        covered(use, use.data() + more);
        if (verdict == MemoryVerdict::Lend && bytes > budget->split()) keep();
        return verdict;
    }
    // An owner begins a pass, perhaps after a sleep in which others counted on its room: for each
    // of its stores, before any command. True: `returned` has headroom for the budget. Between
    // the end of the sleep and this lies a full fence (ExLoop::hear_of_loans).
    void hear(StoreUse use, uint64_t& returned) {
        if (budget && budget->debt() && TOMO_MEMORY_RULE(HearOfLoans)) returned += surrender(use);
    }
    // For memory_look: at the end of a batch of commands, before a request of its own (lend), and
    // when garbage has been destroyed, before the store uses the room (extend).
    void published(StoreUse use) {
        const uint64_t data = use.data(), free = bytes - std::min(bytes, data);
        const bool moved =
            set(leaving, TOMO_MEMORY_RULE(LeavingInLease) ? std::min(use.leaving, free) : use.leaving) |
            set(unused, free);
        rests = rests && !moved && data <= bytes;
        if (over) publish_over(data);
    }
    // True when it changed.
    static bool set(Atomic<uint64_t>& figure, uint64_t now) {
        if (figure.load(relaxed) == now) return false;
        figure.store(now, std::memory_order_release);
        return true;
    }
    // An owner's turn asks this first: most of its stores have not been touched since the last one.
    // Then settle would change nothing, unless the headroom has to go back after all.
    bool at_rest(const MemoryTurn& turn) const {
        const uint64_t slack = unused.load(relaxed) - leaving.load(relaxed);
        return rests && !turn.debt && slack <= (turn.full ? 0 : turn.free);
    }
    void publish_over(uint64_t data) {
        const uint64_t now = data > bytes ? data - bytes : 0;
        // Unsigned wrap-around makes one add serve both directions.
        if (now != over) budget->overdue.fetch_add(now - over, relaxed);
        over = now;
    }
    // Everything the store does not use. The caller gives it to the budget.
    uint64_t surrender(StoreUse use) {
        if (bytes <= use.all) return 0;
        const uint64_t slack = bytes - use.all;
        set(unused, use.leaving);  // before the bytes go back: nobody may count them twice
        bytes = mark = use.all;
        rests = false;
        return slack;
    }
    // The owner's maintenance turn. The store gives its headroom back when it alone holds more
    // unused bytes than are free for everybody, and when the server has been full; in debt nothing
    // is free. Growth that no command sized is covered while the leases can take it in. For what
    // the server uses above its limit (`in_use()` asks what it uses; only a store that may have to
    // pay does) the store gives what it holds above the level, although it still uses those bytes,
    // but never more than it could evict (`evictable()`). What it turns out not to be able to
    // evict it takes back, and from then on it is a keeper. Keepers give only what they hold above
    // the limit all by themselves. Whatever makes or passes on a debt wakes every owner.
    // True: data above the lease, eviction is due.
    template <class InUse, class Evictable>
    bool settle(StoreUse use, MemoryTurn& turn, InUse in_use, Evictable evictable) {
        const uint64_t data = use.data();
        mark = std::min(mark, use.all);
        if (bytes > use.all && (turn.full || bytes - use.all > turn.free) && TOMO_MEMORY_RULE(ReturnWhenShort))
            turn.returned += surrender(use);
        // What the stores before this one gave back in this turn is there for it.
        if (turn.returned && (turn.debt || data > bytes))
            budget->give(std::exchange(turn.returned, 0));
        if (!turn.debt) {
            if (keeps) keep_no_more();
            if (data > bytes) bytes += budget->cover(data - bytes);
        }
        if (turn.evicts && (turn.debt || data > bytes)) {
            const uint64_t can = evictable();
            if (!can && TOMO_MEMORY_RULE(PassOn)) {
                if (data > bytes || !keeps) turn.passed_on = true;
                if (data > bytes) budget->charge(data - bytes);
                bytes = std::max(bytes, data);
                keep();
            } else if (turn.debt) {
                if (keeps) keep();
                const uint64_t level = budget->level();
                const uint64_t mine = keeps && TOMO_MEMORY_RULE(BorrowerKeeps)
                    ? std::min(bytes, budget->kept_over()) : bytes - std::min(bytes, level);
                if (mine) {
                    const uint64_t due = TOMO_MEMORY_RULE(PayOnlyExcess)
                        ? budget->uncovered(in_use()) : UINT64_MAX;
                    if (due) bytes -= budget->repay(std::min({mine, due, can}));
                    if (keeps) keep();
                }
            }
        }
        publish_over(data);
        published(use);
        rests = !turn.debt && !keeps && data <= bytes;
        return over != 0;
    }
    // Before a store above its lease evicts: the budget may have got room since. True when the
    // lease covers its data; garbage beyond that is destroyed anyway.
    bool cover(StoreUse use) {
        const uint64_t data = use.data();
        if (data > bytes) bytes += budget->cover(data - bytes);
        published(use);
        return data <= bytes;
    }

private:
    // Count the store among the keepers with the lease it has now.
    void keep() {
        if (!bytes) return keep_no_more();  // everything it held is gone
        if (!keeps) budget->keepers.fetch_add(1, relaxed);
        if (bytes != keeps) budget->kept.fetch_add(bytes - keeps, relaxed);
        keeps = bytes;
    }
    void keep_no_more() {
        if (!keeps) return;
        budget->kept.fetch_sub(std::exchange(keeps, 0), relaxed);
        budget->keepers.fetch_sub(1, relaxed);
    }
};

// The order of means for a write that does not fit its store's lease: one order for every kind of
// write, under every policy, whatever the type of the victims. `Means` is the store
// (FlatStore::Admission) or the model:
//   ask(pinned)    does the write fit now, or does the budget cover it (BasicMemoryLease::extend)?
//                  `pinned`: what is still leaving is held by readers
//   free_unused()  one step that costs nobody a key; false when nothing of the kind is left
//   in_debt()      does the server hold more than its limit? Gives this store's headroom back
//   short_by()     bytes missing now, without what is leaving
//   evictable()    bytes this store's own keys could give, beside the key that is written
//   only_own()     bytes that only they can give: with them it would hold more than the limit
//   lend(rest, most)  have all but `rest` of the missing bytes lent, if the server has them unused
//                  or, as far as `most` goes, may evict for them; `rest`: this store evicts itself
//                  (BasicMemoryLease::lend). The verdict; lent if it is not above `most`
//   look_due()     is it time to look before the next eviction (BasicMemoryLease::look_due)?
//   evict_one()    evict one key; false when none may go
// The decision comes before the first eviction, so a write that is refused has cost no key.
template <class Means>
bool memory_admit(Means& m) {
    const auto fits = [&] {
        if (m.ask(false)) return true;
        while (m.free_unused())
            if (m.ask(false)) return true;
        return m.ask(true);
    };
    if (fits()) return true;
    const bool debt = m.in_debt();
    const uint64_t can = m.evictable(), rest = m.only_own();
    if (rest > can && TOMO_MEMORY_RULE(DecideFirst)) return false;
    const bool own = m.short_by() <= can;  // this store's keys can make the room
    // In debt what they give is owed already, so the server is asked then, too.
    if (!own || debt) {
        const MemoryVerdict most = own ? MemoryVerdict::Spare : MemoryVerdict::Lend;
        const MemoryVerdict verdict = m.lend(rest, most);
        if (verdict == MemoryVerdict::Refuse && TOMO_MEMORY_RULE(DecideFirst)) return false;
        if (verdict <= most && !rest) return true;
    }
    for (;;) {
        if (m.look_due() && m.lend(0, MemoryVerdict::Spare) == MemoryVerdict::Spare) return true;
        // Keys that could not go (a transaction or a reader holds them) leave a rest.
        if (!m.evict_one()) return m.lend(0, MemoryVerdict::Lend) != MemoryVerdict::Refuse;
        if (fits()) return true;
    }
}

// Eviction at the owner's turn, for a store above its lease: one step. The budget first (it may have
// got room since the turn began), then a look whether others only hold the room, then a key.
// False: done, or nothing may go.
template <class Means>
bool memory_evict(Means& m) {
    if (m.covered()) return false;
    if (m.look_due() && m.lend(0, MemoryVerdict::Spare) == MemoryVerdict::Spare) return false;
    return m.evict_one();
}

template <class T> using StdAtomic = std::atomic<T>;
using MemoryBudget = BasicMemoryBudget<StdAtomic>;
using MemoryLease = BasicMemoryLease<StdAtomic>;
static_assert(sizeof(MemoryBudget) == 64);

// What an owner thread can do for a store of its own that is short, beyond that store. Bound by
// the executor for the tenure of its loop; a store without an executor (a unit fixture) has none.
// release: free `need` bytes that cost nobody a key: headroom and garbage of everything else this
//   owner holds, and with read-local what has passed its readers. `wait`: also wait for the
//   readers that hold the rest. True when there may be more room now: asking again is worth it.
// lend: BasicMemoryLease::lend for `lease`, with a look at the figures that all shards published;
//   wakes the owners that have something to give back or to evict.
struct MemoryAsk {
    uint64_t need = 0;  // bytes that the lease lacks, without `rest`
    uint64_t more = 0;  // bytes that the write adds to the server
    uint64_t rest = 0;  // of them: what the asking store evicts for itself
    uint64_t keep = 0;  // bytes of that store that may not be evicted (the key that is written)
    StoreUse use{};     // what that store holds
};
struct OwnerMemoryHook {
    void* owner = nullptr;
    bool (*release)(void* owner, const void* store, uint64_t need, bool wait) = nullptr;
    MemoryVerdict (*lend)(void* owner, MemoryLease& lease, const MemoryAsk& ask,
                          MemoryVerdict most) = nullptr;
};
inline constinit thread_local OwnerMemoryHook owner_memory_hook{};

}  // namespace tomo
