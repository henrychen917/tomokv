// Part of CoreConcurrencyTest. Drive real owner fragments without opening sockets.
static void complete(Server& s, IoLoop& io, unsigned expected) {
    std::vector<Task> deferred;
    unsigned done = 0;
    for (unsigned turn = 0; turn < kRobWindow && done < expected; ++turn) {
        for (unsigned i = 0; i < s.nshards(); ++i)  // Reclaim frees the data of a FLUSH in maintenance
            if (s.shard(i).store().reclaim_due()) (void)s.shard(i).store().reclaim_step();
        for (unsigned i = 0; i < s.nthreads(); ++i) {
            auto& owner = s.thread(i);
            xshard_resume_posts(s, owner, io.ring_);
            owner.drain_tasks_unmasked([&](const Task& t) {
                require(t.client && t.scatter, "published scatter");
                each_part(s, t, owner.id(), [&](const Task& part) { deferred.push_back(part); });
            });
        }
        auto wave = std::exchange(deferred, {});
        for (auto& t : wave) {
            auto& op = t.client->rob().at(t.op_id);
            auto& owner = s.thread(s.worker_of_shard(t.shard));
            require(op.scatter_state() == t.scatter, "same attempt");
            if (xshard_execute(t, s.shard(t.shard), op, owner.id()) != ScatterTaskResult::Complete) {
                deferred.push_back(t);
                continue;
            }
            auto finish = xshard_complete(s, owner, io.ring_, t, op);
            if (finish == ScatterFinish::CommitQueued) {
                xshard_queue_commit(s, owner, t);
                xshard_flush_commits(s, owner, io.ring_, &done,
                    [](void* context, Client*) { ++*static_cast<unsigned*>(context); });
            } else if (finish == ScatterFinish::Final) ++done;
            else require(finish == ScatterFinish::Waiting, "lost fragment");
        }
    }
    require(done == expected && deferred.empty(), "all groups finished once");
}

static void receipt(Server& s, IoLoop& io, Client& c, std::string_view expected, unsigned count = 1) {
    for (unsigned i = 0; i < count; ++i) c.rob().at(c.rob().flush_id() + i).state.store(OpState::Done);
    require(c.rob().drain([&](Op& finished) {
        xshard_retire(s, *io.self_, io.ring_, c, finished, io.scatter_pool_, 0,
                      nullptr, nullptr, nullptr);
        op_materialise_code(finished);
        std::string reply;
        if (finished.direct_len) reply.append(finished.direct, finished.direct_len);
        reply.append(finished.reply.data(), finished.reply.size());
        require(reply == expected, "exactly one wire reply");
    }) == count && c.rob().quiesced() && !c.has_atomic_group_io(), "one retirement");
    io.active_.erase(&c);
    io.self_->release_wb_slot(c.wb_slot());
}

