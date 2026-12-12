// MKOPT3 forced owner schedules (items 1 and 4, and the index-backed collapse). Included by
// mkopt_checks.inc inside namespace mkopt (strict fixtures; no server boots).
//   mkopt-index    item 1: a record of another key (same index bucket) is never treated as this
//                  key's (resolver, record probe, promotion); the index stays complete and in list
//                  order through installs, decisions, aborts and collapses; every key resolves to
//                  the same object with the index as with the list walk.
//   mkopt-collapse the index-backed collapse questions (ticket preservation, the pairwise
//                  inversion proof, first suffix occurrences) give the list walk's answers: one
//                  deterministic schedule (monotone prefix, inverted disjoint prefix, inverted
//                  overlapping prefix, aborted record with a suffix successor, a refused prefix)
//                  is run with the index and with the list walk; every collapse result, list
//                  length and visible value must agree, and no collapse may change what a reader
//                  at the current M sees.
//   mkopt-settled  item 4: a versioned key whose versions are decided takes the remote check; a
//                  version decided above the sampled cut bounds it (horizon) and a remote check
//                  must reject once M covers it; a new install is rejected by its mark; a collapse
//                  between the rounds returns the same values.
#if TOMO_STRICT_BUILD
namespace opt3 {
static uint64_t h(const std::string& key) { return FlatStore::hash_key(slice(key)); }
// One owner-side resolve at `cut` for connection `conn` (declared read: no mark bump).
static std::string resolve_at(FlatStore& store, const std::string& key, uint64_t cut, uint64_t conn,
                              uintptr_t* object = nullptr) {
    const auto saved_cut = store.atomic_read_epoch();
    const auto saved_origin = store.atomic_read_origin_conn_id();
    order::LookupReadScope reads;
    order::ReadCollectScope no_collection(nullptr);
    store.atomic_set_read_context(cut, conn);
    KvObj* value = store.atomic_resolve(h(key), slice(key), cut);
    store.atomic_set_read_context(saved_cut, saved_origin);
    if (object) *object = reinterpret_cast<uintptr_t>(value);
    if (!value) return "(nil)";
    if (value->is_int()) return std::to_string(value->int_value());
    KvObjRawReadBuffer raw;
    const Slice s = kvobj_string_value(value, raw);
    return std::string(s.p, s.n);
}
// Every key at M, at UINT64_MAX and (for the writer's connection) with its overlay, with the
// index and with the list walk: same object and same visible ticket.
static void same_with_and_without(Server& server, FlatStore& store, const std::vector<std::string>& keys,
                                  const char* where) {
    const uint64_t m = server.atomic_snapshot();
    for (const auto& key : keys) {
        for (uint64_t cut : {m, uint64_t{UINT64_MAX}, m ? m - 1 : 0}) {
            for (uint64_t conn : {uint64_t{0}, uint64_t{91}, uint64_t{1001}, uint64_t{1002}}) {
                uintptr_t a = 0, b = 0;
                const std::string va = resolve_at(store, key, cut, conn, &a);
                const uint64_t ta = order::resolved_ticket;
                store.atomic_index_test_bypass(true);
                const std::string vb = resolve_at(store, key, cut, conn, &b);
                const uint64_t tb = order::resolved_ticket;
                const bool pa = store.atomic_has_record(h(key), slice(key));
                store.atomic_index_test_bypass(false);
                const bool pb = store.atomic_has_record(h(key), slice(key));
                if (a != b || va != vb || ta != tb || pa != pb)
                    std::printf("MISMATCH %s key=%s cut=%llu conn=%llu index=%s/%llu walk=%s/%llu\n",
                                where, key.c_str(), static_cast<unsigned long long>(cut),
                                static_cast<unsigned long long>(conn), va.c_str(),
                                static_cast<unsigned long long>(ta), vb.c_str(),
                                static_cast<unsigned long long>(tb));
                require(a == b && va == vb && ta == tb && pa == pb,
                        "every key MUST resolve to the same version with the index as with the list walk");
            }
        }
    }
    require(store.atomic_index_audit() != UINT64_MAX,
            "the index MUST hold every linked occurrence exactly once, in list order");
}
static std::string other_in_bucket(Server& server, FlatStore& store, const std::string& like,
                                   const char* prefix, const std::vector<std::string>& avoid) {
    const uint32_t bucket = store.atomic_index_bucket(h(like));
    require(bucket != UINT32_MAX, "index ready");
    for (unsigned i = 0; i < 2000000; ++i) {
        std::string key = std::string(prefix) + std::to_string(i);
        if (sid(server, key) != sid(server, like) || store.atomic_index_bucket(h(key)) != bucket) continue;
        bool apart = true;
        for (const auto& other : avoid)
            apart &= order::KeyMarks::index(h(key)) != order::KeyMarks::index(h(other)) && key != other;
        if (apart) return key;
    }
    require(false, "find a key in the same index bucket");
    return {};
}

static void index_checks(Server& server) {
    auto& store = server.shard(0).store();
    const auto a = key_on(server, 0, "mk3-ix-a-");
    require(local(server, {"SET", a, "a0"}) == "+OK\r\n", "seed a");
    require(store.atomic_script_pin(h(a), slice(a)), "a retains versions");
    require(local(server, {"SET", a, "a1"}) == "+OK\r\n", "a's version, decided below M");
    require(store.atomic_index_valid() && store.atomic_index_nodes() == 1, "index started ARMED");
    const auto b = other_in_bucket(server, store, a, "mk3-ix-b-", {a});
    const auto c = other_in_bucket(server, store, a, "mk3-ix-c-", {a, b});
    require(local(server, {"SET", b, "b0"}) == "+OK\r\n", "seed b");
    require(store.atomic_script_pin(h(b), slice(b)), "b retains versions");
    const uint64_t held = server.atomic_commit_reserve();  // M stays below b's version
    require(local(server, {"SET", b, "b1"}) == "+OK\r\n", "b's version, decided above M");
    std::printf("ARMED mkopt-index bucket a=%u b=%u c=%u nodes=%llu\n", store.atomic_index_bucket(h(a)),
                store.atomic_index_bucket(h(b)), store.atomic_index_bucket(h(c)),
                static_cast<unsigned long long>(store.atomic_index_nodes()));
    const uint64_t m = server.atomic_snapshot();
    // The chain of the bucket is [a's record, b's record]: a key-blind resolve of a would take
    // b's parked object as a's candidate (visible below M) and answer b0.
    const std::string va = resolve_at(store, a, m, 0);
    const std::string vb = resolve_at(store, b, m, 0);
    std::printf("ARMED mkopt-index resolve a=%s b=%s\n", va.c_str(), vb.c_str());
    require(va == "a1", "a record of another key MUST NOT be treated as this key's (resolver)");
    require(vb == "b0", "b's version above M is invisible ARMED");
    require(!store.atomic_has_record(h(c), slice(c)),
            "a record of another key MUST NOT be treated as this key's (record probe)");
    {   // Promotion: a read group carries no membership (no record can meet it); a key with no
        // record collapses nothing even when its bucket holds records of other keys.
        const uint64_t before = store.atomic_pending_entries();
        const std::string ckey = c;
        const bool promoted = store.atomic_promote_keys(
            1, atomic_membership_bit(h(ckey)), UINT64_MAX, UINT64_MAX,
            [&](uint32_t) { return std::pair<uint64_t, Slice>{h(ckey), slice(ckey)}; });
        require(!promoted && store.atomic_pending_entries() == before,
                "a record of another key MUST NOT be treated as this key's (promotion)");
    }
    same_with_and_without(server, store, {a, b, c}, "collision");
    server.atomic_commit_publish(held);
    require(resolve_at(store, b, server.atomic_snapshot(), 0) == "b1", "b visible once M covers it");
    store.atomic_script_unpin(h(a), slice(a));
    store.atomic_script_unpin(h(b), slice(b));
    (void)xshard_cleanup_shard(server, server.shard(0), 256);
    require(store.atomic_pending_entries() == 0 && store.atomic_index_nodes() == 0,
            "the collapse emptied the list and the index ARMED");

    // Randomized schedule: plain versions (script pins), held tickets, MSET groups left undecided,
    // decided out of order or aborted, cleanups; audit and index/walk equivalence after each step.
    std::vector<std::string> keys;
    for (int i = 0; i < 12; ++i) keys.push_back(key_on(server, 0, ("mk3-ix-r" + std::to_string(i) + "-").c_str()));
    const auto peer = key_on(server, 1, "mk3-ix-peer-");
    for (const auto& key : keys) require(local(server, {"SET", key, "s"}) == "+OK\r\n", "seed");
    for (size_t i = 0; i < keys.size(); i += 2)
        require(store.atomic_script_pin(h(keys[i]), slice(keys[i])), "versions retained");
    uint64_t rng = 0x9e3779b97f4a7c15ULL;
    auto next = [&] { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };
    std::vector<std::unique_ptr<ScatterRun>> groups;
    std::vector<uint64_t> holds;
    unsigned steps = 0, collapses = 0, group_count = 0;
    auto visible = [&] {
        std::vector<std::string> out;
        store.atomic_index_test_bypass(true);
        for (const auto& key : keys)
            for (uint64_t conn : {uint64_t{0}, uint64_t{1001}})
                out.push_back(resolve_at(store, key, server.atomic_snapshot(), conn));
        store.atomic_index_test_bypass(false);
        return out;
    };
    // Sanitizer images run the same schedule shorter (memory and race checking, not coverage):
    // the release fixture runs all 600 steps.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr unsigned kSteps = 120;
#else
    constexpr unsigned kSteps = 600;
#endif
    for (; steps < kSteps; ++steps) {
        const unsigned op = next() % 12;
        const auto& key = keys[next() % keys.size()];
        if (op < 3) {
            (void)local(server, {"SET", key, "v" + std::to_string(steps)});
        } else if (op < 5 && groups.size() < 64) {
            const auto& other = keys[next() % keys.size()];
            groups.push_back(std::make_unique<ScatterRun>(server, std::vector<std::string>{
                "MSET", key, "g" + std::to_string(steps), other, "G" + std::to_string(steps), peer, "p"}));
            groups.back()->state->origin_conn_id = 1001 + next() % 3;  // three writer connections
            ++group_count;
            require(xshard_execute(Task{&groups.back()->client, 0, 0, groups.back()->state}, server.shard(0),
                                   groups.back()->request.op, server.worker_of_shard(0)) ==
                        ScatterTaskResult::Complete, "group candidates installed");
        } else if (op < 8 && !groups.empty()) {
            // Decide (or abort) the oldest undecided group (unblocks the head) or a random one
            // (tickets invert against install order).
            size_t pick = next() % groups.size();
            if (next() % 2)
                for (size_t i = 0; i < groups.size(); ++i)
                    if (groups[i]->state->epoch.load() == 0 && !groups[i]->state->aborted.load()) {
                        pick = i;
                        break;
                    }
            auto& g = groups[pick];
            if (g->state->epoch.load() == 0 && !g->state->aborted.load()) {
                if (next() % 4 == 0) {
                    uint64_t zero = 0;
                    g->state->epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch);
                    g->state->aborted.store(true);
                } else {
                    (void)server.atomic_commit_group(g->state->epoch);
                }
            }
        } else if (op == 8) {
            if (holds.size() < 3) holds.push_back(server.atomic_commit_reserve());
            else {
                for (uint64_t t : holds) server.atomic_commit_publish(t);
                holds.clear();
            }
        } else {
            const auto before = visible();
            collapses += xshard_cleanup_shard(server, server.shard(0), 256);
            require(visible() == before, "a collapse MUST NOT change what a reader at the current M sees");
        }
        same_with_and_without(server, store, keys, "random");
    }
    for (uint64_t t : holds) server.atomic_commit_publish(t);
    for (auto& g : groups)
        if (g->state->epoch.load() == 0 && !g->state->aborted.load()) (void)server.atomic_commit_group(g->state->epoch);
    collapses += xshard_cleanup_shard(server, server.shard(0), 256);
    same_with_and_without(server, store, keys, "final");
    std::printf("ARMED mkopt-index random steps=%u groups=%u collapses=%u nodes=%llu\n", steps,
                group_count, collapses, static_cast<unsigned long long>(store.atomic_index_nodes()));
    for (size_t i = 0; i < keys.size(); i += 2) store.atomic_script_unpin(h(keys[i]), slice(keys[i]));
    for (auto& g : groups) scatter_run_quiesce(*g);
    groups.clear();  // releases every record
    std::puts("ARMED mkopt-index PASS");
}

