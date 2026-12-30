// POST invariants for the pool, the worker boundary and the INFO seam.
template<class Classes>
uint64_t physical(const Classes& classes) {
    uint64_t sum = 0;
    for (unsigned i = 0; i < std::size(classes); ++i) sum += classes[i].blocks.load() << i;
    return sum;
}
template<class Classes>
uint64_t allocations(const Classes& classes) {
    uint64_t sum = 0;
    for (auto& c : classes) sum += c.allocations.load();
    return sum;
}

void writes(Server& s) {
    require(arena_layout_bytes(Kind::Mset, 8, 7, 32, true, false, 4, false) == 2048,
            "seven-group MSET8 still fits in 2 KiB");
    ScatterArenaPool pool;
    const auto a = key_on(s, 15, "a"), b = key_on(s, 0, "b");
    for (unsigned n : {8, 32}) {
        std::vector<std::string> args{"MSET"};
        for (unsigned i = 0; i < n; ++i) {
            args.push_back(i < n / 2 ? a : b);
            args.push_back(std::to_string(i));
        }
        {
            Gather g(s, pool, args);
            auto& st = *g.state;
            if (n == 8) require(st.key_order == st.write_order.slots, "short write order in header");
            require(f3_probes == n && st.atomic_write && st.nsub == 2 && st.shard_groups &&
                    st.shard_groups[15] == 1 && st.shard_groups[0] == 0, "MSET group count and map");
            for (unsigned i = 0; i < n; ++i) {
                const auto pos = st.key_order[i];
                const auto& key = st.keys[pos];
                require(pos == (i + n / 2) % n && key.arg == pos * 2 + 1 &&
                        st.groups[i / (n / 2)].membership == atomic_membership_bit(key.hash),
                        "MSET last occurrence order and membership");
            }
            require(s.atomic_inflight() == 1 && s.atomic_apply_inflight() == 1, "one write credit");
        }
        require(!s.atomic_inflight() && !s.atomic_apply_inflight(), "abandon returns both credits");
    }
    pool.trim();
    require(!physical(s.scatter_memory()[0].arena), "write storage released");
}

#if !TOMO_STRICT_BUILD
// A parser head refused at a barrier still has to copy its routes after the
// pool was trimmed. The saved plan must not depend on the old scratch block.
void parked_retry(Server& s, ScatterArenaPool& pool, const std::string& a, const std::string& b) {
    Client client(-1);
    client.set_id(3);
    client.set_ifid_thread(0);
    const std::vector<std::string> args{"MSET", a, "x", b, "y", a, "z"};
    std::string wire = "*" + std::to_string(args.size()) + "\r\n";
    Op op;
    op.reset();
    for (auto& arg : args) {
        wire += bulk(arg);
        const size_t off = wire.size() - 2 - arg.size();
        require(op.push_arg(Slice(client.rbuf() + off, arg.size())), "head arguments");
    }
    std::memcpy(client.rbuf(), wire.data(), wire.size());
    client.commit_read(wire.size());
    op.spec = command_lookup(op.arg(0));
    ScatterDispatch refused;
    ScatterRoom room;
    s.set_snapshot_atomic_barrier(true);
    require(xshard_prepare_head(s, client, op, pool, 0, refused, wire.size(), room) ==
            ScatterPrepare::Backpressure && !refused.state && !s.atomic_inflight() && !room.full &&
            client.has_parked_head(), "a refusal retains only a plan");
    s.set_snapshot_atomic_barrier(false);
    pool.trim();
    auto& row = s.scatter_memory()[0];
    require(!physical(row.arena) && !physical(row.gather), "trim includes late scratch return");
    const auto before = allocations(row.arena);
    Op retry;
    retry.reset();
    uint32_t consumed = 0;
    const char* error = nullptr;
    require(xshard_restore_head(s, client, 0, retry, consumed, UINT32_MAX, &error) && !error &&
            consumed == wire.size() && retry.argc() == args.size(), "restore parked offsets");
    retry.spec = command_lookup(retry.arg(0));
    ScatterDispatch d;
    require(xshard_prepare_head(s, client, retry, pool, 0, d, consumed, room) ==
            ScatterPrepare::Ready && !room.full && d.nshards == 2 && d.state->groups[0].count == 2 &&
            d.state->key_order[1] == 2 && allocations(row.arena) == before + 1,
            "retry has the saved routes and a fresh state only");
    require(s.thread(0).atomic_admission_state().keys == 3, "three positions including duplicate");
    xshard_abandon_unpublished(d.state, pool, 0);
    require(!s.thread(0).atomic_admission_state().keys && !s.atomic_inflight() && !s.atomic_apply_inflight(), "no stranded write credit");
    pool.trim();
}
#endif