// Force one or two grants by leaving exactly that much room. Each arriving
// MSET has a distinct key per shard and no buffered verb to arm pairing.
static void crowd(Server& s, unsigned clients, unsigned grants) {
    IoLoop io;
    io.srv_ = &s;
    io.self_ = &s.thread(0);
    auto& local = io.self_->atomic_admission_state();
    const uint32_t ceiling = 256;
    fixed_window(s, ceiling);
    const auto room = grants * s.nshards();
    uint64_t token = 0, gate = 0;
    require(ceiling > room && s.atomic_try_admit(0, token, ceiling - room) &&
            s.atomic_try_admit(0, gate, room) && local.keys == ceiling, "window filled");
    std::vector<std::unique_ptr<Client>> queue;
    std::vector<std::string> keys;
    for (unsigned j = 0; j < s.nshards(); ++j)
        keys.push_back(key_on(s, j, "fan-"));
    for (unsigned i = 0; i < clients; ++i) {
        auto& c = *queue.emplace_back(std::make_unique<Client>(-1));
        client(io, c, i + 1);
        std::vector<std::string> args{"MSET"};
        for (auto& key : keys) {
            args.push_back(key);
            args.push_back(std::to_string(i));
        }
        append(c, args);
        parse(io, c);
        require(c.has_input() && c.capacity_wait() && c.atomic_backpressure() &&
                !c.rob().in_flight() && !s.atomic_apply_inflight(), "unpublished crowd");
    }
    unsigned tries = 0;
    require(io.capacity_waiters_.size() == clients && !retry(io, tries) && !tries,
            "no parse attempts at hard ceiling");
    for (unsigned tid = 0; tid < s.nthreads(); ++tid)
        require(s.thread(tid).task_free_slots(0) == s.thread(tid).task_capacity(0),
                "zero physical debt while all heads parked");
    s.atomic_retire_group(0, gate);
    for (unsigned i = 0; i < clients; i += grants) {
        const unsigned count = std::min(grants, clients - i);
        require(retry(io, tries) == count && io.capacity_waiters_.size() == clients - i - count,
                "exact grant count");
        require(local.keys == token + count * s.nshards(), "exact admitted width");
        for (unsigned j = i; j < i + count; ++j)
            require(queue[j]->rob().in_flight() == 1 && !queue[j]->capacity_wait(),
                    "oldest grant wins");
        complete(s, io, count);
        for (unsigned j = i; j < i + count; ++j) receipt(s, io, *queue[j], "+OK\r\n");
        require(local.keys == token && s.atomic_inflight() == 1 && !s.atomic_apply_inflight(), "all grants returned");
    }
    s.atomic_retire_group(0, token);
    require(!local.keys && !s.atomic_inflight() && tries == clients,
            "every admitted head completed once");
    release_records(s);
    io.scatter_pool_.reap_deferred(UINT32_MAX);
    std::printf("crowd clients=%u keys=%u grants=%u attempts=%u share=%llu\n",
                clients, s.nshards(), grants, tries, static_cast<unsigned long long>(ceiling));
}

static void move(Server& s) {
    IoLoop io;
    io.srv_ = &s;
    auto& src = *(io.self_ = &s.thread(0));
    auto& dst = s.thread(s.worker_of_shard(1));
    Client c(-1);
    client(io, c, 17);
    auto a = key_on(s, 0, "src"), b = key_on(s, 1, "dst");
    Op& op = *c.rob().acquire();
    for (auto arg : {Slice("BLMOVE"), slice(a), slice(b), Slice("LEFT"), Slice("RIGHT"), Slice("0")})
        require(op.push_arg(arg), "move argument");
    op.spec = command_lookup(op.arg(0));
    BlockingDispatch dispatch;
    require(blocking_prepare(s, c, op, 0, dispatch) == BlockingPrepare::Ready, "blocking registration");
    op.attach_blocking_state(dispatch.state);
    c.set_blocked(true);
    c.barrier_acquire(BarrierOwner::Blocking);
    c.rob().publish();
    dispatch.state->phase.store(BlockingPhase::MoveRequested);
    require(local(s, {"RPUSH", a, "once"}) == ":1\r\n", "one source value");
    const auto n = fill(dst, src);
    require(!io.capacity_resume_move(&c) && c.capacity_wait() && !s.atomic_inflight() &&
            !s.atomic_apply_inflight() && c.rob().in_flight() == 1, "move parked without a lease");
    unsigned tries = 0;
    require(!retry(io, tries) && !tries, "move did not parse a second frame");
    pop(dst);
    require(src.take_task_room() && retry(io, tries) == 1 && !tries && !c.capacity_wait() &&
            op.has_scatter_state() && src.atomic_admission_state().keys == 2, "move resumed on its own turn");
    for (unsigned i = 1; i < n; ++i) pop(dst);
    complete(s, io, 1);
    receipt(s, io, c, "$4\r\nonce\r\n");
    require(local(s, {"LLEN", a}) == ":0\r\n" && local(s, {"LLEN", b}) == ":1\r\n" &&
            !c.blocked() && !c.scatter_barrier() && !src.atomic_admission_state().keys, "one transfer, fully retired");
    release_records(s);
    io.scatter_pool_.reap_deferred(UINT32_MAX);
}