// ScatterRun's destructor releases every store's records (and their sidecars): re-create them.
static void ensure_pending(Server& server) {
    for (int s : {0, 1}) {
        auto& store = server.shard(s).store();
        const std::string probe = key_on(server, s, "mk3-probe-");
        require(store.atomic_script_pin(h(probe), slice(probe)), "store sidecar present");
        store.atomic_script_unpin(h(probe), slice(probe));
    }
}
// One deterministic schedule; returns its trace (collapse results, list lengths, values).
// ScatterRun's destructor visits every owner slot, including non-participant slots that keep a
// recycled arena's bytes: the caller keeps every run alive until both schedules are done, so the
// second schedule never meets a recycled arena.
static std::string collapse_schedule(Server& server, bool walk,
                                     std::vector<std::unique_ptr<ScatterRun>>& g) {
    ensure_pending(server);
    auto& store = server.shard(0).store();
    std::string trace;
    std::vector<std::string> keys;
    for (int i = 0; i < 6; ++i) keys.push_back(key_on(server, 0, ("mk3-cl-k" + std::to_string(i) + "-").c_str()));
    const auto peer = key_on(server, 1, "mk3-cl-peer-");
    for (const auto& key : keys) require(local(server, {"SET", key, "base"}) == "+OK\r\n", "seed");
    uint64_t origin = 2000;
    auto group = [&](std::vector<std::string> args, uint64_t conn = 0) {
        g.push_back(std::make_unique<ScatterRun>(server, std::move(args)));
        g.back()->state->origin_conn_id = conn ? conn : ++origin;
        require(xshard_execute(Task{&g.back()->client, 0, 0, g.back()->state}, server.shard(0),
                               g.back()->request.op, server.worker_of_shard(0)) ==
                    ScatterTaskResult::Complete, "candidates installed");
        return g.back().get();
    };
    auto snapshot = [&](const char* tag) {
        trace += std::string(tag) + " live=" + std::to_string(store.atomic_pending_entries());
        for (const auto& key : keys) trace += " " + resolve_at(store, key, server.atomic_snapshot(), 0);
        trace += "\n";
    };
    auto collapse = [&](const char* tag) {
        std::vector<std::string> before;
        for (const auto& key : keys) before.push_back(resolve_at(store, key, server.atomic_snapshot(), 0));
        store.atomic_index_test_bypass(walk);
        const uint32_t work = xshard_cleanup_shard(server, server.shard(0), 256);
        store.atomic_index_test_bypass(false);
        trace += std::string(tag) + " collapsed=" + std::to_string(work) + "\n";
        for (size_t i = 0; i < keys.size(); ++i)
            require(resolve_at(store, keys[i], server.atomic_snapshot(), 0) == before[i],
                    "a collapse MUST NOT change what a reader at the current M sees");
        require(store.atomic_index_audit() != UINT64_MAX, "index complete after the collapse");
        snapshot(tag);
    };
    // 1. Monotone prefix (direct).
    auto* g1 = group({"MSET", keys[0], "g1", keys[1], "g1", peer, "p"});
    auto* g2 = group({"MSET", keys[2], "g2", peer, "p"});
    (void)server.atomic_commit_group(g1->state->epoch);
    (void)server.atomic_commit_group(g2->state->epoch);
    collapse("monotone");
    // 2. Inverted, disjoint keys: install g3 then g4, decide g4 first (direct after the proof).
    auto* g3 = group({"MSET", keys[0], "g3", peer, "p"});
    auto* g4 = group({"MSET", keys[3], "g4", peer, "p"});
    (void)server.atomic_commit_group(g4->state->epoch);
    (void)server.atomic_commit_group(g3->state->epoch);
    collapse("inverted-disjoint");
    // 3. Inverted, overlapping keys (argmax collapse): g5 then g6 on keys[1], g6 decided first.
    auto* g5 = group({"MSET", keys[1], "g5", keys[4], "g5", peer, "p"});
    auto* g6 = group({"MSET", keys[1], "g6", peer, "p"});
    (void)server.atomic_commit_group(g6->state->epoch);
    (void)server.atomic_commit_group(g5->state->epoch);
    collapse("inverted-overlap");
    // 3b. The same on one connection: list (program) order wins over the inverted tickets.
    auto* g5b = group({"MSET", keys[4], "g5b", peer, "p"}, 1999);
    auto* g6b = group({"MSET", keys[4], "g6b", peer, "p"}, 1999);
    (void)server.atomic_commit_group(g6b->state->epoch);
    (void)server.atomic_commit_group(g5b->state->epoch);
    collapse("inverted-overlap-same-connection");
    // 4. Aborted record with an undecided suffix successor on the same key (restore into the
    //    successor's parked slot), then the successor decides.
    auto* g7 = group({"MSET", keys[2], "g7", peer, "p"});
    auto* g8 = group({"MSET", keys[2], "g8", peer, "p"});
    {
        uint64_t zero = 0;
        g7->state->epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch);
        g7->state->aborted.store(true);
    }
    collapse("aborted-with-successor");
    (void)server.atomic_commit_group(g8->state->epoch);
    collapse("successor-decided");
    // 5. An aborted record with no successor (restore into the physical slot).
    auto* g12 = group({"MSET", keys[3], "g12", peer, "p"});
    {
        uint64_t zero = 0;
        g12->state->epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch);
        g12->state->aborted.store(true);
    }
    collapse("aborted-alone");
    // 6. A refused prefix: list [g9, g11, g10]; g10 (same key as g9) decided first, so the suffix
    //    holds a lower ticket of g9's key while g11 is undecided; then a held ticket keeps the
    //    cutoff below g11; then everything decides (argmax over the inverted prefix).
    auto* g9 = group({"MSET", keys[5], "g9", peer, "p"});
    auto* g11 = group({"MSET", keys[4], "g11", peer, "p"});
    auto* g10 = group({"MSET", keys[5], "g10", keys[0], "g10", peer, "p"});
    (void)server.atomic_commit_group(g10->state->epoch);
    (void)server.atomic_commit_group(g9->state->epoch);
    collapse("refused-prefix");
    const uint64_t held = server.atomic_commit_reserve();
    (void)server.atomic_commit_group(g11->state->epoch);
    collapse("below-held-ticket");
    server.atomic_commit_publish(held);
    collapse("all-decided");
    snapshot("end");
    require(store.atomic_pending_entries() == 0 && store.atomic_index_nodes() == 0,
            "every record collapsed at the end of the schedule ARMED");
    return trace;
}
static void collapse_checks(Server& server) {
    std::vector<std::unique_ptr<ScatterRun>> runs;
    const std::string with_index = collapse_schedule(server, false, runs);
    const std::string with_walk = collapse_schedule(server, true, runs);
    std::printf("ARMED mkopt-collapse index trace:\n%sARMED mkopt-collapse walk trace:\n%s",
                with_index.c_str(), with_walk.c_str());
    require(with_index == with_walk,
            "the index-backed collapse MUST take the list walk's decisions (same trace)");
    for (auto& run : runs) scatter_run_quiesce(*run);
    runs.clear();
    std::puts("ARMED mkopt-collapse PASS");
}

