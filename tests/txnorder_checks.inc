// Deterministic owner turns; no worker, listener, benchmark or gate is started.
namespace {
void txnorder_checks(Server& server, const std::string& name) {
    static_assert(sizeof(Shard::WatchReservation) == 88);
    Client client{-1};
    client.set_id(910);
    Shard& shard = server.shard(0);
    const auto src = key_on(server, 0, "txnorder-src-");
    const auto dst = key_on(server, 0, "txnorder-dst-");
    std::atomic<uint64_t> epoch{0};
    std::atomic<bool> aborted{false};
    std::atomic<uint32_t> refs{0};
    if (name == "txnorder_placement") {
        auto make = [&](uint64_t age) {
            std::unique_ptr<MultiExecState> p(
                fixture_allocate_state(server, client, 0, MultiStateKind::Execute));
            p->decision.age_ns = age;
            txn_add_claim(p->claims[0], slice(src), TxnClaimMode::Write);
            return p;
        };
        auto place = [&](MultiExecState& state) {
            Shard::WatchReservation r{&state,
                                      &state.decision.epoch,
                                      &state.decision.aborted,
                                      &state.watch_refs,
                                      &client,
                                      0,
                                      false,
                                      true};
            r.unit_kind = 1;
            return shard.watch_place_unit(state.claims[0], r);
        };
        const uint64_t base = now_ns();
        auto young = make(base + 1), old = make(base);
        require(place(*young), "younger places first");
        require(place(*old) && young->decision.phase.load() == TxnPhase::Wounded &&
                    young->decision.epoch.load() == kAtomicCancelledEpoch,
                "older wounds only a placing holder");
        shard.watch_finish_unit(young->claims[0], young.get());
        old->decision.phase.store(TxnPhase::Executing);
        auto oldest = make(base - 1);
        require(!place(*oldest) && !old->decision.aborted.load(), "executing holder is immune");
        old->decision.epoch.store(server.atomic_commit());
        shard.watch_finish_unit(old->claims[0], old.get());
        Request writer({"INCR", src});
        require(shard.watch_writer_mark(slice(src), &writer.op, false, now_ns()),
                "blocked writer leaves a mark");
        const auto stamp = shard.watch_writer_stamp(slice(src), &writer.op);
        oldest->decision.age_ns = stamp + 1;
        require(!place(*oldest), "a later unit waits for the writer episode");
        oldest->decision.age_ns = stamp;
        require(place(*oldest), "a unit at the episode stamp passes");
        oldest->decision.age_ns = stamp - 1;
        require(place(*oldest), "a unit older than the episode passes");
        shard.watch_writer_unmark(slice(src), &writer.op);
        require(place(*oldest), "placement resumes after writer passes");
        oldest->decision.aborted.store(true);
        shard.watch_finish_unit(oldest->claims[0], oldest.get());
        require(!young->watch_refs.load() && !old->watch_refs.load() &&
                    !oldest->watch_refs.load() && !shard.has_watches(),
                "claims and waiter marks retire");
        // A cached blocker is a real watch_refs pin, including after its registry
        // claim is retired. The first poll after its decision must rescan.
        auto holder = make(base + 10), waiter = make(base + 11);
        require(place(*holder), "execfair holder placed");
        require(!place(*waiter) && holder->watch_refs.load() == 2,
                "execfair refused scan pins older holder");
        const auto skipped = server.txn_counter(TxnCounter::PollSkips);
        require(!place(*waiter) && server.txn_counter(TxnCounter::PollSkips) == skipped + 1,
                "execfair live blocker skips exactly one full placement scan");
        holder->decision.epoch.store(server.atomic_commit());
        shard.watch_finish_unit(holder->claims[0], holder.get());
        require(holder->watch_refs.load() == 1, "execfair cache outlives retired registry entry");
        require(place(*waiter) && holder->watch_refs.load() == 0,
                "execfair decided blocker unpins and placement resumes");
        waiter->decision.aborted.store(true);
        shard.watch_finish_unit(waiter->claims[0], waiter.get());

        // A full scan must still wound a younger placing claim even if an
        // older conflicting holder already refused this unit on another key.
        auto older = make(base + 20), middle = make(base + 21), younger = make(base + 22);
        younger->claims[0].clear();
        txn_add_claim(younger->claims[0], slice(dst), TxnClaimMode::Write);
        txn_add_claim(middle->claims[0], slice(dst), TxnClaimMode::Write);
        require(place(*older) && place(*younger), "execfair disjoint holders placed");
        require(!place(*middle) && younger->decision.epoch.load() == kAtomicCancelledEpoch,
                "execfair refused scan still wounds younger claim");
        require(!middle->place_blockers[0].refs,
                "execfair scan seeing younger placing claim cannot arm skip");
        const auto before_rescan = server.txn_counter(TxnCounter::PollSkips);
        require(!place(*middle) && server.txn_counter(TxnCounter::PollSkips) == before_rescan &&
                    middle->place_blockers[0].refs,
                "execfair next full scan can arm older blocker");
        middle->decision.aborted.store(true);
        require(place(*middle) && !middle->place_blockers[0].refs,
                "execfair own cancellation releases cached blocker");
        older->decision.aborted.store(true);
        for (auto* state : {older.get(), middle.get(), younger.get()})
            shard.watch_finish_unit(state->claims[0], state);
        require(!older->watch_refs.load() && !middle->watch_refs.load() &&
                    !younger->watch_refs.load() && !shard.has_watches(),
                "execfair all pins drained");
    } else if (name == "txnorder_claims" || name == "txnorder_claims_legacy" ||
               name == "txnorder_claims_no_hold") {
        std::unique_ptr<MultiExecState> state(
            fixture_allocate_state(server, client, 0, MultiStateKind::Execute));
        std::vector<MultiQueuedCommand> queue;
        for (auto args : {std::vector<std::string>{"GET", src},
                          std::vector<std::string>{"SORT", src, "STORE", dst},
                          std::vector<std::string>{"SCAN", "0"}}) {
            Request request(std::move(args));
            queue.emplace_back();
            require(queued_copy(request.op, queue.back()), "claim command queued");
        }
        auto& scan_stats = server.scan_spread_stats(client.ifid_thread());
        const auto walks_before = scan_stats.walks.load();
        const auto spread_before = scan_stats.spread.load();
        require(prepare_commands(server, *state, queue) && !state->read_only,
                "write unit classified");
        // SCAN holds the shard it actually visits, not necessarily the shard
        // of GET/SORT. Fused cursor starts spread by connection ID; split starts
        // retain shard zero. Derive the expected route independently of the Op.
        const uint32_t scan_shard =
            server.thread_mode() == ThreadMode::Fused ? (client.id() - 1) % server.nshards() : 0;
        require(state->commands[2]->kind == MultiCommandKind::Scan &&
                    state->commands[2]->op->shard == static_cast<int32_t>(scan_shard),
                "SCAN uses connection spread only in fused mode");
        require(scan_stats.walks.load() == walks_before + 1 &&
                    scan_stats.spread.load() ==
                        spread_before + (server.thread_mode() == ThreadMode::Fused ? 1 : 0),
                "SCAN start counters witness selected route");
        if (name == "txnorder_claims_no_hold") {
            // Negative control: simulate a missing prepared whole-shard hold.
            auto& claims = state->claims[state->slot(scan_shard)];
            std::erase_if(claims, [](const auto& claim) { return claim.key.empty(); });
        }
        bool source = false, destination = false, whole_on_zero = false;
        for (const auto& claim : state->claims[state->slot(0)]) {
            source |= txn_claim_slice(claim) == slice(src) && claim.mode == TxnClaimMode::Write;
            destination |=
                txn_claim_slice(claim) == slice(dst) && claim.mode == TxnClaimMode::Write;
            whole_on_zero |= claim.key.empty() && claim.mode == TxnClaimMode::Read;
        }
        unsigned whole_holds = 0;
        for (uint32_t sid = 0; sid < server.nshards(); ++sid) {
            if (!state->shard_slots.empty() && state->shard_slots[sid] == 255) continue;
            for (const auto& claim : state->claims[state->slot(sid)]) {
                if (!claim.key.empty()) continue;
                require(sid == scan_shard && claim.mode == TxnClaimMode::Read,
                        "whole-shard Read hold belongs only to SCAN participant");
                ++whole_holds;
            }
        }
        std::printf("claims source=%d destination=%d whole_on_0=%d scan_shard=%u holds=%u\n",
                    source, destination, whole_on_zero, scan_shard, whole_holds);
        if (name == "txnorder_claims_legacy")
            require(source && destination && whole_on_zero,
                    "claim union upgrades writes and retains SCAN hold");
        require(source && destination && whole_holds == 1,
                "claim union upgrades writes and retains routed SCAN hold");
        std::vector<TxnClaim> capped;
        for (unsigned i = 0; i <= kTxnClaimsPerShard; ++i) {
            const auto key = std::to_string(i);
            txn_add_claim(capped, slice(key), i ? TxnClaimMode::Read : TxnClaimMode::Write);
        }
        txn_cap_claims(capped);
        require(
            capped.size() == 1 && capped[0].key.empty() && capped[0].mode == TxnClaimMode::Write,
            "claim cap preserves strongest mode");
    } else if (name == "txnorder_readonly") {
        const auto remote = key_on(server, 1, "txnorder-cut-");
        require(shard.store().atomic_script_pin(FlatStore::hash_key(slice(src)), slice(src)),
                "versioned key armed before readonly cut");
        require(local(server, {"SET", src, "old"}) == "+OK\r\n", "old version installed");
        const auto cut = server.atomic_snapshot();
        require(local(server, {"SET", src, "new"}) == "+OK\r\n", "new version installed");
        std::unique_ptr<MultiExecState> state(
            fixture_allocate_state(server, client, 0, MultiStateKind::Execute));
        std::vector<MultiQueuedCommand> queue;
        for (const auto& key : {src, remote}) {
            Request request({"GET", key});
            queue.emplace_back();
            require(queued_copy(request.op, queue.back()), "readonly command queued");
        }
        require(
            prepare_commands(server, *state, queue) && state->read_only && state->exec_read_fanout,
            "two local GETs on different shards need one cut");
        state->snapshot = cut;
#if !TOMO_STRICT_BUILD
        multi_read_at(*state, cut, now_realtime_ms());
#endif
        require(execute_local_command(server, *state, *state->commands[0], shard,
                                      server.worker_of_shard(0)),
                "readonly local command executes");
        require(std::string(state->commands[0]->op->reply.data(),
                            state->commands[0]->op->reply.size()) == "$3\r\nold\r\n",
                "local GET uses registered cut");
        require(!state->watch_refs.load() && !shard.has_watches(), "readonly creates no claims");
        shard.store().atomic_script_unpin(FlatStore::hash_key(slice(src)), slice(src));
    } else if (name == "txnorder_f1") {
        require(
            shard.watch_append_reservation(
                watch_key_string(slice(src)),
                Shard::WatchReservation{&epoch, &epoch, &aborted, &refs, &client, 0, false, true}),
            "F1 validation claim");
        Request request({"SET", src, "1"});
        request.op.hash = FlatStore::hash_key(slice(src));
        require(!multi_plain_write_ready(shard, request.op) && request.op.atomic_hazard(),
                "F1 writer marked while blocked");
        require(!shard.store().atomic_has_records(), "F1 no-record window opened");
        require(xshard_task_should_defer(server, shard, Task{&client, 0, 0, nullptr}, request.op),
                "F1 claim-blocked writer parks without MVCC records");
        aborted.store(true);
        require(multi_plain_write_ready(shard, request.op), "F1 claim and writer mark released");
    } else if (name == "txnorder_f4") {
        require(shard.watch_add(slice(dst), &client, client.watch_generation()), "F4 WATCH dst");
        Request request({"SORT", src, "STORE", dst});
        request.op.mark_local_xshard();
        request.op.hash = FlatStore::hash_key(slice(src));
        require(
            shard.watch_append_reservation(
                watch_key_string(slice(dst)),
                Shard::WatchReservation{&epoch, &epoch, &aborted, &refs, &client, 0, false, true}),
            "F4 dst validation claim");
        require(!multi_plain_write_ready(shard, request.op),
                "F4 SORT STORE checks destination claim");
        aborted.store(true);
        require(multi_plain_write_ready(shard, request.op), "F4 claim and writer mark released");
        require(local(server, {"RPUSH", src, "1"}) == ":1\r\n", "F4 real SORT source");
        require(local(server, {"SORT", src, "STORE", dst}, 91, true) == ":1\r\n",
                "F4 SORT STORE actually installs the destination");
        require(client.watch_dirty(), "F4 SORT STORE dirties destination WATCH");
        shard.watch_remove(slice(dst), &client, client.watch_generation());
    } else if (name == "txnorder_f5") {
        require(
            shard.watch_append_reservation(
                watch_key_string(slice(src)),
                Shard::WatchReservation{&epoch, &epoch, &aborted, &refs, &client, 0, false, true}),
            "F5 validation claim");
        for (auto kind : {Kind::DebugReload, Kind::DebugLoadAof}) {
            Request request({"DEBUG", kind == Kind::DebugReload ? "RELOAD" : "LOADAOF"});
            ScatterState state;
            ShardGroup group;
            state.server = &server;
            state.kind = kind;
            state.groups = &group;
            state.nsub = state.group_cap = 1;
            group.shard = 0;
            require(xshard_execute(Task{&client, 0, 0, &state}, shard, request.op,
                                   server.worker_of_shard(0)) == ScatterTaskResult::Defer,
                    "F5 loader parks before replacing a claimed shard");
        }
        aborted.store(true);
        require(shard.watch_write_ready(slice(src)), "F5 claim released");
        // A background cut can still be walking this shard after WATCH
        // releases it. Use empty recovery plans so resumption really clears it.
        auto& store = shard.store();
        for (auto kind : {Kind::DebugReload, Kind::DebugLoadAof}) {
            require(local(server, {"SET", src, "frozen"}) == "+OK\r\n", "F5 snapshot key");
            require(store.snapshot_prepare(1, 100) == FlatStore::SnapshotWriteResult::Ready &&
                        store.snapshot_mark(0, 100) && store.snapshot_active() &&
                        store.snapshot_progress(1, 4096) && store.snapshot_active(),
                    "F5 capture started");
            Request request({"DEBUG", kind == Kind::DebugReload ? "RELOAD" : "LOADAOF"});
            ScatterState state;
            ShardGroup group;
            state.server = &server;
            state.kind = kind;
            state.groups = &group;
            state.nsub = state.group_cap = 1;
            group.shard = 0;
            auto& plan = kind == Kind::DebugReload ? state.reload_plan : state.aof_reload_base;
            plan = std::make_unique<SnapshotLoadPlan>();
            plan->database_map = server.databases().capture();
            plan->metadata_loaded = true;
            plan->shard_count = server.nshards();
            plan->sections.resize(plan->shard_count);
            // LOADAOF votes on the map separately from the base sections.
            // A null reload_plan would exercise the missing-log error instead.
            if (kind == Kind::DebugLoadAof) {
                state.reload_plan = std::make_unique<SnapshotLoadPlan>();
                state.reload_plan->database_map = plan->database_map;
            }
            auto load = [&] {
                return xshard_execute(Task{&client, 0, 0, &state}, shard, request.op,
                                      server.worker_of_shard(0));
            };
            require(load() == ScatterTaskResult::Defer && store.snapshot_active() &&
                        store.rehashing() &&
                        store.find_resident(FlatStore::hash_key(slice(src)), slice(src)),
                    "F5 loader preserves the frozen table");
            for (unsigned i = 0; i < 1024 && store.snapshot_active(); ++i) {
                store.snapshot_progress(4096, 4096);
                if (store.snapshot_take_chunk()) store.snapshot_handoff_complete();
            }
            require(!store.snapshot_active() && !store.snapshot_failed() && store.rehashing() &&
                        load() == ScatterTaskResult::Complete && group.error == WorkError::None &&
                        group.reload_installed && !store.size() && !store.rehashing(),
                    "F5 loader clears the pair after snapshot handoff");
        }
    } else if (name == "txnorder_f8") {
        const auto remote = key_on(server, 1, "txnorder-blind-");
        ScatterRun blind(server, {"MSET", src, "first", remote, "second"});
        for (uint32_t i = 0; i < blind.state->nsub; ++i) {
            const auto sid = blind.state->groups[i].shard;
            require(xshard_execute(Task{&blind.client, 0, sid, blind.state}, server.shard(sid),
                                   blind.request.op,
                                   server.worker_of_shard(sid)) == ScatterTaskResult::Complete,
                    "F8 blind candidate installed before decision");
        }
        require(!shard.watch_add(slice(src), &client, client.watch_generation()),
                "F8 WATCH waits for a blind candidate even without an earlier watcher");
        blind.state->epoch.store(server.atomic_commit(), std::memory_order_release);
        require(shard.watch_add(slice(src), &client, client.watch_generation()),
                "F8 WATCH starts after blind decision");
        shard.watch_remove(slice(src), &client, client.watch_generation());
    } else if (name == "txnorder_f6") {
        std::unique_ptr<MultiExecState> state(
            fixture_allocate_state(server, client, 0, MultiStateKind::Execute));
        require(state != nullptr, "F6 attempt allocated");
        shard.blocking_waiter_added();
        shard.take_blocking_dirty();
        state->decision.aborted.store(true);
        state->finalized.store(true);
        finalize_reservations(*state, shard);
        require(shard.take_blocking_dirty(), "F6 abort re-sweeps claim-skipped blocking serve");
        shard.blocking_waiter_removed();
    } else
        require(false, "known txnorder regression");
    require(refs.load() == 0, "txnorder reservation pins released");
}
}