static void holder(Server& s, bool remove_floor) {
    IoLoop io;
    io.srv_ = &s;
    auto& src = *(io.self_ = &s.thread(0));
    auto& dst = s.thread(s.worker_of_shard(0));
    unsigned other = 1, alias = 1;
    while (s.worker_of_shard(other) == dst.id()) ++other;
    while (s.worker_of_shard(alias) != dst.id()) ++alias;
    Client c(-1);
    client(io, c, 1);
    // Most reads are one task for each worker. This one still is one for each shard.
    append(c, {"XREAD", "STREAMS", key_on(s, 0, "a"), key_on(s, alias, "b"), "0", "0"});
    parse(io, c);
    auto& op = c.rob().at(0);
    auto* state = op.scatter_state();
    require(state && state->nsub == 2 && dst.drain_tasks_unmasked([](const Task&){}) == 2,
            "captured two-fragment wave");
    Task t{&c, 0, 0, state};
    auto n = fill(dst, src);
    publish_owner_wave(s, src, io.ring_, t, *state);
    require(src.task_line().waves == state && !dst.task_free_slots(0), "holder on full lane");
    unsigned posted = 0;
    for (unsigned i = 0; i < 2; ++i) {
        pop(dst);
        if (remove_floor) src.task_line().holder = {};
        if (src.fresh_task_slots(dst)) require(dst.post_task_quiet(0, {}, src.sig()), "younger");
        auto& healthy = s.thread(s.worker_of_shard(other));
        require(src.fresh_task_slots(healthy) && healthy.post_task_quiet(0, {}, src.sig()),
                "disjoint arrival");
        pop(healthy);
        posted += xshard_resume_posts(s, src, io.ring_);
    }
    require(posted == 1 && !src.task_line().waves && src.task_line().holder.empty(),
            "two single releases must complete the older post");
    for (unsigned i = 2; i < n; ++i) pop(dst);
    complete(s, io, 1);
    receipt(s, io, c, "*-1\r\n");
    require(src.fresh_task_slots(dst) == n && dst.post_task_quiet(0, {}, src.sig()),
            "fresh work resumes");
    pop(dst);
}

static void self_repost(Server& s) {
    auto a = key_on(s, 0, "run"), b = key_on(s, 1, "read");
    Client c(-1);
    c.set_id(777);
    Request request({"EVAL", "return 7", "2", a, b});
    ScatterArenaPool pool;
    ScatterDispatch dispatch;
    require(xshard_prepare(s, request.op, pool, 0, c.id(), dispatch, false, &c) == ScatterPrepare::Ready,
            "prepare real script");
    require(s.thread(0).atomic_admission_state().keys == 2, "two script keys");
    auto& state = *dispatch.state;
    state.now_cut_ms = now_realtime_ms();
    state.script_cut = s.atomic_snapshot();
    state.script_phase = ScriptPhase::Read;
    state.phase = 1;
    const auto keys = script_select_positions(state, ScriptPhase::Read);
    reset_groups(state);
    build_groups(state, state.hop2, keys);
    require(state.nsub == 2, "cross-owner read");
    for (unsigned i = 0; i < state.nsub; ++i) {
        const auto sid = state.groups[i].shard;
        require(xshard_execute(Task{&c, 0, sid, &state}, s.shard(sid), request.op,
                               s.worker_of_shard(sid)) == ScatterTaskResult::Complete, "read");
    }
    auto& src = s.thread(s.worker_of_shard(state.script_coordinator_shard));
    Task t{&c, 0, state.script_coordinator_shard, &state};
    Ring ring;
    auto n = fill(src, src);
    require(script_post_phase<false>(s, src, ring, t, state, ScriptPhase::Run) ==
                ScriptPostResult::Posted && state.pending.fetch_sub(1) == 2 &&
            src.task_line().waves == &state, "full script self post");
    pop(src);
    require(xshard_resume_posts(s, src, ring) == 1 && !src.task_line().waves, "resumed self");
    unsigned runs = 0;
    require(src.drain_tasks_unmasked([&](const Task& task) {
        if (!task.client) return;
        require(task.scatter == &state && ++runs == 1 &&
                xshard_execute(task, s.shard(task.shard), request.op, src.id()) ==
                    ScatterTaskResult::Complete, "coordinator RUN");
    }) == n && runs == 1 && state.pending.fetch_sub(1) == 1, "one script wave");
    // This script never enters APPLY. Its arena has no constructed record slots.
    state.aborted.store(true);
    xshard_destroy(&state, pool, 0);
    require(!s.thread(0).atomic_admission_state().keys, "script returned both keys");
}

