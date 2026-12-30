// U3/U4: production fused fixture, no listener, no scheduler-dependent window.
struct RlHashFixture {
    Fixture<true> f{false, 8, 16, 1, 6, true};
    RlHashFixture() {
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) {
            f.server.thread(tid).publish_read_local_parked(f.server.read_local_epoch());
            auto& loop = f.loops[tid];
            loop.read_local_.impl = std::make_unique<ReadLocalExImpl>();
            auto& lane = loop.read_local_impl();
            require(lane.deferred.init(&f.server, &f.server.thread(tid)), "rlhash real QSBR sink");
            f.server.thread(tid).bind_read_local_retire_sink(*lane.deferred.sink());
            for (auto* shard : f.server.thread(tid).shards()) {
                require(shard->store().hash_view_cache_owner() != nullptr, "rlhash cache boot");
                shard->store().configure_read_local(true, *lane.deferred.sink());
            }
        }
    }
    ~RlHashFixture() {
        for (uint32_t sid = 0; sid < f.server.nshards(); ++sid) f.server.shard(sid).store().hash_view_clear_all();
        for (uint32_t tid = 0; tid < f.server.nthreads(); ++tid) f.loops[tid].read_local_impl().deferred.drain_shutdown();
        for (uint32_t sid = 0; sid < f.server.nshards(); ++sid) f.server.shard(sid).store().configure_read_local(false, {});
    }
    std::string command(const std::vector<std::string>& args) {
        Op op;
        for (const auto& a : args) require(op.push_arg(slice(a)), "rlhash argument storage");
        op.spec = command_lookup(op.cmd_name());
        require(op.spec, "rlhash row lookup");
        op.hash = FlatStore::hash_key(op.key());
        op.shard = f.server.router().shard_of(op.hash);
        op.spec->handler(f.server.shard(op.shard), op);
        return {op.reply.data(), op.reply.size()};
    }
    FlatStore& store(const std::string& key) {
        return f.server.shard(f.server.router().shard_of(FlatStore::hash_key(slice(key)))).store();
    }
    HashReadView* view(const std::string& key) { return store(key).hash_view_acquire(FlatStore::hash_key(slice(key))); }
    void seed(const std::string& key) {
        require(command({"HSET", key, "a", "old", "b", "old"}) == ":2\r\n", "rlhash seed hash");
        warm(key);
    }
    void warm(const std::string& key) {
        command({"HGETALL", key}); command({"HGETALL", key});
        require(view(key) && view(key)->key_hash == FlatStore::hash_key(slice(key)), "rlhash view armed, no skip");
    }
};