void cells(Server& s) {
    ScatterArenaPool pool;
    auto& row = s.scatter_memory()[0];
    const auto a = key_on(s, 0, "a"), b = key_on(s, 1, "b");
    const auto c = key_on(s, 0, "c");
    const std::string fits(128 - sizeof(ValueSlot), 'a'), over(fits.size() + 1, 'b');
    seed(s, a, fits);
    seed(s, b, over);
    {
        Gather g(s, pool, {"MGET", b, a});
        auto& lo = g.state->groups[0];
        auto& hi = g.state->groups[1];
        require(reinterpret_cast<uintptr_t>(&lo) % 64 == 0 &&
                reinterpret_cast<uintptr_t>(lo.cell) % 64 == 0 &&
                reinterpret_cast<uintptr_t>(hi.cell) % 64 == 0 &&
                uintptr_t(hi.cell) + 128 <= uintptr_t(lo.cell), "private cell lines");
        g.execute();
        require(lo.filled && hi.filled && !lo.spill && hi.spill &&
                g.state->values[0].kind == ValueKind::Nil &&
                g.state->values[1].kind == ValueKind::Nil, "only owner cells filled");
        g.wire("*2\r\n" + bulk(over) + bulk(fits));
    }
    seed(s, b, fits);
    {
        Gather g(s, pool, {"MGET", b, a});
        require(g.state->mget.cache && physical(row.gather), "cache primed");
        g.execute();
        require(!g.state->groups[1].spill, "no checkout on a hit even after overflow");
        pool.trim();
        require(!physical(row.gather), "trim drained the idle block with a live directory");
        g.wire("*2\r\n" + bulk(fits) + bulk(fits));
    }
    // Multiple live requests can need the same shard at once. The next
    // equal set must reuse every block. Trim with all the checkouts live.
    seed(s, b, over);
    auto overlap = [&](bool trim) {
        std::vector<std::unique_ptr<Gather>> live;
        for (unsigned i = 0; i < 4; ++i) {
            auto& g = *live.emplace_back(new Gather(s, pool, {"MGET", b, a}));
            g.execute();
            require(g.state->groups[1].spill, "active spill");
        }
        if (trim) pool.trim();
        for (auto& g : live) g->wire("*2\r\n" + bulk(over) + bulk(fits));
    };
    overlap(false);
    const auto before = allocations(row.gather);
    overlap(true);
    require(before == allocations(row.gather) && !physical(row.gather) && !physical(row.arena),
            "all concurrent spills reused and late returns released");

    // A loan before a failed overflow, an untouched suffix and an unposted
    // group. Only the successful borrow may move into the release walk.
    seed(s, a, std::string(s.cfg().zc_min, 'x'));
    seed(s, c, std::string(s.cfg().zc_min - 1, 'y'));
    {
        Gather g(s, pool, {"MGET", a, b, c, a});
        fail_next_array = true;  // allow the borrow registry to grow before the spill
        require(xshard_execute(Task{&g.client, 0, 0, g.state}, s.shard(0), g.request.op,
                                s.worker_of_shard(0)) == ScatterTaskResult::Complete &&
                !fail_next_array && g.state->groups[0].error == WorkError::Oom &&
                !g.state->groups[1].filled && s.shard(0).store().outstanding_borrows() == 1,
                "partial owner armed");
        collect_mget(*g.state);
        require(g.state->values[0].kind == ValueKind::Borrow, "partial borrow preserved");
        for (unsigned i = 1; i < 4; ++i)
            require(g.state->values[i].kind == ValueKind::Nil, "untouched slots stay nil");
        xshard_discard_joined(s, std::exchange(g.state, nullptr), pool, 0);
        require(!s.shard(0).store().outstanding_borrows(), "partial loan returned");
    }
}