// Each visit releases one slot. What is there when the turn begins keeps its
// age over interruptions. A later frame on the same socket does not.
static void age(Server& s) {
    IoLoop io;
    io.srv_ = &s;
    auto& src = *(io.self_ = &s.thread(0));
    auto& dst = s.thread(s.worker_of_shard(0));
    auto key = key_on(s, 0, "age");
    Client first(-1), next(-1);
    client(io, first, 1);
    client(io, next, 2);
    auto n = fill(dst, src);
    for (auto* c : {&first, &first, &next}) append(*c, {"SET", key, "v"});
    parse(io, first);
    parse(io, next);
    require(io.capacity_waiters_.size() == 2, "both prefixes waiting");
    append(first, {"SET", key, "new"});
    unsigned tries = 0;
    bool begun = false;
    for (auto* c : {&first, &first, &first, &next, &first}) {
        const auto before = c->rob().dispatch_id();
        if (before && !std::exchange(begun, true)) append(first, {"SET", key, "newer"});
        pop(dst);
        require(retry(io, tries) == 1, "one progress turn per release");
        parse(io, first);
        parse(io, next);
        require(c->rob().dispatch_id() == before + 1 && !dst.task_free_slots(0),
                "frozen prefix before peer before later arrival");
    }
    for (unsigned i = 5; i < n; ++i) pop(dst);
    const Client* order[] = {&first, &first, &first, &next, &first};
    unsigned index = 0;
    require(dst.drain_tasks_unmasked([&](const Task& t) {
        require(index < std::size(order) && t.client == order[index++], "physical FIFO");
    }) == 5 && io.capacity_waiters_.empty(), "finite gate");
}

static void close_storm(Server& s) {
    IoLoop io;
    io.srv_ = &s;
    auto& src = *(io.self_ = &s.thread(0));
    auto& dst = s.thread(s.worker_of_shard(0));
    auto a = key_on(s, 0, "closed"), b = key_on(s, 1, "peer");
    const auto n = fill(dst, src);
    std::vector<std::unique_ptr<Client>> queue;
    for (unsigned i = 0; i < n; ++i) {
        auto& c = *queue.emplace_back(std::make_unique<Client>(-1));
        client(io, c, i + 1);
        append(c, {"MSET", a, "v", b, "w"});
        parse(io, c);
        require(c.capacity_wait() && !c.rob().in_flight() && !s.atomic_inflight() &&
                !s.atomic_apply_inflight(), "no parked grant");
    }
    require(io.capacity_waiters_.size() == n && !src.task_line().fresh.empty(), "armed storm");
    pop(dst);
    unsigned visits = 0;
    io.capacity_wait_retry([&](Client* c) {
        require(c == queue.front().get() && !visits++, "surviving oldest");
        for (unsigned i = 1; i < n; ++i) {
            queue[i]->mark_closing();
            io.capacity_wait_forget(queue[i].get());
            src.release_wb_slot(queue[i]->wb_slot());
            queue[i].reset();
        }
        parse(io, *c);
    });
    require(visits && io.capacity_waiters_.empty() && src.task_line().fresh.empty(),
            "cancelled successors unlinked");
    for (unsigned i = 1; i < n; ++i) pop(dst);
    complete(s, io, 1);
    receipt(s, io, *queue.front(), "+OK\r\n");
    require(!s.atomic_inflight() && !s.atomic_apply_inflight(), "all pressure gone");
    release_records(s);
    io.scatter_pool_.reap_deferred(UINT32_MAX);
    std::printf("close waiters=%u cancelled=%u completed=1\n", n, n - 1);
}