// Item 3: a wide reader's hold (sorted hashes, hashed once) and frames of up to 64 keys hashed
// once answer exactly as the per-comparison rehash they replace (strict_reader_names).
static void hold_wide_checks(Server&) {
    Client client{-1};
    client.set_id(6161);
    std::vector<std::string> reader_args{"MGET"};
    for (int i = 0; i < 40; ++i) reader_args.push_back("hw-r" + std::to_string(i));
    Request reader(reader_args);
    MultiSession::StrictLeanHold hold;
    strict_lean_hold_build(hold, reader.op, 7);
    require(hold.wide && hold.sorted.size() == 40 && std::is_sorted(hold.sorted.begin(), hold.sorted.end()),
            "a wide reader's 40 key hashes are kept sorted ARMED");
    unsigned named = 0, probes = 0;
    for (int i = 0; i < 4000; ++i) {
        const std::string key = i < 40 ? "hw-r" + std::to_string(i) : "hw-x" + std::to_string(i);
        const uint64_t hash = strict_hold_hash(slice(key));
        const bool fast = strict_lean_hold_names(hold, reader.op, hash);
        const bool slow = strict_reader_names(reader.op, hash);
        require(fast == slow, "the sorted hold MUST name exactly the keys the reader's arguments name");
        named += fast;
        ++probes;
    }
    require(named == 40, "every reader key is named, no other ARMED");
    // Frames: 40-key MSET sharing one key (Exact, hashed once), disjoint, a 70-key MGET (Wide path).
    auto frame = [](const char* cmd, int n, int shape, const std::string& shared) {
        std::vector<std::string> args{cmd};
        for (int i = 0; i < n; ++i) {
            args.push_back(i == n - 1 && !shared.empty() ? shared : "hw-f" + std::string(cmd) + std::to_string(i));
            if (shape == 2) args.push_back("v");
        }
        return args;
    };
    struct Case { std::vector<std::string> args; bool overlaps; };
    const Case cases[] = {
        {frame("MSET", 40, 2, "hw-r39"), true}, {frame("MSET", 40, 2, ""), false},
        {frame("MGET", 70, 1, "hw-r0"), true},  {frame("MGET", 70, 1, ""), false},
        {frame("MGET", 64, 1, "hw-r17"), true}, {frame("DEL", 3, 1, "hw-r5"), true},
    };
    for (const auto& c : cases) {
        Request r(c.args);
        StrictLeanFrameKeys keys;
        strict_lean_frame_keys(r.op, keys);
        const bool overlaps = strict_lean_overlaps(hold, reader.op, r.op, keys);
        std::printf("ARMED mkopt-hold-wide %s keys=%u kind=%d overlaps=%d\n", c.args[0].c_str(),
                    unsigned((c.args.size() - 1) / (c.args[0] == "MSET" ? 2 : 1)), int(keys.kind), int(overlaps));
        require(overlaps == c.overlaps, "a wide frame MUST be held exactly when it shares a key with the reader");
    }
    std::printf("ARMED mkopt-hold-wide probes=%u named=%u\n", probes, named);
    std::puts("ARMED mkopt-hold-wide PASS");
}

