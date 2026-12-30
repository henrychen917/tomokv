// One memory budget for the server (docs/design/memory-and-eviction.md), on the real FlatStore without a server:
// several stores hold leases on one MemoryBudget, as the shards of a server do.
//
// Before, `maxmemory` was cut into one fixed quota per shard, and each case below failed in its
// own way: a value larger than the quota was refused on an empty server, a store could not use
// the room of another, and a write that was going to be refused evicted keys first.
#define main store_regression_original_main
#include "store_regression.cc"
#undef main

namespace {

constexpr uint64_t KiB = 1024, MiB = 1024 * KiB;

bool try_put(FlatStore& s, const std::string& key, const std::string& value) {
    KvObj* o = string_object(key, value);
    if (s.insert(hash(key), o) == FlatStore::InsertResult::Inserted) return true;
    kvobj_free(o);
    return false;
}
bool drop(FlatStore& s, const std::string& key) { return s.erase(hash(key), slice(key)); }
bool has(FlatStore& s, const std::string& key) {
    return s.find_no_touch(hash(key), slice(key)) != nullptr;
}
std::string bytes(uint64_t n, char c = 'v') { return std::string(n, c); }

// A server without threads: a budget, stores, and what ExLoop does for them. `mine` are the stores
// of the owner that runs now; the others belong to owners that are asleep.
struct Fixture {
    MemoryBudget budget;
    std::vector<FlatStore*> stores, mine;
    MaxmemoryPolicy policy;
    unsigned looks = 0, wakes = 0;
    const OwnerMemoryHook before = owner_memory_hook;