// E.X04's pressure rows drive the real blind refusal. Start here with a
// published one-owner EXEC, inject that refusal at owner arrival, and drive
// the replacement through each F2 wait source before its one successful post.
static void exec_age(Server& s, IoLoop& io, ThreadCtx& dst, Client& c, const std::string& key) {
    auto& src = *io.self_;
    auto& op = c.rob().at(2);
    auto* old = static_cast<MultiExecState*>(op.multi_state());
    require(old && old->admitted && !old->attempt, "first EXEC published");
    const auto stamp = old->decision.age_ns;
    const auto origin = old->decision.age_io;
    const auto sequence = old->decision.age_seq;
    const auto hash = FlatStore::hash_key(Slice(key.data(), key.size()));
    require(stamp && sequence && !s.txn_key_refused(hash), "no prior refusal");
    unsigned posted = 0;
    dst.drain_tasks_unmasked([&](const Task& t) {
        if (!t.client) return;
        require(t.client == &c && t.op_id == 2 && ++posted == 1, "one original task");
        multi_refused(*old);
        complete_multi_owner_record_refs(*old, dst.id());
    });
    require(posted && s.txn_key_refused(hash), "EXEC refusal actually listed");
    old->doomed = true;
    old->finalized.store(true);
    s.atomic_apply_close(src.id(), old->apply_open);
    multi_bind_retry_lane(s, src.id());
    multi_enqueue_retry(*old);
    auto asleep = [&] {
        require(!multi_owner_pass_entry(io) && io.multi_wait_ == &old->retry &&
                !s.multi_retry_lane(src.id()).head.load() && op.multi_state() == old &&
                old->admitted && s.atomic_inflight() == 1 && !s.atomic_apply_inflight() &&
                s.txn_key_refused(hash), "sleep lost listing, leaked apply, or spun");
    };
    s.set_snapshot_atomic_barrier(true);
    asleep();
    require(io.multi_barrier_, "held by snapshot");
    fill(dst, src);
    s.set_snapshot_atomic_barrier(false);
    asleep();
    require(src.task_line().retry.count[dst.id()] == 1, "one replacement slot owed");
    pop(dst);
    require(src.take_task_room() && multi_owner_pass_entry(io) && !io.multi_wait_,
            "one slot wakes the replacement");
    auto* next = static_cast<MultiExecState*>(op.multi_state());
    require(next && next != old && next->attempt == 1 && next->admitted &&
            next->decision.age_ns == stamp && next->decision.age_io == origin &&
            next->decision.age_seq == sequence && s.txn_key_refused(hash) &&
            s.atomic_inflight() == 1 && s.atomic_apply_inflight() == 1,
            "replacement inherits the original age, listing and admission");
}

static void rlmix(Server& s) {
    IoLoop io;
    ExLoop ex;
    ex.srv_ = io.srv_ = &s;
    auto& src = *(ex.self_ = io.self_ = &s.thread(0));
    ex.read_local_.impl = std::make_unique<ReadLocalExImpl>();
    auto& lane = ex.read_local_impl();
    const auto k = src.task_capacity(src.id());
    lane.lane = std::make_unique<ReadLocalExImpl::LaneEntry[]>(k);
    lane.lane_fallbacks = std::make_unique<ReadLocalFallbackReason[]>(k);
    lane.lane_mask = k - 1;
    lane.lane_admit_cap = k;
    require(lane.deferred.init(&s, &src), "read-local reaper");
    src.bind_read_local_retire_sink(*lane.deferred.sink());
    src.set_read_local_lane_active(true);
    src.publish_read_local_quiescent(s.read_local_epoch());
    io.fused_executor_ = &ex;
    io.refresh_notify_config();
    io.read_local_bookkeeping_ = true;
    ex.bind_fused_completion(nullptr, [](void*, Client*) {});
    ex.bind_read_local_demotion(&io, [](void* p, Client* c, const uint64_t* ids,
            const ReadLocalFallbackReason* why, uint32_t n, uint32_t& lowered) {
        return static_cast<IoLoop*>(p)->fused_demote_local_read_batch(c, ids, why, n, lowered);
    });
    auto& home = s.shard(1).store();
    home.configure_read_local(true, *lane.deferred.sink());
    auto key = key_on(s, 1, "burst");
    auto& stats = src.read_local_stats();
    for (unsigned wave = 0; wave < 2; ++wave) {
        std::vector<std::unique_ptr<Client>> queue;
        auto make = [&]() -> Client& {
            auto& c = *queue.emplace_back(std::make_unique<Client>(-1));
            client(io, c, queue.size());
            c.rob().set_read_local_arm_stats(src.read_local_arm_stats_or_null());
            return c;
        };
        for (unsigned i = 0; i < k;) {
            auto& c = make();
            const auto batch = std::min(kGenthreadIfidBatchOps, k - i);
            for (unsigned j = 0; j < batch; ++j) append(c, {"GET", key});
            parse(io, c);
            i += batch;
            require(lane.lane_count == i && c.rob().pending_read_local_count() == batch,
                    "no parser drain or suppression");
        }
        auto& waiter = make();
        append(waiter, {"GET", key});
        parse(io, waiter);
        require(waiter.capacity_wait() && waiter.has_input() && !waiter.rob().in_flight() &&
                stats.defer_lane_full == wave + 1 && !stats.defer_quota, "physical full only");
        unsigned tries = 0;
        require(!retry(io, tries) && !tries && ex.drain_local_reads() == k, "full then drained");
        require(lane.lane_count == 0 && !lane.lane_demotion_demand && stats.hits ==
                (wave + 1) * k + wave, "all reads served locally before rearm");
        require(retry(io, tries) == 1 && tries == 1, "one retry after quiet");
        require(lane.lane_count == 1 && ex.drain_local_reads() == 1, "one more local GET");
        require(!lane.lane_count && !lane.lane_demotion_demand, "no read debt");
        unsigned done = 0;
        for (auto& c : queue) {
            done += c->rob().drain([](Op& op) { require(!op.has_scatter_state(), "local GET"); });
            require(c->rob().quiesced(), "no lingering handle");
            io.active_.erase(c.get());
            src.release_wb_slot(c->wb_slot());
        }
        require(done == k + 1, "exact read total");
    }
    std::printf("rlmix K=%u full=%llu quota=0 reads=%u\n", k,
                static_cast<unsigned long long>(stats.defer_lane_full), 2 * (k + 1));
}