static void settled_checks(Server& server) {
    auto& store = server.shard(0).store();
    const auto other = key_on(server, 1, "mk3-st-other-");
    require(local(server, {"SET", other, "x"}) == "+OK\r\n", "second shard seed");
    {   // Decided below the cut: remote, no horizon; unchanged accepts; a new install rejects.
        const auto key = key_on(server, 0, "mk3-st-covered-");
        require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed");
        require(store.atomic_script_pin(h(key), slice(key)), "versions retained");
        require(local(server, {"SET", key, "1"}) == "+OK\r\n", "a decided version below M");
        LeanRun run(server, {"MGET", key, other});
        run.gather();
        const uint32_t g = run.group_of(key);
        const auto& seen = run.state->strict_lean->keys[0];
        std::printf("ARMED mkopt-settled covered versioned=%d route=%s horizon=%llu\n", int(seen.versioned),
                    run.owner_check(g) ? "owner" : "remote", static_cast<unsigned long long>(seen.horizon));
        require(seen.versioned && !run.owner_check(g) && seen.horizon == UINT64_MAX,
                "a versioned key with every version decided below the cut MUST take the remote check");
        require(run.value(0) == "1" && run.remote(), "unchanged: the remote check accepts ARMED");
        require(local(server, {"SET", key, "2"}) == "+OK\r\n", "a new version installed");
        require(!run.remote(), "a new install on a versioned key MUST be rejected by its mark");
        store.atomic_script_unpin(h(key), slice(key));
    }
    {   // Decided above the cut: the horizon; accepted while M is below, rejected once M covers it.
        const auto key = key_on(server, 0, "mk3-st-uncovered-");
        require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed");
        require(store.atomic_script_pin(h(key), slice(key)), "versions retained");
        const uint64_t held = server.atomic_commit_reserve();
        require(local(server, {"SET", key, "1"}) == "+OK\r\n", "a decided version above M");
        LeanRun run(server, {"MGET", key, other});
        run.gather();
        const uint32_t g = run.group_of(key);
        const auto& seen = run.state->strict_lean->keys[0];
        std::printf("ARMED mkopt-settled uncovered route=%s horizon=%llu m=%llu value=%s\n",
                    run.owner_check(g) ? "owner" : "remote", static_cast<unsigned long long>(seen.horizon),
                    static_cast<unsigned long long>(server.atomic_snapshot()), run.value(0).c_str());
        require(!run.owner_check(g) && run.value(0) == "0", "remote route, old value ARMED");
        require(run.remote(), "while M is below the horizon the remote check accepts ARMED");
        server.atomic_commit_publish(held);
        require(resolve_at(store, key, server.atomic_snapshot(), 0) == "1", "the version is visible now ARMED");
        require(!run.remote(), "an uncovered version MUST be rejected by the remote check once M covers it");
        store.atomic_script_unpin(h(key), slice(key));
    }
    {   // A collapse between the rounds: either verdict is sound; the values are the visible ones.
        const auto key = key_on(server, 0, "mk3-st-collapse-");
        require(local(server, {"SET", key, "0"}) == "+OK\r\n", "seed");
        require(store.atomic_script_pin(h(key), slice(key)), "versions retained");
        require(local(server, {"SET", key, "1"}) == "+OK\r\n", "a decided version below M");
        LeanRun run(server, {"MGET", key, other});
        run.gather();
        store.atomic_script_unpin(h(key), slice(key));
        const uint32_t work = xshard_cleanup_shard(server, server.shard(0), 256);
        const bool accepted = run.remote();
        std::printf("ARMED mkopt-settled collapse-between collapsed=%u remote=%d value=%s now=%s\n", work,
                    int(accepted), run.value(0).c_str(), resolve_at(store, key, server.atomic_snapshot(), 0).c_str());
        require(run.value(0) == "1" && resolve_at(store, key, server.atomic_snapshot(), 0) == "1",
                "a collapse keeps the visible version ARMED");
    }
    release_records(server);
    std::puts("ARMED mkopt-settled PASS");
}
}  // namespace opt3
#endif