void lifetime(Server& s, const std::string& test) {
    IoLoop io;
    auto& pool = CoreConcurrencyTest::bind(io, s);
    auto& row = s.scatter_memory()[0];
    const auto a = key_on(s, 0, "a"), b = key_on(s, 1, "b");
    const auto v = std::string(s.cfg().zc_min - 1, 'v');
    const auto w = std::string(s.cfg().zc_min - 2, 'b');
    seed(s, a, v);
    seed(s, b, w);
    const std::vector<std::string> args{"MGET", a, b, a, b};
    const auto expected = "*4\r\n" + bulk(v) + bulk(w) + bulk(v) + bulk(w);
    auto empty = [&] {
        require(!physical(row.arena) && !physical(row.gather) && !row.deferred_bytes.load(),
                "storage still held at release boundary");
    };
    empty();
    if (test == "growth") {
        {
            Gather g(s, pool, args);
            fail_new_after = 1;
            g.execute();
            WorkError error{};
            require(fail_new_after == -1 && first_error(*g.state, error) && error == WorkError::Oom,
                    "failed block growth reported");
            require(physical(row.gather) && !s.shard(0).store().outstanding_borrows(),
                    "partial chain charged");
        }
        pool.trim();
        return empty();
    }
#if TOMO_STRICT_BUILD
    if (test == "lean") {
        {
            order::strict_lean_request = true;
            Gather stopped(s, pool, args);
            order::strict_lean_request = false;
            stopped.execute();
            require(physical(row.gather), "lean overflow before shutdown");
            strict_lean_reset_values(*stopped.state);
            collect_mget(*stopped.state);
            for (unsigned i = 0; i < stopped.state->key_count; ++i)
                require(stopped.state->values[i].kind == ValueKind::Nil, "no stale strict slot");
            xshard_discard_joined(s, std::exchange(stopped.state, nullptr), pool, 0);
        }
        pool.trim();
        empty();
        order::strict_lean_request = true;
        Gather g(s, pool, args);
        order::strict_lean_request = false;
        require(g.state->strict_lean, "lean path");
        g.execute();
        require(physical(row.gather), "lean arena charged");
        strict_lean_reset_values(*g.state);
        for (unsigned i = 0; i < g.state->nsub; ++i)
            require(g.state->groups[i].spill && !g.state->groups[i].spill->used &&
                    !g.state->groups[i].spill->next, "wave released spills");
        const std::string next(s.cfg().zc_min, 'w');
        seed(s, a, next);
        g.execute();
        require(!s.shard(0).store().outstanding_borrows(), "lean never borrows");
        g.wire("*4\r\n" + bulk(next) + bulk(w) + bulk(next) + bulk(w));
        return;
    }
#endif
    {
        Gather g(s, pool, args);
        if (test == "concurrent") {
            require(s.worker_of_shard(0) != s.worker_of_shard(1), "two owners");
            auto collect = [&](int id) {
                require(xshard_execute(Task{&g.client, 0, id, g.state}, s.shard(id), g.request.op,
                                        s.worker_of_shard(id)) == ScatterTaskResult::Complete, "owner");
            };
            std::thread other(collect, 1);
            collect(0);
            other.join();
        } else g.execute();
        uint64_t total = 0;
        for (unsigned i = 0; i < g.state->nsub; ++i) {
            auto* p = g.state->groups[i].spill;
            require(p && p->next, "spill retained until assembly");
            for (; p; p = p->next) {
                require(malloc_usable_size(p) == p->capacity, "physical gather class");
                total += p->capacity;
            }
        }
        require(physical(row.gather) == total && physical(row.arena) >= malloc_usable_size(g.state),
                "charged live classes");
        g.wire(expected);
        if (test == "pinned") {
            g.state->watch_refs.store(1);
            auto* pin = std::exchange(g.state, nullptr);
            const auto held = malloc_usable_size(pin);
            xshard_destroy(pin, pool, 0);
            require(!pool.reap_deferred() && pool.deferred_waiting() == 1, "reader outstanding");
            pool.reap_deferred();
            require(row.deferred_bytes == held && physical(row.arena) == held &&
                    !physical(row.gather), "idle holds only pinned arena");
            pin->watch_refs.store(0, std::memory_order_release);
            require(pool.reap_deferred() == 1 && !pool.deferred_waiting(), "last pin released");
            return empty();
        }
    }
    const auto ac = allocations(row.arena), gc = allocations(row.gather);
    require(physical(row.arena) && physical(row.gather), "armed retained storage");
    if (test == "memory" || test == "concurrent") {
        {
            Gather g(s, pool, args);
            g.execute();
            g.wire(expected);
            require(ac == allocations(row.arena) && gc == allocations(row.gather),
                    "repeat does not allocate");
            auto report = local(s, {"INFO", "SERVER"});
            for (auto name : {"arena", "gather"}) {
                bool arena = name == std::string_view("arena");
                auto check = [&](const auto& classes) {
                    auto line = [&](std::string suffix, uint64_t n) {
                        std::string metric = "scatter_" + std::string(name) + suffix + ":" +
                                             std::to_string(n) + "\r\n";
                        require(report.find(metric) != std::string::npos, metric.c_str());
                    };
                    line("_bytes", physical(classes));
                    for (unsigned i = 0; i < std::size(classes); ++i) {
                        if (!classes[i].allocations) continue;
                        auto prefix = "_" + std::to_string(size_t{1} << i);
                        line(prefix + "_bytes", classes[i].blocks.load() << i);
                        line(prefix + "_allocations", classes[i].allocations);
                    }
                };
                if (arena) check(row.arena);
                else check(row.gather);
            }
            std::printf("arena=%llu/%llu gather=%llu/%llu\n", (unsigned long long)physical(row.arena),
                        (unsigned long long)ac, (unsigned long long)physical(row.gather),
                        (unsigned long long)gc);
        }
        const auto beat = 1000 / s.client_hz();
        pool.reap_deferred(1000, beat);
        pool.reap_deferred(1000, beat);
        pool.reap_deferred(1000 + beat - 1, beat);
        require(physical(row.arena) && physical(row.gather), "passes before the quiet beat retain blocks");
        {
            Gather g(s, pool, args);
            g.execute();
            g.wire(expected);
        }
        pool.reap_deferred(1000 + beat, beat);
        pool.reap_deferred(1000 + 2 * beat - 1, beat);
        require(physical(row.arena) && physical(row.gather), "new command restarts quiet interval");
        pool.reap_deferred(1000 + 2 * beat, beat);
    } else if (test == "transfer") {
        CoreConcurrencyTest::transfer(io, s);
#if !TOMO_STRICT_BUILD
    } else if (test == "pressure") {
        parked_retry(s, pool, a, b);
#endif
    } else require(false, "unknown case");
    empty();
}