static void flush(Server& s) {
    IoLoop io;
    io.srv_ = &s;
    auto& src = *(io.self_ = &s.thread(0));
    src.bind_io_context(&io);
    multi_bind_retry_lane(s, src.id());
    auto& dst = s.thread(s.worker_of_shard(0));
    auto key = key_on(s, 0, "flush");
    require(local(s, {"SET", key, "v"}) == "+OK\r\n", "seed before flush");
    Client c(-1);
    client(io, c, 1);
    auto n = fill(dst, src);
    append(c, {"FLUSHALL"});
    parse(io, c);
    require(c.capacity_wait() && !c.rob().in_flight() && !s.atomic_inflight() &&
            !s.atomic_apply_inflight(), "unpublished FLUSH returns all resources");
    for (unsigned i = 0; i < n; ++i) pop(dst);
    unsigned tries = 0;
    require(retry(io, tries) == 1 && c.rob().in_flight() == 1, "one FLUSH retry");
    auto& op = c.rob().at(0);
    auto* state = op.scatter_state();
    require(state && state->kind == Kind::Flush && state->nsub == s.nshards() &&
            io.self_->atomic_admission_state().keys == 1, "FLUSH root");
    unsigned done = 0, tasks = 0;
    std::vector<Task> deferred;
    for (unsigned i = 0; i < s.nthreads(); ++i)
        tasks += s.thread(i).drain_tasks_unmasked([&](const Task& t) {
            require(t.scatter == state, "same FLUSH attempt");
            deferred.push_back(t);
        });
    for (unsigned turn = 0; !deferred.empty() && turn < kRobWindow; ++turn) {
        auto wave = std::exchange(deferred, {});
        for (const auto& t : wave) {
            auto& owner = s.thread(s.worker_of_shard(t.shard));
            if (xshard_execute(t, s.shard(t.shard), op, owner.id()) != ScatterTaskResult::Complete) {
                deferred.push_back(t);
                continue;
            }
            auto finish = xshard_complete(s, owner, io.ring_, t, op);
            if (finish == ScatterFinish::CommitQueued) {
                xshard_queue_commit(s, owner, t);
                xshard_flush_commits(s, owner, io.ring_, &done,
                        [](void* ctx, Client*) { ++*static_cast<unsigned*>(ctx); });
            } else require(finish == ScatterFinish::Waiting, "range completion");
        }
    }
    require(tasks == s.nshards() && !done && state->phase == 2, "decided, no reply yet");
    n = fill(dst, src);
    require(!multi_owner_pass_entry(io) && io.multi_wait_ && !src.task_line().retry.empty(),
            "collapse held behind full lane");
    const auto need = src.task_line().retry.count[dst.id()];
    require(need && need <= s.nshards(), "actual collapse demand");
    for (unsigned i = 0; i < need; ++i) pop(dst);
    require(src.take_task_room(), "collapse release");
    s.set_snapshot_atomic_barrier(true);
    require(xshard_flush_snapshot_progress(s, src) && !io.multi_wait_, "snapshot pump posts holder");
    for (unsigned i = need; i < n; ++i) pop(dst);
    complete(s, io, 1);
    receipt(s, io, c, "+OK\r\n");
    require(!s.atomic_apply_inflight() && !s.atomic_inflight() && !io.self_->atomic_admission_state().keys, "FLUSH retired");
    require(src.task_line().retry.empty() && src.fresh_task_slots(dst) == n,
            "snapshot pump left stale room priority");
    s.set_snapshot_atomic_barrier(false);
    require(local(s, {"EXISTS", key}) == ":0\r\n", "range collapsed");
    src.bind_io_context(nullptr);
    release_records(s);
    io.scatter_pool_.reap_deferred(UINT32_MAX);
}

