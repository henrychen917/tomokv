// Included in the scatter engine after ScatterState. RANDOMKEY asks one shard, drawn by the counts
// the owners publish at the end of a batch. A count can lag by that batch, which moves the odds of a
// few keys for as long, and it never proves a shard empty: earlier writes of this connection or a
// parked predecessor can outlive it. Only a shard that shows no key sends the request on.
int32_t randomkey_draw(const uint64_t* weights, uint32_t shards, uint64_t total) {
    if (!total) return -1;
    uint64_t draw = multidb_random(total);
    for (uint32_t sid = 0; sid < shards; ++sid) {
        if (draw < weights[sid]) return static_cast<int32_t>(sid);
        draw -= weights[sid];
    }
    std::abort();
}

[[gnu::noinline]] int32_t randomkey_shard(Server& server, uint8_t physical) {
    uint64_t weights[256];
    uint64_t total = 0;
    const uint32_t shards = server.nshards();
    for (uint32_t sid = 0; sid < shards; ++sid) {
        const Shard& shard = server.shard(sid);
        if constexpr (kSingleDatabase)
            weights[sid] = shard.published_size();
        else
            weights[sid] = static_cast<uint32_t>(shard.store().published_database_counts(physical));
        total += weights[sid];
    }
    return randomkey_draw(weights, shards, total);
}

void randomkey_choose(ScatterState& state, const Op& op) {
    const auto drawn = randomkey_shard(*state.server, op.physical_db);
    state.selected = drawn >= 0 ? drawn : multidb_random(state.server->nshards());
}

void randomkey_begin(ScatterState& state, const Op& op) {
    randomkey_choose(state, op);
    // The deferred read's next wave carries the request on. Unrelated commands gain no RANDOMKEY
    // test in their completion path.
    state.two_hop = true;
    state.nsub = 1;
    state.groups[0].shard = state.selected;
}

// An empty shard sends the same read cut to the next one. Every shard is asked once, also those
// with a published count of zero, before the answer is nil.
[[gnu::noinline]] bool randomkey_next(ScatterState& state) {
    if (state.multi_child) return false;
    ShardGroup& group = state.groups[0];
    if (group.aux && group.aux->randomkey.seen) return false;
    if (++state.probe_retries == state.server->nshards()) return false;
    group.aux->randomkey = FlatStore::RandomKeyCursor{};
    group.shard = (state.selected + state.probe_retries) % state.server->nshards();
    return true;
}

// EXEC keeps every participant, claim and command barrier. Only the mask of
// owners that have to look for a key changes. A read-only unit can draw at
// dispatch. A writer first asks each owner for the count it would publish
// here, after the preceding children. Neither count can prove emptiness.
bool randomkey_child_member(const ScatterState& state, uint32_t sid) {
    if (state.selected == UINT32_MAX) return true;  // gathering counts
    return state.probe_retries ? sid != state.selected : sid == state.selected;
}

// Called by the last owner of a stage, after acquiring its peers' results.
// The next stage runs after multi_execute publishes its mask. A miss asks
// every remaining owner in parallel, so the number of stages is bounded by
// count, draw and fallback regardless of shard count. See docs/design/exec-random.md.
bool randomkey_child_next(ScatterState& state) {
    if (state.nsub == 1 || state.probe_retries || state.aborted.load(std::memory_order_acquire))
        return false;
    if (state.selected == UINT32_MAX) {
        uint64_t weights[256], total = 0;
        for (uint32_t sid = 0; sid < state.nsub; ++sid) {
            weights[sid] = state.groups[sid].random_weight;
            total += weights[sid];
        }
        const auto drawn = randomkey_draw(weights, state.nsub, total);
        state.selected = drawn >= 0 ? drawn : multidb_random(state.nsub);
        state.pending.store(1, std::memory_order_relaxed);
    } else {
        const auto& group = state.groups[state.selected];
        if (!group.aux || group.error != WorkError::None || group.aux->randomkey.seen) return false;
        ++state.probe_retries;
        state.pending.store(state.nsub - 1, std::memory_order_relaxed);
    }
    return true;
}

#if TOMO_STRICT_BUILD
// The owner a standalone strict RANDOMKEY asks in its optimistic attempt; -1 when no shard shows a
// key: then the claimed attempt walks them all (and answers nil for an empty database). IO thread.
int32_t strict_random_probe_pick(Server& server, const Op& op) {
    return randomkey_shard(server, op.physical_db);
}
// Sets order::strict_random_probe_shard around one prepare_commands call (IO thread).
struct StrictRandomProbeScope {
    explicit StrictRandomProbeScope(int32_t shard) { order::strict_random_probe_shard = shard; }
    ~StrictRandomProbeScope() { order::strict_random_probe_shard = -1; }
    StrictRandomProbeScope(const StrictRandomProbeScope&) = delete;
    StrictRandomProbeScope& operator=(const StrictRandomProbeScope&) = delete;
};
#endif