// Keep real F1 claims and F2 cut slots alive across a pool trim. The request
// descriptors and claim keys must survive independently of route scratch.
void claims(Server& s) {
    ScatterArenaPool pool;
    const auto other = key_on(s, 1, "other");
    const auto limit = kTxnClaimsPerShard;
    std::vector<std::string> keys;
    for (unsigned i = 0; i <= limit; ++i)
        keys.push_back(key_on(s, 0, ("claim" + std::to_string(i) + "-").c_str()));
    for (unsigned n : {limit - 1, limit, limit + 1}) {
        Client c(-1);
        c.set_id(1);
        std::vector<std::string> args{"EVAL", "return 1", std::to_string(n + 2)};
        args.insert(args.end(), keys.begin(), keys.begin() + n);
        args.push_back(other);
        args.push_back(keys.front());
        Request r(std::move(args));
        ScatterDispatch d;
        require(xshard_prepare(s, r.op, pool, 0, c.id(), d, true, &c) == ScatterPrepare::Ready,
                "wide script");
        auto& st = *d.state;
        require(st.nsub == 2 && st.groups[0].count == n + 1, "script covers duplicate");
        if (n > limit) {
            fail_new_after = 0;
            require(!script_group_prepare(st, s, 0, r.op) && fail_new_after == -1 &&
                    !st.group_attempt(), "no attached attempt on allocation refusal");
        }
        require(script_group_prepare(st, s, 0, r.op), "script attempt");
        pool.trim();
        require(txn_group_arrive(st, s.shard(0), r.op), "claim arrival");
        const auto& list = st.group_attempt()->claims[0];
        require(list.size() == n, "one claim per distinct key");
        std::vector<std::string_view> actual, expected;
        for (const auto& claim : list) actual.push_back(claim.key.slice().sv());
        for (unsigned i = 0; i < n; ++i) expected.push_back(keys[i]);
        std::sort(actual.begin(), actual.end());
        std::sort(expected.begin(), expected.end());
        require(actual == expected, "exact claims after trim");
        xshard_abandon_unpublished(&st, pool, 0);
        pool.reap_deferred();
        require(!pool.deferred_waiting() && !physical(s.scatter_memory()[0].arena),
                "claim storage released after attempt");
        std::printf("distinct=%u claims=%zu\n", n, actual.size());
    }
}