// Two identical waves over the same stores and arena. Count the complete
// physical mesh before executing a single fragment of either wave.
static void cold_warm(Server& s) {
    IoLoop io;
    io.srv_ = &s;
    io.self_ = &s.thread(0);
    fixed_window(s, 256);
    const unsigned groups = 256 / s.nshards(), keys = groups * s.nshards();
    require(groups, "whole test groups");
    unsigned workers = 0;  // each command is one task for each worker with shards
    for (unsigned i = 0; i < s.nthreads(); ++i)
        for (unsigned sid = 0; sid < s.nshards(); ++sid)
            if (s.worker_of_shard(sid) == i) { ++workers; break; }
    for (unsigned wave = 0; wave < 2; ++wave) {
        std::vector<std::unique_ptr<Client>> clients;
        for (unsigned i = 0; i < groups; ++i) {
            auto& c = *clients.emplace_back(std::make_unique<Client>(-1));
            client(io, c, i + 1);
            auto prefix = "cold-" + std::to_string(i) + "-";
            std::vector<std::string> args{"MSET"};
            for (unsigned sid = 0; sid < s.nshards(); ++sid) {
                args.push_back(key_on(s, sid, prefix.c_str()));
                args.push_back(std::to_string(wave));
            }
            append(c, args);
            parse(io, c);
            require(c.rob().in_flight() == 1 && !c.capacity_wait(), "all groups admitted");
        }
        unsigned occupancy = 0;
        for (unsigned i = 0; i < s.nthreads(); ++i)
            occupancy += s.thread(i).task_capacity(0) - s.thread(i).task_free_slots(0);
        require(occupancy == groups * workers && s.atomic_inflight() == groups && io.self_->atomic_admission_state().keys == keys,
                "all posted with exact key count");
        complete(s, io, groups);
        for (auto& c : clients) receipt(s, io, *c, "+OK\r\n");
        require(!s.atomic_inflight() && !s.atomic_apply_inflight(), "all roots retired");
        std::printf("%s tasks=%u groups=%u\n", wave ? "warm" : "cold", occupancy, groups);
    }
    release_records(s);
    io.scatter_pool_.reap_deferred(UINT32_MAX);
}

// A route mismatch is a published holder, even when its new lane is
// physically full. A later stale sibling must not use the released slot.
static void stale(Server& s) {
    ExLoop ex;
    ex.srv_ = &s;
    auto& src = *(ex.self_ = &s.thread(0));
    int32_t sid = 0;
    while (s.worker_of_shard(sid) == src.id()) ++sid;
    auto& dst = s.thread(s.worker_of_shard(sid));
    const auto n = fill(dst, src);
    Client c(-1);
    c.set_id(77);
    require(ex.forward_stale_task(Task{&c, 0, sid, nullptr}) && ex.stale_tasks_.size() == 1,
            "withheld stale forward");
    pop(dst);
    require(src.take_task_room() && !src.fresh_task_slots(dst) && dst.task_free_slots(0) == 1,
            "fresh start stole stale forward's slot");
    require(ex.forward_stale_task(Task{&c, 1, sid, nullptr}) && ex.stale_tasks_.size() == 2,
            "younger stale task passed sibling");
    require(ex.service_stale_forwards() == 1 && ex.stale_tasks_.size() == 1, "first forward");
    pop(dst);
    require(!src.fresh_task_slots(dst) && ex.service_stale_forwards() == 1 &&
            ex.stale_tasks_.empty(), "promote next stale before fresh");
    for (unsigned i = 2; i < n; ++i) pop(dst);
    uint64_t id = 0;
    require(dst.drain_tasks_unmasked([&](const Task& t) {
            require(t.client == &c && t.op_id == id++ && t.shard == sid, "forward FIFO");
        }) == 2 && src.fresh_task_slots(dst) == n, "no lingering priority");
}

