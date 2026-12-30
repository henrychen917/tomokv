// POOL20: one per-IO read-cut floor slot, several pools. An EXEC state's private scatter_pool
// (multi.inc, MultiExecState::scatter_pool) registered its children's cuts (the strict RANDOMKEY and
// PFCOUNT children) on the connection's IO thread, beside that IO's own pool (bare scatter readers,
// the EXEC states' own cuts, plain read holds). Children register none any more
// (tests/exec_childcut_model.py); the rows hold for any second pool of an IO. Both pools used
// to publish their own minimum into Server::atomic_read_floors_[io], last writer wins, so a pool's
// newer cut, or its drain to UINT64_MAX, lifted the slot over a cut the other pool still held, and
// the other pool republished only when its own minimum changed. A claimed strict reader reads at its
// claim cut without waiting for decided records above M (multi.inc, multi_touch_key), so only that
// floor keeps collapse off the versions it still needs. The strict engine now keeps the slot at the
// minimum over every pool of the IO (atomics_glue.inc, publish_snapshot_floor). The rows drive the
// production register/unregister path with the IO's pool and private pools of the same IO and check
// the INVARIANT the floor relies on: while any pool of an IO holds a cut, the IO's published floor
// (Server::atomic_read_floor) is at or below that cut's floor; it returns to UINT64_MAX only when no
// pool holds one. Negative-control: a fixture built with -DTOMO_POOL20_NC_LAST_WRITER (the
// last-writer slot) fails every row on its first raise.
//   pool20-floor-raise   the IO pool holds an older cut; a private pool registers a newer one and
//                        then drains (the slot must stay at the IO pool's floor both times)
//   pool20-floor-child   a private pool holds an older cut; the IO pool registers a newer one and
//                        then drains (the slot must stay at the private pool's floor both times)
//   pool20-floor-three   the IO pool and two private pools, registered oldest first and drained in
//                        an order that raises the minimum each time it changes hands
//   pool20-floor-collapse  the store-level consequence: a reader's cut in the IO pool, a newer
//                        version of its key, a private pool's cut above that version, owner cleanup at
//                        the published floor; the reader must still resolve the version at its cut
#if TOMO_STRICT_BUILD
static void pool20_require_floor(Server& server, uint64_t want, const char* what) {
    const uint64_t got = server.atomic_read_floor();
    if (got != want)
        std::printf("pool20 %s: floor %llu, want %llu\n", what, static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    require(got == want, what);
}
// Registers `cut` in `pool` at the current M after `commits` more tickets; returns its floor.
static uint64_t pool20_register(Server& server, ScatterArenaPool& pool, SnapshotCut& cut,
                                uint32_t io, uint32_t commits) {
    for (uint32_t i = 0; i < commits; ++i) server.atomic_commit();
    cut.snapshot = server.atomic_snapshot();
    require(pool.register_snapshot(server, &cut, io), "pool20 register a cut");
    return cut.snapshot + 1;  // register_snapshot may adopt a confirmed newer cut
}
static void pool20_floor_row(const std::string& row) {
    Strict3 s;
    Server& server = s.f.server;
    auto& io_pool = s.f.io.scatter_pool_;
    const uint32_t io = s.f.io_id;
    pool20_require_floor(server, UINT64_MAX, "pool20 no read cut is registered at the start");
    if (row == "pool20-floor-raise") {
        ScatterArenaPool exec_pool;  // an EXEC state's private pool on the same IO
        SnapshotCut reader, child;
        const uint64_t floor = pool20_register(server, io_pool, reader, io, 0);
        pool20_require_floor(server, floor, "pool20 the IO pool's cut is published");
        const uint64_t newer = pool20_register(server, exec_pool, child, io, 3);
        require(newer > floor, "pool20 the private pool's cut is newer");
        pool20_require_floor(server, floor, "pool20 a private pool's newer cut keeps the IO pool's floor");
        exec_pool.unregister_snapshot(server, &child, io);
        pool20_require_floor(server, floor, "pool20 a private pool's drain keeps the IO pool's floor");
        io_pool.unregister_snapshot(server, &reader, io);
    } else if (row == "pool20-floor-child") {
        ScatterArenaPool exec_pool;
        SnapshotCut child, reader;
        const uint64_t floor = pool20_register(server, exec_pool, child, io, 0);
        pool20_require_floor(server, floor, "pool20 the private pool's cut is published");
        const uint64_t newer = pool20_register(server, io_pool, reader, io, 3);
        require(newer > floor, "pool20 the IO pool's cut is newer");
        pool20_require_floor(server, floor, "pool20 the IO pool's newer cut keeps the private pool's floor");
        io_pool.unregister_snapshot(server, &reader, io);
        pool20_require_floor(server, floor, "pool20 the IO pool's drain keeps the private pool's floor");
        exec_pool.unregister_snapshot(server, &child, io);
    } else {
        ScatterArenaPool first_exec, second_exec;
        SnapshotCut a, b, c;
        const uint64_t fa = pool20_register(server, first_exec, a, io, 0);
        const uint64_t fb = pool20_register(server, io_pool, b, io, 2);
        const uint64_t fc = pool20_register(server, second_exec, c, io, 2);
        require(fa < fb && fb < fc, "pool20 three cuts, oldest first");
        pool20_require_floor(server, fa, "pool20 three pools publish the oldest cut");
        first_exec.unregister_snapshot(server, &a, io);
        pool20_require_floor(server, fb, "pool20 the oldest leaves: the IO pool's cut is the floor");
        io_pool.unregister_snapshot(server, &b, io);
        pool20_require_floor(server, fc, "pool20 the IO pool leaves: the second private pool's cut");
        second_exec.unregister_snapshot(server, &c, io);
    }
    pool20_require_floor(server, UINT64_MAX, "pool20 no pool holds a cut: no floor");
    std::printf("ARMED %s PASS\n", row.c_str());
}
// pool20-floor-collapse: the store-level consequence. A reader holds a cut in the IO's pool; a
// writer installs a newer version of a key the reader still has to read (its ticket above the
// reader's cut, so the reader needs the parked predecessor); an EXEC state's private pool on the
// same IO then registers a cut above that ticket. Owner cleanup runs with the published floor and the
// reader resolves the key at its cut: it must still see the predecessor. With the last-writer slot
// (negative-control) the private pool's floor is the published one, cleanup collapses the writer's
// record and frees the predecessor, and the reader at its cut sees the writer's value.
static void pool20_collapse_row() {
    Strict3 s;
    Server& server = s.f.server;
    auto& io_pool = s.f.io.scatter_pool_;
    const uint32_t io = s.f.io_id;
    Shard& shard = *s.f.server.thread(0).shards().front();
    FlatStore& store = shard.store();
    const Slice key = slice(s.keys[0]);
    const uint64_t hash = FlatStore::hash_key(key);
    KvObj* const before = store.find(hash, key);
    require(before != nullptr, "pool20 the key exists before the write");
    SnapshotCut reader, child;
    pool20_register(server, io_pool, reader, io, 0);
    const uint64_t cut = reader.snapshot;
    void* entry = nullptr;
    KvObj* value = xshard_make_string(key, Slice("1"));
    require(value != nullptr, "pool20 the writer's value");
    require(store.atomic_prepare_plain(key, hash, 0, entry), "pool20 the writer's record");
    const uint64_t ticket = server.atomic_commit_reserve();
    store.atomic_install_plain(hash, key, entry, value, ticket);
    store.atomic_clear_read_epoch();
    server.atomic_commit_publish(ticket);
    require(ticket > cut && server.atomic_snapshot() >= ticket, "pool20 the write is visible above the cut");
    ScatterArenaPool exec_pool;  // an EXEC state's private pool on the same IO
    const uint64_t newer = pool20_register(server, exec_pool, child, io, 1);
    require(newer > ticket + 1, "pool20 the private pool's cut is above the write");
    std::fprintf(stderr, "pool20 collapse: reader cut %llu, write ticket %llu, private cut %llu, floor %llu\n",
                 static_cast<unsigned long long>(cut), static_cast<unsigned long long>(ticket),
                 static_cast<unsigned long long>(child.snapshot),
                 static_cast<unsigned long long>(server.atomic_read_floor()));
    xshard_cleanup_shard(server, shard, 32);
    KvObj* const seen = store.atomic_resolve(hash, key, cut);
    std::fprintf(stderr, "pool20 collapse: the reader at cut %llu resolves %s\n",
                 static_cast<unsigned long long>(cut),
                 seen == before ? "the version at its cut" : "a version committed after its cut");
    require(seen == before, "pool20 cleanup keeps the version a registered reader still needs");
    exec_pool.unregister_snapshot(server, &child, io);
    io_pool.unregister_snapshot(server, &reader, io);
    pool20_require_floor(server, UINT64_MAX, "pool20 no pool holds a cut: no floor");
    std::printf("ARMED pool20-floor-collapse PASS\n");
}
static void pool20_floor_all(const std::string& row) {
    for (const char* name : {"pool20-floor-raise", "pool20-floor-child", "pool20-floor-three"})
        if (row == "pool20-floor" || row == name) pool20_floor_row(name);
    if (row == "pool20-floor" || row == "pool20-floor-collapse") pool20_collapse_row();
}
#else
static void pool20_floor_all(const std::string& row) {
    // The default engine registers no cut in a private pool (xshard.h, POOL20); the rows pin the
    // strict engine's per-IO minimum.
    std::printf("pool20 row %s: strict engine only\n", row.c_str());
    require(false, "pool20 rows run in the strict fixtures");
}
#endif