    Fixture(uint64_t limit, MaxmemoryPolicy policy, std::vector<FlatStore*> all, uint32_t shards = 0)
        : stores(all), mine(all), policy(policy) {
        budget.limit.store(limit);
        budget.holders = shards ? shards : uint32_t(all.size());
        for (FlatStore* s : stores) {
            s->set_cached_now_ms(1000);
            s->configure_maxmemory(true, budget, policy, 5);
        }
        owner_memory_hook = {this,
            [](void* self, const void* asking, uint64_t, bool wait) {
                auto& f = *static_cast<Fixture*>(self);
                uint64_t returned = 0;
                for (FlatStore* s : f.mine) if (!wait && s != asking) returned += s->lease_surrender();
                if (returned) f.budget.give(returned);
                return returned != 0;
            },
            [](void* self, MemoryLease& lease, const MemoryAsk& ask, MemoryVerdict most) {
                auto& f = *static_cast<Fixture*>(self);
                ++f.looks;
                const auto verdict = lease.lend(ask.need, ask.use, ask.more, most, [&] {
                    MemoryLook look = f.look();
                    look.used -= std::min(look.used, ask.need);
                    look.evictable -= std::min(look.evictable, ask.keep);
                    return look.judge(f.budget.limit.load(), ask.more, ask.rest);
                });
                f.wakes += verdict <= most;
                return verdict;
            }};
    }
    ~Fixture() {
        owner_memory_hook = before;
        for (FlatStore* s : stores) s->configure_maxmemory(false, budget, policy, 5);
        require(!budget.leased.load() && !budget.overdue.load() && !budget.kept.load() &&
                    !budget.keepers.load(),
                "conservation: nothing is left in the budget when every store has left it");
    }
    // Server::memory_look. The other owners are asleep: what their stores leave unused counts.
    struct Shards {
        const std::vector<FlatStore*>& stores;
        bool counted(uint32_t) const { return true; }
        uint64_t unused(uint32_t i) const { return i < stores.size() ? stores[i]->published_unused() : 0; }
        uint64_t leaving(uint32_t i) const { return i < stores.size() ? stores[i]->published_leaving() : 0; }
        uint64_t evictable(uint32_t i) const { return i < stores.size() ? stores[i]->published_evictable() : 0; }
    };
    MemoryLook look() {
        for (FlatStore* s : stores) s->lease_published();
        return memory_look(budget, Shards{stores}, policy != MaxmemoryPolicy::NoEviction);
    }
    uint64_t used() const {
        uint64_t n = 0;
        for (FlatStore* s : stores) n += s->accounted_bytes();
        return n;
    }
    uint64_t loans() const {
        uint64_t n = 0;
        for (FlatStore* s : stores) n += s->lease_loans();
        return n;
    }
    // One maintenance turn of an owner of these stores (ExLoop::spend_maintenance).
    void turn(std::vector<FlatStore*> of) {
        uint64_t heard = 0;
        if (budget.debt()) for (FlatStore* s : of) s->lease_hear(heard);
        if (heard) budget.give(heard);
        MemoryTurn found;
        found.free = budget.free_bytes();
        found.full = budget.full.load();
        found.debt = budget.debt() != 0;
        found.evicts = policy != MaxmemoryPolicy::NoEviction;
        std::vector<FlatStore*> due;
        for (FlatStore* s : of) s->lease_published();  // Shard::publish_size, after the last batch
        for (FlatStore* s : of)
            if (!s->memory_at_rest(found, found.full ? 0 : found.free / budget.holders) && s->lease_settle(found, [&] { return look().used; })) due.push_back(s);
        if (found.returned) budget.give(found.returned);
        for (FlatStore* s : due)
            for (uint64_t tour = s->capacity(); s->eviction_due();) {
                const uint64_t left = tour;
                const bool evicted = s->evict_over_limit(&tour);
                if (!evicted && (!tour || tour == left)) break;
                if (evicted) tour = s->capacity();
            }
    }
    void turns(int rounds = 1) { while (rounds--) for (FlatStore* s : stores) turn({s}); }
};

// STORE.2 T1: a value above maxmemory / shards on a server that is nearly empty.
void value_above_an_equal_split() {
    FlatStore a, b;
    Fixture f(8 * MiB, MaxmemoryPolicy::NoEviction, {&a, &b}, 32);  // an equal split is 256 KiB
    require(try_put(a, "big", bytes(MiB)), "1 MiB value at 0% of an 8 MiB limit");
    require(try_put(b, "bigger", bytes(5 * MiB)), "5 MiB value at 13% use");
    require(!try_put(a, "third", bytes(3 * MiB)), "refused when the server, not a shard, is at its limit");
    require(try_put(a, "fits", bytes(MiB)), "what is free anywhere can be used");
    require(f.used() <= f.budget.limit.load(), "never above the limit");
}

// A lease follows the demand the owner measured, and comes back when others need the room.
void lease_follows_demand() {
    FlatStore a, idle, large;
    Fixture f(64 * MiB, MaxmemoryPolicy::NoEviction, {&a, &idle, &large}, 32);
    const std::string value = bytes(64);
    for (uint32_t i = 0; i < 10000; ++i) {
        require(try_put(a, "k" + std::to_string(i), value), "growth below the limit");
        if (i % 50 == 0) f.turns();
    }
    require(a.lease_grants() <= 24, "10,000 inserts in 200 passes: a growing store asks ever more rarely");
    require(!idle.lease_grants() && !idle.lease_bytes(), "a store that is not written holds nothing");
    const uint64_t slack = a.lease_bytes() - a.accounted_bytes();
    require(slack, "a growing store keeps its headroom");
    for (uint32_t i = 0; f.budget.free_bytes() >= slack; ++i)
        require(try_put(large, "large" + std::to_string(i), bytes(256 * KiB)), "fits");
    f.turn({&a});
    require(a.lease_bytes() == a.accounted_bytes(), "it goes back when less than that is free for everybody");
}

// Room that others hold unused is found before a key goes or a write is refused: that of the same
// owner's other stores at once, that of other owners by looking at what the server really uses.
void headroom_of_others() {
    for (bool sibling : {false, true}) for (auto policy : {MaxmemoryPolicy::NoEviction, MaxmemoryPolicy::AllKeysLru}) {
        FlatStore a, b;
        Fixture f(MiB, policy, {&a, &b}, 1);
        for (uint32_t i = 0; i < 200 && a.lease_bytes() - a.accounted_bytes() < 200 * KiB; ++i)
            require(try_put(a, "a" + std::to_string(i), bytes(2 * KiB)), "burst");
        const uint64_t headroom = a.lease_bytes() - a.accounted_bytes();
        require(headroom >= 200 * KiB, "fixture: the burst left the first store with headroom");
        if (!sibling) f.mine = {&b};
        deletes.clear();
        uint32_t stored = 0;
        while (deletes.empty() && stored < 100 && try_put(b, "b" + std::to_string(stored), bytes(12 * KiB))) ++stored;
        require(MiB - f.used() < 26 * KiB, "nothing was evicted or refused while the server had room for two more");
        require(sibling || (f.loans() && f.wakes), "the other owner was lent against, and woken");
        f.turns(2);
        require(!f.budget.debt() && f.used() <= MiB, "its next turn gives the headroom back; nobody pays");
    }
}

// cmddata1.1 T22b: a write that is refused has cost no key. A store whose own keys cannot make the
// room is lent it; the stores above an equal split evict for that, and not the one that was lent.
void refused_write_evicts_nothing() {
    FlatStore a, b;
    Fixture f(MiB, MaxmemoryPolicy::AllKeysLru, {&a, &b});  // an equal split is 512 KiB
    for (uint32_t i = 0; i < 50; ++i) require(try_put(a, "a" + std::to_string(i), bytes(KiB)), "small keys");
    f.mine = {&b};
    for (uint32_t i = 0; f.budget.free_bytes() > 8 * KiB || a.lease_bytes() > a.accounted_bytes(); ++i) {
        if (f.budget.free_bytes() > 8 * KiB) require(try_put(b, "b" + std::to_string(i), bytes(4 * KiB)), "fill");
        f.turns();
    }
    f.mine = {&a};
    deletes.clear();
    for (FlatStore* s : f.stores) s->set_cached_now_ms(9000);  // what is written now is the newest
    require(try_put(a, "big", bytes(200 * KiB)) && deletes.empty(), "lent the room, not emptying its own shard");
    require(try_put(a, "huge", bytes(500 * KiB)) && deletes.empty(), "also beyond an equal split");
    require(!try_put(a, "never", bytes(2 * MiB)) && deletes.empty(), "what can never fit is refused, and evicts nothing");
    const uint64_t a_before = a.accounted_bytes();
    f.turns(3);
    require(!f.budget.debt() && f.used() <= MiB, "the debt is worked off, the server is within its limit");
    require(has(a, "huge") && has(a, "big") && a.accounted_bytes() == a_before, "the store that was lent to pays nothing");
    require(try_put(b, "other", bytes(800 * KiB)), "the next store may borrow");
    f.turns(4);
    require(f.used() <= MiB && has(b, "other") && !has(a, "huge"), "and now the first one evicts for it");
}

// A policy that may not evict what a store holds: it pays no debt, and nothing is lent on it.
void only_what_may_be_evicted_counts() {
    FlatStore a, b;
    Fixture f(MiB, MaxmemoryPolicy::VolatileLru, {&a, &b}, 4);
    f.mine = {&b};
    for (uint32_t i = 0; f.budget.free_bytes() > 100 * KiB; ++i)
        require(try_put(b, "b" + std::to_string(i), bytes(4 * KiB)), "keys without a deadline");
    f.mine = {&a};
    deletes.clear();
    require(!try_put(a, "a0", bytes(200 * KiB)) && deletes.empty(), "nothing may go, so it is refused at once");
    for (uint32_t i = 0; i < 20; ++i) put(a, "v" + std::to_string(i), bytes(4 * KiB), INT64_MAX - 1);
    f.turns(2);
    const uint64_t b_before = b.accounted_bytes();
    f.budget.limit.store(MiB - 64 * KiB);
    f.turns(8);
    require(f.used() <= f.budget.limit.load() && b.accounted_bytes() == b_before,
            "the store with keys that may go pays, also when the other one holds far more");
}

// CONFIG SET of a lower limit: the stores above an equal split of it give what they hold above it;
// nothing is evicted beyond that, and a store that is small beside the others keeps its keys.
void lower_limit_is_shared() {
    FlatStore small, large;
    Fixture f(2 * MiB, MaxmemoryPolicy::AllKeysRandom, {&small, &large});
    for (uint32_t i = 0; i < 20; ++i) try_put(small, "s" + std::to_string(i), bytes(4 * KiB));
    for (uint32_t i = 0; i < 300; ++i) try_put(large, "l" + std::to_string(i), bytes(4 * KiB));
    const uint64_t before = small.accounted_bytes();
    f.budget.limit.store(MiB);
    f.turns(3);
    require(small.accounted_bytes() == before && f.used() <= MiB && f.used() + 8 * KiB > MiB,
            "the large store pays, no more than needed; the small one keeps its keys");
    f.budget.limit.store(4 * MiB);
    require(try_put(small, "after", bytes(MiB)), "a raised limit is free at once");
}

// noeviction below what is there: nobody grows before the SERVER is back under its limit, as in
// Redis, also not a store that is small itself.
void no_growth_above_the_limit() {
    FlatStore small, large;
    Fixture f(2 * MiB, MaxmemoryPolicy::NoEviction, {&small, &large});
    for (uint32_t i = 0; i < 20; ++i) try_put(small, "s" + std::to_string(i), bytes(4 * KiB));
    for (uint32_t i = 0; i < 300; ++i) try_put(large, "l" + std::to_string(i), bytes(4 * KiB));
    f.budget.limit.store(MiB);
    f.turns(2);
    drop(small, "s0"), drop(small, "s1");
    f.turns(2);
    require(!try_put(small, "new", bytes(4 * KiB)), "refused while the server is above its limit");
    for (uint32_t i = 0; f.used() + 8 * KiB > MiB; ++i) drop(large, "l" + std::to_string(i));
    require(try_put(small, "new", bytes(4 * KiB)), "admitted once it is under, without waiting for a turn");
}

// The limit arrives over existing data and leaves again (CONFIG SET maxmemory, a shard move).
void limit_comes_and_goes() {
    FlatStore a;
    for (uint32_t i = 0; i < 20; ++i) put(a, "k" + std::to_string(i), bytes(KiB));
    Fixture f(MiB, MaxmemoryPolicy::NoEviction, {&a});
    require(f.budget.leased.load() == a.accounted_bytes(), "existing bytes come under the limit as they are");
    a.configure_maxmemory(true, f.budget, MaxmemoryPolicy::AllKeysLru, 9);
    require(f.budget.leased.load() == a.accounted_bytes(), "a policy change leaves the lease alone");
    a.configure_maxmemory(false, f.budget, MaxmemoryPolicy::NoEviction, 5);
    require(!f.budget.leased.load() && try_put(a, "free", bytes(2 * MiB)), "without a limit there is no lease");
}

// READLOCAL.1: with local readers a replaced value waits for them. It stays charged to its
// store, under the same budget; there is no separate allowance that could refuse the write.
void replaced_values_wait_inside_the_budget() {
    for (bool owner : {false, true}) {
        StoreGrace grace;
        FlatStore s;
        grace.enable(s);
        put(s, "k", bytes(100 * KiB));
        const uint64_t baseline = s.accounted_bytes();
        {
            Fixture f(baseline + 150 * KiB, MaxmemoryPolicy::NoEviction, {&s}, 4);
            require(try_put(s, "k", bytes(100 * KiB, 'b')), "a replacing write far below the limit");
            require(grace.retired.size() == 1 && s.accounted_bytes() >= baseline + 100 * KiB,
                    "the replaced value is charged while its readers may hold it");
            if (owner) {
                owner_memory_hook.owner = &grace;
                owner_memory_hook.release = [](void* context, const void*, uint64_t, bool) {
                    auto& g = *static_cast<StoreGrace*>(context);
                    const bool freed = !g.retired.empty();
                    g.drain();
                    return freed;
                };
                owner_memory_hook.lend = [](void*, MemoryLease&, const MemoryAsk&, MemoryVerdict) { return MemoryVerdict::Refuse; };
            }
            require(try_put(s, "k", bytes(100 * KiB, 'c')),
                    owner ? "what has passed its readers is freed before a refusal"
                          : "what waits for its readers is on its way out: it refuses no write");
            require(!try_put(s, "more", bytes(160 * KiB)), "what will be in use counts");
            grace.drain();
            require(s.accounted_bytes() == baseline, "reclaim returns the charge");
        }
    }
}

// The looks at the whole server get rarer while a cache stays at its limit.
void looks_get_rarer() {
    FlatStore a, b;
    Fixture f(MiB, MaxmemoryPolicy::AllKeysRandom, {&a, &b}, 8);
    uint32_t n = 0;
    while (f.budget.free_bytes() > 8 * KiB) require(try_put(a, "a" + std::to_string(n++), bytes(KiB)), "fill");
    deletes.clear();
    f.looks = 0;
    while (deletes.size() < 4000) require(try_put(a, "a" + std::to_string(n++), bytes(KiB)), "a cache at its limit");
    require(f.looks >= 1 && f.looks <= 12, "4,000 evictions cost about log2(4000 / shards) looks");
}

// STORE.1: an evicted or deleted collection is destroyed row by row. Its bytes come back with the
// rows, and a write that needs them frees rows before a key goes or the write is refused.
KvObj* list_object(const std::string& key, unsigned nodes, uint64_t payload) {
    auto* value = new ListVal;
    for (unsigned i = 0; i < nodes; ++i) {
        auto* node = new ListNode;
        require(node->values.append(slice(bytes(payload))), "a list node");
        node->prev = value->tail;
        if (value->tail) value->tail->next = node;
        else value->head = node;
        value->tail = node;
        value->node_allocation_bytes += good_size(sizeof(*node)) + node->values.capacity_bytes();
    }
    value->promote(CollectionEncoding::Deque, value->node_allocation_bytes, nodes, nodes * payload);
    KvObj* object = kvobj_new_list(slice(key), value);
    require(object != nullptr, "a list");
    return object;
}
bool try_put(FlatStore& s, const std::string& key, KvObj* object) {
    if (s.insert(hash(key), object) == FlatStore::InsertResult::Inserted) return true;
    kvobj_free(object);
    return false;
}
void collections_make_room() {
    {
        FlatStore s;
        Fixture f(2 * MiB, MaxmemoryPolicy::AllKeysRandom, {&s});
        for (uint32_t i = 0; i < 2000; ++i) {
            const std::string key = "l" + std::to_string(i);
            require(try_put(s, key, list_object(key, 1 + i % 40, 512)), "a cache of lists at its limit refuses nothing");
            require(f.used() <= 2 * MiB, "and stays inside the limit");
        }
    }
    FlatStore s;
    Fixture f(4 * MiB, MaxmemoryPolicy::NoEviction, {&s});
    require(try_put(s, "list", list_object("list", 1000, 2 * KiB)), "a large list");
    uint32_t n = 0;
    while (try_put(s, "k" + std::to_string(n), bytes(KiB))) ++n;
    const uint64_t full = s.accounted_bytes();
    require(drop(s, "list") && s.accounted_bytes() == full - FlatStore::kSlotOverheadPerKey &&
                s.reclaim_due() == 1, "a deleted list stays charged until its rows are gone");
    require(try_put(s, "new", bytes(KiB)), "the next write has the room at once");
    require(s.reclaim_due() == 1 && s.accounted_bytes() > full - 16 * KiB,
            "and frees as many rows as it needs, not all of them");
    uint32_t more = 0;
    while (try_put(s, "n" + std::to_string(more), bytes(KiB))) ++more;
    require(!s.reclaim_due() && more > 1500, "the writes behind it get all of it");
    require(f.used() <= 4 * MiB, "inside the limit");
}

// A shard frees garbage for a write to another shard of its owner. No command follows on it then, so
// INFO's figure has to follow by itself.
void what_is_freed_for_others_is_seen() {
    FlatStore s;
    KvObj* list = list_object("list", 100, 100);
    require(s.insert(hash("list"), list) == FlatStore::InsertResult::Inserted && drop(s, "list"), "a deleted list");
    s.publish_retained_bytes();  // Shard::publish_size, after the DEL
    const auto& figure = s.embed_fit_stats().published_retained;
    require(figure.load() > 10000, "waits to be destroyed");
    require(s.reclaim_bytes(UINT64_MAX) && !s.reclaim_due() && !figure.load(), "and is out of the figure when it is");
}

// STORE.3: a capture reads every key as it was at the cut. A key that it is done with can be
// evicted or expire meanwhile; one that it has not reached cannot.
void capture_goes_on_evicting() {
    constexpr uint64_t large = 60 * KiB;
    for (bool armed : {false, true}) {
        StoreGrace grace;
        FlatStore s;
        if (armed) grace.enable(s);
        {
            Fixture f(512 * KiB, MaxmemoryPolicy::AllKeysRandom, {&s});
            std::set<std::string> cut;
            const auto name = [](char tag, uint32_t i) {
                char text[16];
                std::snprintf(text, sizeof text, "%c%07u", tag, i);
                return std::string(text);
            };
            s.set_cached_now_ms(100);
            for (uint32_t i = 0; i < 40; ++i)
                require(s.insert(hash(name('t', i)), string_object(name('t', i), bytes(100), 200)) ==
                            FlatStore::InsertResult::Inserted, "a key with a deadline");
            for (uint32_t i = 0; f.used() + 4 * KiB < 512 * KiB; ++i)
                require(try_put(s, name('k', i), bytes(KiB)), "fill to the limit");
            for (char tag : {'t', 'k'})
                for (uint32_t i = 0; i < 1000; ++i) if (has(s, name(tag, i))) cut.insert(name(tag, i));
            require(s.snapshot_prepare(1, 100) == FlatStore::SnapshotWriteResult::Ready && s.snapshot_mark(0, 100),
                    "marked");
            s.set_cached_now_ms(201);
            deletes.clear();
            std::string image;
            uint32_t written = 0, waited = 0, expired = 0, evicted = 0;
            uint64_t most = 0;
            bool early = true;
            while (s.snapshot_active()) {
                const std::string key = name('n', written);
                const auto gate = s.snapshot_prepare_write(hash(key), slice(key));
                if (gate == FlatStore::SnapshotWriteResult::Ready) {
                    // Also one that is larger than all that the capture is done with.
                    require(try_put(s, key, bytes(written % 20 ? KiB : large)),
                            "a write at the limit during a capture is served");
                    ++written;
                } else {
                    require(gate == FlatStore::SnapshotWriteResult::Pending, "or waits for the capture");
                    ++waited;
                }
                most = std::max(most, f.used());
                s.active_expire(8);
                grace.drain();
                f.turns();
                if (early) require(deletes.empty(), "nothing goes before the capture has read anything");
                early = false;
                s.snapshot_progress(4096, 64);
                if (auto chunk = s.snapshot_take_chunk()) {
                    image.append(reinterpret_cast<const char*>(chunk->bytes.data()), chunk->bytes.size());
                    s.snapshot_handoff_complete();
                }
                for (const auto& key : deletes) (key[0] == 't' ? expired : evicted) += s.snapshot_active();
                deletes.clear();
            }
            require(most <= 512 * KiB + 2 * (large + KiB), "above the limit by no more than a write or two");
            require(!s.snapshot_failed() && written > 50 && evicted > 20, "keys were evicted during the capture");
            require(expired > 0, "keys expired during the capture");
            for (const auto& key : cut) require(image.find(key) != std::string::npos, "the image has every key of the cut");
            require(image.find("n000") == std::string::npos, "and no later one");
            f.turns(2);
            require(f.used() <= 512 * KiB + 2 * KiB * armed, "the limit holds again");
        }
        grace.drain();
    }
}

// cmddata1.18: blocks kept for reuse are no data. They take what the budget has free, as the owner
// measured it at its turn, and go back when the server is full.
void spares_take_what_is_free() {
    FlatStore s;
    Fixture f(MiB, MaxmemoryPolicy::NoEviction, {&s});
    const auto displace = [&] {
        Group g({"a", "b", "c", "d"});
        for (const auto& key : g.state.keys) require(try_put(s, key, bytes(KiB)), "four values");
        g.prepare(s);
        for (uint32_t i = 0; i < 4; ++i) {
            KvObj* o = string_object(g.state.keys[i], bytes(KiB, 'w'));
            // A command asks the store for the block that it builds its value in, and only sizes
            // that are asked for are kept.
            free_sized(s.atomic_acquire_value_block(kvobj_capacity(o)), kvobj_capacity(o));
            require(s.atomic_admit(slice(g.state.keys[i]), o), "a multi-key write over them");
            g.install(s, i, o);
        }
        g.publish(s);
        g.finish(s);
    };
    require(!s.limit_spares(64 * KiB), "nothing to give back yet");
    displace();
    const size_t spare = s.spare_bytes();
    require(spare >= 4 * KiB && spare <= 128 * KiB, "the displaced blocks are kept for reuse");
    require(s.charged_bytes() + spare <= s.accounted_bytes(), "and not charged to the limit");
    for (uint32_t turn = 0; s.limit_spares(0); ++turn) require(turn < 64, "a block of each size per turn");
    require(!s.spare_bytes(), "a full server keeps none");
    displace();
    require(!s.spare_bytes(), "and takes no new ones");
}

// ATOMICS.10, TXN.2, STORE.14: a write is charged what it adds. What it displaces only waits for
// cleanup, and a command that Redis never refuses for memory is never refused.
void charged_what_it_adds() {
    FlatStore s;
    Fixture f(MiB, MaxmemoryPolicy::NoEviction, {&s});
    uint32_t n = 0;
    while (try_put(s, "k" + std::to_string(n), bytes(KiB))) ++n;
    const uint64_t spare = f.budget.free_bytes() + s.lease_bytes() - s.charged_bytes();
    require(spare < 2 * KiB, "full");
    Group g({"k0", "k1", "k2", "k3", "k4", "k5", "k6", "k7"});
    std::vector<KvObj*> values;
    {
        FlatStore::SlotPromise pass(s, 0);
        for (const auto& key : g.state.keys) {
            values.push_back(string_object(key, bytes(KiB, 'w')));
            require(pass && pass.admit(hash(key), slice(key), values.back()), "MSET over eight values of the same size");
        }
        const uint64_t charged = s.charged_bytes(), held = s.accounted_bytes();
        g.prepare(s);
        for (uint32_t i = 0; i < 8; ++i) g.install(s, i, values[i]);
        g.publish(s);
        require(held >= charged + 8 * KiB && s.accounted_bytes() >= s.charged_bytes() + 8 * KiB,
                "the displaced versions are in memory");
    }
    require(s.charged_bytes() <= MiB && drop(s, "k9") && try_put(s, "k9", bytes(KiB)),
            "and do not count while they wait");
    g.finish(s);
    const std::string large = bytes(64 * KiB), key = "k0", fresh = "fresh";
    {
        FlatStore::SlotPromise pass(s, 1);
        KvObj* one = string_object(key, large);
        require(pass && !pass.admit(hash(key), slice(key), one), "a pass that adds more than there is, is refused");
        kvobj_free(one);
        KvObj* two = string_object(fresh, bytes(4 * KiB));
        require(!pass.admit(hash(fresh), slice(fresh), two), "a new key as well");
        kvobj_free(two);
    }
    // Above the limit, as in Redis, only what frees memory goes on.
    f.budget.limit.store(MiB / 2);
    f.turns(2);
    {
        FlatStore::SlotPromise pass(s, 1);
        require(pass && pass.admit(hash(key), slice(key), nullptr), "a delete needs nothing");
        KvObj* two = string_object(fresh, bytes(100));
        require(!pass.admit(hash(fresh), slice(fresh), two), "a new key does");
        s.set_task(false, true);
        require(pass.admit(hash(fresh), slice(fresh), two), "but a command that Redis never refuses may leave one behind");
        s.set_task(false, false);
        s.atomic_unadmit(two);
        kvobj_free(two);
    }
    require(!s.budget_admit(slice(key)), "a command that may grow without saying by how much is refused");
    s.set_task(false, true);
    require(s.budget_admit(slice(key)), "unless Redis never refuses it");
    s.set_task(false, false);
    require(!s.budget_admit(slice(key)), "which is a matter of the command, not of the store");
}

// STORE.5: the search for a victim visits keys that the policy may take, in tables that are not
// larger than their population needs (STORE.8, STORE.9).
// A script asks for room once, when it begins. A store that holds nothing has no lease yet: the
// question is about the limit of the server.
void a_script_begins_on_an_empty_store() {
    FlatStore s, other;
    Fixture f(MiB, MaxmemoryPolicy::NoEviction, {&s, &other});
    require(!s.lease_bytes() && s.script_admit(slice("k")), "no lease, but room");
    uint32_t n = 0;
    while (try_put(other, "k" + std::to_string(n), bytes(KiB))) ++n;
    require(!s.size() && s.script_admit(slice("k")), "full to the last value is not above the limit");
    require(f.budget.debt() == 0, "nobody is above it");
    FlatStore small;
    Fixture g(8, MaxmemoryPolicy::NoEviction, {&small});
    require(!small.script_admit(slice("k")), "a limit that holds no key at all");
    small.set_task(false, false, true);
    require(small.script_admit(slice("k")), "an EXEC that was let in is not asked again");
}

void search_visits_what_may_go() {
    FlatStore s;
    Fixture f(8 * MiB, MaxmemoryPolicy::VolatileLru, {&s});
    auto visited = [&] { return s.calendar_stats().victim_slots.load(); };
    s.set_cached_now_ms(100);
    require(s.insert(hash("only"), string_object("only", bytes(16), 100000)) == FlatStore::InsertResult::Inserted, "one volatile key");
    uint32_t n = 0;
    while (f.used() + KiB < 8 * MiB) require(try_put(s, "p" + std::to_string(n++), bytes(40)), "plain keys");
    uint64_t before = visited();
    for (int i = 0; i < 10; ++i) {
        KvObj* o = string_object("only", bytes(64 * KiB), 100000);
        require(s.insert(hash("only"), o) == FlatStore::InsertResult::MaxmemoryOom, "the only key that may go is the one that is written");
        kvobj_free(o);
    }
    require(visited() == before, "refused without a search");
    for (uint32_t i = 0; i < 20; ++i) {
        drop(s, "p" + std::to_string(i));
        require(s.insert(hash("t" + std::to_string(i)), string_object("t" + std::to_string(i), bytes(40), 100000)) ==
                    FlatStore::InsertResult::Inserted, "a few volatile keys among many");
    }
    before = visited();
    for (uint32_t i = 0; s.expire_count() > 1; ++i)
        require(try_put(s, "q" + std::to_string(i), bytes(40)) || s.expire_count() <= 1, "each makes room for a plain one");
    require(visited() - before <= 21 * 64 * 8, "found in the calendar, not among the plain keys");

    // Capacity follows the population down, whichever way the keys leave.
    FlatStore t;
    for (uint32_t i = 0; i < 50000; ++i)
        require(t.insert(hash("e" + std::to_string(i)), string_object("e" + std::to_string(i), "v", i ? 200 : 100000)) ==
                    FlatStore::InsertResult::Inserted, "keys with a deadline");
    const uint32_t wide = t.capacity();
    const size_t calendar = t.calendar_bytes();
    t.set_cached_now_ms(300);
    for (uint32_t turn = 0; turn < 100000 && t.next_expiry_ms() <= 300; ++turn) {
        const uint32_t was = t.size(), deadlines = t.expire_count();
        t.active_expire(256);
        if (t.size() < was || t.expire_count() < deadlines) t.follow_population();  // Shard::publish_size
    }
    require(t.size() == 1 && t.capacity() <= wide / 256, "the slot table follows its population down");
    require(t.calendar_bytes() < calendar / 64, "and so does the calendar");
    require(has(t, "e0") && t.next_expiry_ms() < INT64_MAX, "the last key and its deadline are there");
}

// STORE.25: a policy that counts something else needs a new score for every key. The owner's maintenance
// walks the table for it in slices, CONFIG SET does not. A limit that is switched on needs none: the bits
// say already that no use was recorded.
void scores_are_reset_in_slices() {
    FlatStore s;
    MemoryBudget budget;
    budget.limit.store(64 * MiB);
    s.set_cached_now_ms(1000);
    for (uint32_t i = 0; i < 10000; ++i) put(s, "k" + std::to_string(i), "v");
    s.configure_maxmemory(true, budget, MaxmemoryPolicy::AllKeysLru, 5);
    require(!s.score_walk_due(), "a limit that is switched on needs no walk");
    s.configure_maxmemory(false, budget, MaxmemoryPolicy::NoEviction, 5);
    s.configure_maxmemory(true, budget, MaxmemoryPolicy::AllKeysLfu, 5);
    while (s.score_walk_due()) s.active_expire(256);
    for (uint32_t i = 10000; i < 20000; ++i) put(s, "k" + std::to_string(i), "v");
    s.for_each([&](KvObj* o) { FlatStoreRegressionTest::score(s, o, 29); });  // a frequency
    const auto stale = [&] {
        uint32_t n = 0;
        s.for_each([&](const KvObj* o) { n += o->eviction_meta() == 29; });
        return n;
    };
    s.configure_maxmemory(true, budget, MaxmemoryPolicy::AllKeysLru, 5);
    require(stale() == 20000 && s.score_walk_due(), "CONFIG SET leaves the walk to the maintenance");
    s.active_expire(256);
    const uint32_t left = stale();
    require(left && left < 20000, "which does a part of it per turn");
    // RESTORE names an idle time. It holds at once, and the walk leaves it.
    KvObj* const restored[] = {put(s, "restored:1", "v"), put(s, "restored:2", "v"), put(s, "restored:3", "v")};
    for (KvObj* o : restored) s.set_restored_score(o, 2048, -1);
    for (KvObj* o : restored) require(s.object_idle_seconds(o) == 2048, "a score that was given during the walk");
    for (uint32_t i = 0; i < 20000; ++i)  // the table grows meanwhile
        require(try_put(s, "n" + std::to_string(i), "w"), "writes go on");
    uint32_t turns = 0;
    while (s.score_walk_due()) { s.active_expire(256); require(++turns < 100000, "the walk ends"); }
    s.set_cached_now_ms(8000);
    uint32_t wrong = 0;
    s.for_each([&](const KvObj* o) { wrong += !o->key().sv().starts_with("restored:") && s.object_idle_seconds(o) > 7; });
    require(!wrong, "every key has a score of the present");
    for (const char* key : {"restored:1", "restored:2", "restored:3"})
        require(s.object_idle_seconds(s.find_no_touch(hash(key), slice(key))) == 2055, "or the one that it was given");
    s.configure_maxmemory(true, budget, MaxmemoryPolicy::AllKeysRandom, 5);
    require(!s.score_walk_due(), "a policy that uses the same score needs no walk");
    s.configure_maxmemory(true, budget, MaxmemoryPolicy::AllKeysLfu, 5);
    require(s.score_walk_due(), "one that does not, does");
    KvObj* const frequent = put(s, "frequent", "v");
    s.set_restored_score(frequent, -1, 12);
    require(s.object_frequency(frequent) == 12 && s.object_frequency(s.find_no_touch(hash("restored:1"), slice("restored:1"))) == 5,
            "a frequency that was given, and the first one for the others");
    while (s.score_walk_due()) s.active_expire(256);
    require(s.object_frequency(s.find_no_touch(hash("frequent"), slice("frequent"))) == 12, "also after the walk");
    s.configure_maxmemory(true, budget, MaxmemoryPolicy::AllKeysLru, 5);
    require(s.score_walk_due(), "back to dates: another walk");
    s.configure_maxmemory(false, budget, MaxmemoryPolicy::NoEviction, 5);
    require(!s.score_walk_due(), "and without a limit nobody asks for scores");
}

}  // namespace

int main() {
    value_above_an_equal_split();
    lease_follows_demand();
    headroom_of_others();
    refused_write_evicts_nothing();
    only_what_may_be_evicted_counts();
    lower_limit_is_shared();
    no_growth_above_the_limit();
    limit_comes_and_goes();
    replaced_values_wait_inside_the_budget();
    looks_get_rarer();
    collections_make_room();
    what_is_freed_for_others_is_seen();
    capture_goes_on_evicting();
    spares_take_what_is_free();
    charged_what_it_adds();
    a_script_begins_on_an_empty_store();
    search_visits_what_may_go();
    scores_are_reset_in_slices();
    std::printf("memory_budget_unit: ok\n");
    return 0;
}