static void lost_credit(Server& s) {
    IoLoop io;
    io.srv_ = &s;
    io.self_ = &s.thread(0);
    uint64_t token = 0;
    auto& local = s.thread(0).atomic_admission_state();
    const uint32_t window = 256;
    fixed_window(s, window);
    require(s.atomic_try_admit(0, token, window) && token == window, "fill this worker's window");
    const auto k = key_on(s, 0, "a"), m = key_on(s, 1, "b");
    Client first(-1), second(-1);
    client(io, first, 1);
    client(io, second, 2);
    for (auto* c : {&first, &second}) {
        append(*c, {"MSET", k, "one", m, "one"});
        parse(io, *c);
        require(c->capacity_wait() && c->has_frame() && !c->rob().in_flight(),
                "credit wait on first MSET");
    }
    s.atomic_retire_group(0, token);
    require(!s.atomic_try_admit(0, token, 1), "fresh arrival cannot pass the line");
    require(s.atomic_try_admit(0, token, window - 1, true) == false, "force respects line");
    unsigned visits = 0;
    io.capacity_wait_retry([&](Client* c) {
        require(c == &first && ++visits == 1, "oldest receives the only grant");
        require(s.atomic_try_admit(0, token, window - 1), "one key of room");
        parse(io, *c);
    });
    require(visits == 1 && !first.capacity_wait() && first.rob().in_flight() == 1 &&
            second.capacity_wait() && second.has_frame() && !second.rob().in_flight(),
            "younger stays parked");
    complete(s, io, 1);
    receipt(s, io, first, "+OK\r\n");
    require(retry(io, visits) == 1 && visits == 2 && !second.capacity_wait(), "next grant");
    complete(s, io, 1);
    receipt(s, io, second, "+OK\r\n");
    require(local.keys == token && local.active == 1, "both MSET receipts returned");
    s.atomic_retire_group(0, token);
    require(!s.atomic_inflight() && !local.keys, "all keys returned");
    release_records(s);
}

// Start a visit with exactly one key free. Keep the receipt through a
// pass boundary. Only the original buffered suffix may use its permission.
static void paused_window(Server& s) {
    auto& state = s.thread(0).atomic_admission_state();
    uint64_t base, first, second, rejected;
    fixed_window(s, 256);
    require(s.atomic_try_admit(0, base, 255), "one key free");
    PassRequests pass;
    auto* previous = std::exchange(pass_requests_local, &pass);
    Client c(-1);
    c.set_id(77);
    append(c, {"MSET", "one", "v", "two", "v"});
    {
        PassVisit visit(c, kRobWindow);
        visit.enter(state.visit);
        require(s.atomic_try_admit(0, first, 2) && first == 2, "first group crosses the limit");
    }
    require(pass.paused.at(&c).window_open && state.visit == atomic_window::Visit::None &&
            !s.atomic_try_admit(0, rejected, 1), "cannot leak an open visit to a fresh frame");
    const auto original = c.rlen();
    append(c, {"MSET", "later", "v"});
    {
        PassVisit visit(c, kRobWindow);
        visit.enter(state.visit);
        require(visit.resumed && visit.limit == original && s.atomic_try_admit(0, second, 3) &&
                second == 3 && state.keys == base + 5, "resume only the original suffix");
        visit.incomplete = true;
    }
    require(pass.paused.empty() && !s.atomic_try_admit(0, rejected, 1), "later input needs room");
    s.atomic_retire_group(0, first);
    s.atomic_retire_group(0, second);
    require(state.keys == base && state.active == 1, "receipts restore one free key");
    s.atomic_retire_group(0, base);
    require(!state.keys && !state.active && !s.atomic_inflight(), "visit fully retired");
    pass_requests_local = previous;
}