static void rlhash_retire() {
    for (const char* path : {"replace", "erase", "lazy-expire", "active-expire", "reheader", "clear",
                             "snapshot-clear", "evict", "atomic-flush", "detached"}) {
        RlHashFixture h;
        const std::string key = h.f.key(h.f.sid());
        h.seed(key);
        auto& store = h.store(key);
        const uint64_t hash = FlatStore::hash_key(slice(key));
        if (!std::strcmp(path, "lazy-expire") || !std::strcmp(path, "active-expire")) {
            require(store.set_expire(hash, slice(key), 2000) == FlatStore::TtlResult::Updated, "rlhash TTL installed");
            h.warm(key);
            store.set_cached_now_ms(3000);
        }
        const KvObj* source = h.view(key)->source;
        require(store.hash_view_cache_owner()->live.load() == 1, "rlhash exact live precondition");
        if (!std::strcmp(path, "replace")) {
            KvObj* replacement = kvobj_new_string(slice(key), Slice("string"));
            require(replacement && store.insert(hash, replacement) == FlatStore::InsertResult::Inserted,
                    "rlhash physical replacement");
        } else if (!std::strcmp(path, "erase")) require(store.erase(hash, slice(key)), "rlhash erase fired");
        else if (!std::strcmp(path, "lazy-expire")) require(!store.find(hash, slice(key)), "rlhash lazy expiry fired");
        else if (!std::strcmp(path, "active-expire")) {
            for (unsigned n = 0; n < 32 && store.size(); ++n) store.active_expire(1024);
            require(!store.size(), "rlhash active expiry fired");
        } else if (!std::strcmp(path, "reheader")) {
            require(store.set_expire(hash, slice(key), 2000) == FlatStore::TtlResult::Updated &&
                        store.find_no_touch(hash, slice(key)) != source, "rlhash reheader replaced source");
        } else if (!std::strcmp(path, "clear")) store.clear();
        else if (!std::strcmp(path, "snapshot-clear")) {
            require(store.snapshot_prepare(1, 1000) == FlatStore::SnapshotWriteResult::Ready &&
                        store.snapshot_mark(h.f.sid(), 1000), "rlhash snapshot armed");
            store.clear_during_snapshot();
        } else if (!std::strcmp(path, "evict")) {
            require(store.configure_maxmemory(true, 1, MaxmemoryPolicy::AllKeysRandom, 64), "rlhash eviction armed");
            store.evict_over_limit();
            require(!store.size(), "rlhash eviction fired");
        } else if (!std::strcmp(path, "detached")) {
            // Exercise the physical detach and its retirement directly, with
            // a live view; H2 must not accidentally prove the missing H1 hook.
            KvObj* detached = store.atomic_exchange_physical_read_local(hash, slice(key), nullptr);
            require(detached == source && h.view(key) && h.view(key)->source == detached,
                    "rlhash detached predecessor still has its live view");
            store.retire_detached_obj_read_local(detached);
            require(!store.size(), "rlhash detached predecessor no longer belongs to the table");
        } else {
            std::atomic<uint64_t> epoch{10}; std::atomic<uint32_t> refs{1}; std::atomic<bool> aborted{false};
            auto* range = store.atomic_install_flush(nullptr, -1, &epoch, &aborted, &refs, 7, h.f.sid());
            require(range && store.atomic_flush_ready(range, UINT64_MAX, UINT64_MAX), "rlhash range ready");
            require(store.atomic_flush_erase(*range), "rlhash range erase fired");
            store.atomic_flush_release(range);
            require(refs.load() == 1, "rlhash range references balanced");
            // FLUSH detaches a generation before the owner withdraws
            // its slots. The view must be unusable throughout the gap.
            require(!store.size() && !store.find_no_touch(hash, slice(key)) &&
                    store.reclaimable_slots() == 1 && h.view(key) && h.view(key)->source == source,
                    "rlhash one hidden source awaiting physical FLUSH retirement");
            for (auto budget = store.capacity(); budget && store.reclaimable_slots(); --budget) {
                uint64_t state, epoch;
                require(store.read_local_sample(hash, state, epoch) != FlatStore::ReadLocalCheck::Safe,
                        "rlhash detached source cannot be captured");
                require(store.reclaim_step(), "rlhash owner visits detached slot");
            }
            require(!store.reclaimable_slots() && !store.foreign_read_key_unsafe(hash),
                    "rlhash last source withdrawn before reopening reads");
        }
        const auto* view = h.view(key);
        require(!view || view->source != source, "rlhash H1/H3 cannot retain a retired source");
        require(!store.hash_view_cache_owner()->live.load() && !store.hash_view_cache_owner()->bytes.load(),
                "rlhash retire gauges balanced");
        std::printf("ARMED rlhash retire %s\n", path);
    }
}

static void rlhash_migrate() {
    for (bool range : {false, true}) {
        RlHashFixture h;
        const int32_t sid = h.f.sid(); const auto key = h.f.key(sid); h.seed(key);
        auto& store = h.store(key); const auto hash = FlatStore::hash_key(slice(key));
        auto* cache = store.hash_view_cache_owner(); auto* view = h.view(key);
        const uint64_t generation = store.read_local_state_acquire();
        auto& old_queue = h.f.loops[h.f.source].read_local_impl().deferred;
        auto& new_queue = h.f.loops[h.f.destination].read_local_impl().deferred;
        const auto old_size = old_queue.size(), new_size = new_queue.size();
        h.f.move(sid, range);
        require(store.hash_view_cache_owner() == cache && h.view(key) == view &&
                    store.read_local_state_acquire() != generation,
                "rlhash cache and source move with the store under a generation edge");
        store.hash_view_drop(hash, HashViewDrop::Write);
        require(old_queue.size() == old_size && new_queue.size() == new_size + 1,
                "rlhash post-migration retirement names only the new owner sink");
        h.warm(key);
        std::printf("ARMED rlhash migration %s\n", range ? "range" : "shard");
    }
}