// Cut registration and room are independent. The default order publishes the oldest
// read point regardless of the number or return order of cuts.
void cut_floor(Server& s) {
#if !TOMO_STRICT_BUILD
    require(ScatterArenaPool::snapshot_window == UINT32_MAX, "no independent cut-slot limit");
    ScatterArenaPool pool;
    uint64_t token;
    require(s.atomic_try_admit(0, token, 1), "open write");
    std::vector<SnapshotCut> holds(1000);
    for (auto& cut : holds) {
        cut.snapshot = s.atomic_snapshot();
        require(pool.register_snapshot(s, &cut, 0) && pool.can_register_snapshot(), "one more read");
    }
    Client c(-1);
    c.set_id(1);
    Request read({"MGET", key_on(s, 0, "a"), key_on(s, 1, "b")});
    ScatterDispatch d;
    s.window_climb().limit = 2;  // the first key belongs to the open write
    ScatterRoom room;
    auto& local = s.thread(0).atomic_admission_state();
    require(xshard_prepare_head(s, c, read.op, pool, 0, d, 0, room) == ScatterPrepare::Ready &&
            d.state->snapshot_registered && !s.atomic_cut_window_refusals() &&
            local.keys == 3 && local.reads == 1 && local.active == 1 && !s.atomic_window_room(0),
            "a thousand separate cuts and a read beyond the last free key");
    xshard_abandon_unpublished(d.state, pool, 0);
    require(local.keys == 1 && !local.reads && local.active == 1, "only the write remains");
    const uint64_t floor = holds[0].snapshot + 1;
    for (size_t i = 0; i < holds.size(); ++i) {
        require(s.atomic_read_floor() <= floor, "floor of the oldest read");
        pool.unregister_snapshot(s, &holds[(i * 7 + 3) % holds.size()], 0);
    }
    require(s.atomic_read_floor() > floor, "floor released with the last read");
    s.atomic_retire_group(0, token);
    pool.trim();
    std::puts("PASS a thousand cuts beside an open write");
#endif
}

// A real parser head is required for room. Check the command classifier with the
// group barrier raised, including the read forms whose command flags also name writes.
void read_receipts(Server& s) {
    ScatterArenaPool pool;
    Client c(-1);
    c.set_id(1);
    const auto a = key_on(s, 0, "a"), b = key_on(s, 1, "b");
    const auto& local = s.thread(0).atomic_admission_state();
    for (bool atomic : {true, false}) {
        s.set_atomic_enabled(atomic);
        s.set_snapshot_atomic_barrier(true);
        auto probe = [&](std::vector<std::string> args, uint32_t keys) {
            Request r(std::move(args));
            ScatterDispatch d;
            ScatterRoom room;
            const auto result = xshard_prepare_head(s, c, r.op, pool, 0, d, 0, room);
            require(result == ScatterPrepare::Ready && !room.full, r.args.front().c_str());
            const uint32_t expected = kStrictBuild ? 0 : keys;
            require(local.keys == expected && local.reads == (expected != 0) &&
                    !local.active && !s.atomic_work_active() && !s.atomic_apply_inflight() &&
                    !d.atomic_write, "charged as a read only");
            xshard_abandon_unpublished(d.state, pool, 0);
            require(!local.keys && !local.reads && !s.thread(0).window_patience().opened_ns,
                    "abandoned preparation returned its receipt and clock");
        };
        for (const char* name : {"MGET", "EXISTS", "TOUCH", "PFCOUNT", "SINTER", "SUNION", "SDIFF"})
            probe({name, a, b, a}, 3);
        for (const char* name : {"ZINTER", "ZUNION", "ZDIFF", "SINTERCARD", "ZINTERCARD"})
            probe({name, "2", a, b}, 2);
        probe({"LCS", a, b}, 2);
        probe({"XREAD", "STREAMS", a, b, "0", "0"}, 2);
        probe({"SORT_RO", a, "BY", "weight:*"}, 1);
        probe({"SORT", a, "GET", "item:*"}, 1);
        probe({"KEYS", "*"}, 0);
        if (!atomic) probe({"MSET", a, "x", b, "y"}, 0);
        s.set_snapshot_atomic_barrier(false);
    }
    s.set_atomic_enabled(true);
}

