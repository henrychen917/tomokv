// LAT16: an IO's read-cut floor after a registered cut's snapshot moved up. A single-shard read-only
// unit samples its read cut on its owner and stamps it into its children (multi_execute.inc); a child
// scatter registered at prepare (the bugs15 strict RANDOMKEY probe attempt) is one, so its snapshot
// is larger at unregistration than when it was counted (the EXEC dispatch's stamping and a
// non-atomic pop's retry move registered cuts too, in both engines). The pool counts and removes
// each cut under the floor it was registered with (ScatterArenaPool::RegisteredCut, FIN18: no
// switch, both engines), and the published floor returns to "no reader" (UINT64_MAX) once every cut
// is gone. Negative-control: a fixture built with -DTOMO_LAT16_NC_RECOMPUTE recomputes the cut from
// the moved snapshot at removal (the code before lat16), misses the cached minimum's refcount, and
// the IO keeps publishing the dead registration's floor (every row fails). The rows run in the strict
// fixtures (tests/strictplumb_fixture.mk) and in the default-engine core units.
//   lat16-floor-unregister  one cut, moved up, unregistered
//   lat16-floor-refresh     one cut, moved up, completed and removed by refresh_snapshot_floor
//   lat16-floor-shared      two cuts at the same floor; the first moves up and leaves, the floor
//                           stays at the second's value, then the second leaves
static void lat16_floor_row(const std::string& row) {
    Strict3 s;
    Server& server = s.f.server;
    auto& pool = s.f.io.scatter_pool_;
    const uint32_t io = s.f.io_id;
    require(server.atomic_read_floor() == UINT64_MAX, "lat16 no read cut is registered at the start");
    SnapshotCut a, b;
    a.snapshot = server.atomic_snapshot();
    require(pool.register_snapshot(server, &a, io), "lat16 register the first cut");
    const uint64_t floor = a.snapshot + 1;  // register_snapshot may adopt a confirmed newer cut
    require(server.atomic_read_floor() == floor, "lat16 the IO publishes the registered cut's floor");
    if (row == "lat16-floor-shared") {
        b.snapshot = a.snapshot;
        require(pool.register_snapshot(server, &b, io), "lat16 register the second cut");
        require(server.atomic_read_floor() == floor, "lat16 two cuts share the floor");
    }
    a.snapshot += 5;  // the owner-side resample of a single-shard unit's children
    if (row == "lat16-floor-refresh") {
        a.snapshot_complete.store(true, std::memory_order_release);
        server.note_atomic_snapshot_complete(io);
        require(pool.refresh_snapshot_floor(server, io) == 1, "lat16 the completion refresh runs");
        std::printf("lat16 %s after refresh: floor %llu (registered %llu)\n", row.c_str(),
                    static_cast<unsigned long long>(server.atomic_read_floor()),
                    static_cast<unsigned long long>(floor));
        require(server.atomic_read_floor() == UINT64_MAX, "lat16 a completed moved cut releases the floor");
        pool.unregister_snapshot(server, &a, io);  // clears the registered flag (already removed)
    } else {
        pool.unregister_snapshot(server, &a, io);
        if (row == "lat16-floor-shared") {
            require(server.atomic_read_floor() == floor, "lat16 the second cut still holds the floor");
            pool.unregister_snapshot(server, &b, io);
        }
        std::printf("lat16 %s after unregister: floor %llu (registered %llu)\n", row.c_str(),
                    static_cast<unsigned long long>(server.atomic_read_floor()),
                    static_cast<unsigned long long>(floor));
        require(server.atomic_read_floor() == UINT64_MAX, "lat16 an unregistered moved cut releases the floor");
    }
    std::printf("ARMED %s PASS\n", row.c_str());
}
static void lat16_floor_all(const std::string& row) {
    for (const char* name : {"lat16-floor-unregister", "lat16-floor-refresh", "lat16-floor-shared"})
        if (row == "lat16-floor" || row == name) lat16_floor_row(name);
}