static void rlhash_publish() {
    for (bool transaction : {false, true}) {
        RlHashFixture h;
        const auto key = h.f.key(h.f.sid()); h.seed(key);
        auto& store = h.store(key); const auto hash = FlatStore::hash_key(slice(key));
        std::atomic<uint64_t> epoch{0}; std::atomic<uint32_t> refs{1}; std::atomic<bool> aborted{false};
        void* entry = nullptr;
        require(transaction ? store.atomic_prepare_transaction(slice(key), hash, 7, &epoch, &refs, &aborted,
                                                                nullptr, entry)
                            : store.atomic_prepare_plain(slice(key), hash, 7, entry), "rlhash publication prepared");
        require(store.foreign_read_key_unsafe(hash), "rlhash publish window open");
        require(!h.view(key), "rlhash H2 must drop before a source can be parked");
        h.command({"HGETALL", key}); h.command({"HGETALL", key});
        require(!h.view(key), "rlhash builder must refuse an undecided key");
        require(static_cast<const HashViewCache*>(store.hash_view_cache_owner())->count(HashViewCounter::RefusedUnsafe) > 0,
                "rlhash unsafe refusal fired");
        store.atomic_discard_plain(entry);
        require(!entry && !store.foreign_read_key_unsafe(hash), "rlhash unpublished record closed");
        h.warm(key);
        std::printf("ARMED rlhash publish %s\n", transaction ? "transaction" : "plain");
    }
    // Exercise the real scatter key span through the group preparation funnel.
    RlHashFixture h;
    auto& f = h.f;
    const std::string a = f.key(f.server.thread(0).shards().front()->id());
    const std::string b = f.key(f.server.thread(1).shards().front()->id());
    h.seed(a); h.seed(b);
    Client writer(-1); f.client(writer);
    Op& op = prepare(writer, {Slice("MSET"), slice(a), Slice("new"), slice(b), Slice("new")}, f.server);
    ScatterDispatch dispatch;
    require(xshard_prepare(f.server, op, f.io.scatter_pool_, f.io_id, writer.id(), dispatch, true, &writer) ==
                ScatterPrepare::Ready, "rlhash scatter prepared");
    std::atomic<uint64_t> epoch{0}; std::atomic<uint32_t> refs{1}; std::atomic<bool> aborted{false};
    for (uint32_t i = 0; i < 2; ++i) {
        const uint64_t hash = xshard_atomic_key_hash(dispatch.state, i);
        auto& store = f.server.shard(f.server.router().shard_of(hash)).store();
        void* entry = store.atomic_prepare_group(dispatch.state, i, 1, &epoch, &refs, &aborted,
                                                 writer.id(), nullptr, UINT64_MAX);
        require(entry && store.foreign_read_key_unsafe(hash) && !store.hash_view_acquire(hash),
                "rlhash group H2 drops its key view");
        store.atomic_discard_group(entry);
    }
    xshard_abandon_unpublished(dispatch.state, f.io.scatter_pool_, f.io_id);
    std::puts("ARMED rlhash publish group");
}