void cuts(Server& s) {
    read_receipts(s);
    cut_floor(s);
    // Borrow strict cut slots in the default engine for this refusal schedule.
    ScatterArenaPool::snapshot_window = ScatterArenaPool::kStrictSnapshotWindow;
    ScatterArenaPool pool;
    uint64_t token;
    require(s.atomic_try_admit(0, token, 1), "arm snapshot window");
    SnapshotCut holds[ScatterArenaPool::kStrictSnapshotWindow];
    for (auto& cut : holds) {
        cut.snapshot = s.atomic_snapshot();
        require(pool.register_snapshot(s, &cut, 0), "fill snapshot window");
    }
    Client c(-1);
    c.set_id(1);
    Request read({"MGET", key_on(s, 0, "a"), key_on(s, 1, "b")});
    ScatterDispatch d;
    auto prepare = [&] { return xshard_prepare(s, read.op, pool, 0, c.id(), d, false, &c); };
    require(!pool.can_register_snapshot() && prepare() == ScatterPrepare::Backpressure &&
            !d.state && s.atomic_inflight() == 1, "full cut window refused without exposure");
    pool.trim();
    require(!physical(s.scatter_memory()[0].arena) && !pool.can_register_snapshot(),
            "idle released scratch without returning a cut");
    pool.unregister_snapshot(s, &holds[0], 0);
    require(pool.can_register_snapshot() && prepare() == ScatterPrepare::Ready &&
            d.state->snapshot_registered && !pool.can_register_snapshot(), "retry used one cut");
    xshard_abandon_unpublished(d.state, pool, 0);
    require(pool.can_register_snapshot(), "cut returned once");
    for (size_t i = 1; i < std::size(holds); ++i) pool.unregister_snapshot(s, &holds[i], 0);
    s.atomic_retire_group(0, token);
    pool.trim();
    require(!physical(s.scatter_memory()[0].arena) && !s.atomic_inflight(), "final release");
}

// Exercise the actual fragment accessor independently of the adaptive clock
// fixture. The oracle uses argv order, without consulting the dense groups.
void prefetch(Server& s) {
    ScatterArenaPool pool;
    for (bool write : {false, true}) for (unsigned n : {8, 9, 32}) {
        std::vector<std::string> args{write ? "MSET" : "MGET"};
        std::vector<unsigned> positions[2];
        for (unsigned i = 0; i < n; ++i) {
            const auto sid = i % 2;
            positions[sid].push_back(args.size());
            args.push_back(key_on(s, sid, ("weave" + std::to_string(i) + "-").c_str()));
            if (write) args.emplace_back(i, 'v');
        }
        Gather g(s, pool, std::move(args));
        for (int shard : {0, 1}) {
            Task task{&g.client, 0, shard, g.state};
            const auto& op = g.request.op;
            const auto count = unsigned(positions[shard].size());
            std::vector<WeaveKey> out(count);
            for (auto cap : {0u, count - 1, count, n}) {
                const auto expected = std::min(count, cap);
                require(xshard_weave_keys(task, op, shard, nullptr, cap) == expected &&
                        xshard_weave_keys(task, op, shard, out.data(), cap) == expected,
                        "admission and prefetch counts match shard and room");
                for (unsigned i = 0; i < expected; ++i) {
                    const auto arg = positions[shard][i];
                    require(out[i].key.sv() == op.arg(arg).sv() &&
                            out[i].hash == FlatStore::hash_key(op.arg(arg)) && !out[i].unit &&
                            out[i].write == write &&
                            out[i].value_size == (write ? op.arg(arg + 1).n : 0),
                            "owner prefetch order, hash and intent");
                }
            }
        }
    }
}