inline static RlHashFixture* rlhash_copy_fixture = nullptr;
inline static std::string rlhash_copy_key;
inline static unsigned rlhash_copy_fired = 0;
static void rlhash_copy_write() {
    ++rlhash_copy_fired;
    require(rlhash_copy_fixture->command({"HSET", rlhash_copy_key, "a", "new", "b", "new"}) == ":0\r\n",
            "rlhash forced writer changes both fields");
}
static void rlhash_copy_window() {
    RlHashFixture h;
    const auto key = h.f.key(h.f.sid()); h.seed(key);
    auto& loop = h.f.loops[h.f.io_id];
    auto& store = h.store(key);
    const auto old_reply = h.command({"HGETALL", key});
    ReadLocalScope pin(*loop.self_, h.f.server);
    auto* old = h.view(key);
    require(old, "rlhash original view armed");
    auto& cache = *store.hash_view_cache_owner();
    const auto index = cache.index(old->key_hash);
    cache.mark_used(index, false);
    auto& server = h.f.server;
    auto* log = server.local_access_log(h.f.io_id, SIZE_MAX);
    require(log && !server.local_access_pending(h.f.source), "rlhash empty access log");
    const auto first = log->committed.next.load();
    Op op;
    require(op.push_arg(Slice("HGETALL")) && op.push_arg(slice(key)), "rlhash local request");
    op.spec = command_lookup(Slice("HGETALL"));
    op.hash = FlatStore::hash_key(slice(key)); op.shard = h.f.server.router().shard_of(op.hash);
    rlhash_copy_fixture = &h; rlhash_copy_key = key; rlhash_copy_fired = 0;
    ExLoop::test_local_read_copied_ = rlhash_copy_write;
    // No memory limit: the drain reserves no report, the reader marks the view itself.
    auto probe = [&] { return loop.prepare_local_hash_read(op); };
    const auto result = probe();
    ExLoop::test_local_read_copied_ = nullptr;
    require(rlhash_copy_fired == 1, "rlhash copy window must fire exactly once");
    require(result.fallback != ReadLocalFallbackReason::None && !op.replied() &&
                h.view(key) != old && !cache.used(index) &&
                log->committed.next.load() == first && !server.local_access_pending(h.f.source),
            "rlhash rejects the replaced view before accounting or exposing bytes");
    // Embedded capacity checks may replace the source even for same-size HSET.
    // H1 drops that view before the post-step can see its used bit; re-admit on
    // owner reads, then require a local reply from the current source.
    h.warm(key);
    const auto next = probe();
    const std::string next_reply(op.reply.data(), op.reply.size());
    require(next.fallback == ReadLocalFallbackReason::None && next_reply != old_reply &&
                log->committed.next.load() == first && !server.local_access_pending(h.f.source) &&
                cache.used(index) && next_reply == h.command({"HGETALL", key}),
            "rlhash next admitted read observes the replacement view");
    require(store.hash_view_present(op.hash), "rlhash parse peek armed");
    store.hash_view_drop(op.hash, HashViewDrop::Write);
    require(probe().fallback == ReadLocalFallbackReason::HashView && !op.replied(),
            "rlhash drop between peek and drain demotes without partial reply");
    h.warm(key);
    auto* matching = store.hash_view_acquire(op.hash);
    require(matching->source == store.find_no_touch(op.hash, slice(key)),
            "rlhash key mismatch schedule retains the exact object pointer");
    matching->key_hash ^= 1;  // simulate a stale slot naming the same recycled address
    require(probe().fallback == ReadLocalFallbackReason::HashView && !op.replied(),
            "rlhash same source with a different key hash is never accepted");
    matching->key_hash = op.hash;
    require(probe().fallback == ReadLocalFallbackReason::None,
            "rlhash restoring both identities admits the same view");
    store.hash_view_acquire(op.hash)->source = nullptr;  // unpublished schedule's deliberate identity fault
    require(probe().fallback == ReadLocalFallbackReason::HashView && !op.replied(),
            "rlhash source mismatch is never accepted");
    std::puts("ARMED rlhash copy-window and peek-to-drain drop");
}

static void rlhash_all(const std::string& which = "all") {
    if (which == "all" || which == "retire") { rlhash_retire(); rlhash_migrate(); }
    if (which == "all" || which == "publish") rlhash_publish();
    if (which == "all" || which == "copy") rlhash_copy_window();
    std::printf("PASS rlhash U3/U4 %s (forced windows fired)\n", which.c_str());
}
