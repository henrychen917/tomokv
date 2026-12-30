// FLUSH's whole-shard unit. Included in xshard.cc beside the other cold units.
namespace tomo {

// A cold boundary also gives the PAD-A control a single auditable routing edge.
[[gnu::noinline]] bool xshard_flush_command(const Op& op) {
    if (!op.spec) return false;
    const CommandVerb verb = op.spec->verb();
    return verb == CommandVerb::FlushAll || verb == CommandVerb::FlushDb;
}

bool Shard::watch_reserve_flush(int physical_db, const void* token, std::atomic<uint64_t>* epoch,
                                std::atomic<bool>* aborted, std::atomic<uint32_t>* refs) {
    try {
        // A second reservation of the same key only finds the first.
        watch_visit_changed([&](uint8_t ns) { return physical_db < 0 || ns == physical_db; },
                            [&](WatchRecord& record, bool changed) {
                                if (changed)
                                    watch_reserve_write(record.slice(), nullptr, 0, token, epoch,
                                                        aborted, refs);
                            });
        return !aborted->load(std::memory_order_acquire);
    } catch (const std::bad_alloc&) {
        return false;
    }
}

[[gnu::cold, gnu::noinline]] ScatterPrepare xshard_prepare_flush(
    Server& server, Op& op, ScatterArenaPool& pool, uint32_t io, uint64_t origin,
    ScatterDispatch& dispatch, bool force_atomic, Client* origin_client) {
    if (!command_validate_all_shards(op)) return ScatterPrepare::Error;
    uint64_t generation = 0;
    if (!force_atomic && !server.atomic_try_admit(io, generation, 1, true))
        return dispatch.refused_admission(true);
    const size_t bytes = arena_layout_bytes(Kind::Flush, 0, server.nshards(), server.nshards(),
                                            false, true, server.nthreads(), false);
    pool.bind(server, io);
    void* memory = pool.acquire(bytes);
    if (!memory) {
        if (!force_atomic) server.atomic_retire_group(io, generation);
        set_oom(op);
        return ScatterPrepare::Error;
    }
    auto* state = new (memory) ScatterState;
    state->kind = Kind::Flush;
    state->atomic_apply = state->atomic_group = true;
    state->server = &server;
    state->phase = 1;
    state->barrier = true;
    state->pooled = true;
    state->arena_generation = pool.generation_;
    state->owner_io = io;
    state->owner_slots = server.nthreads();
    state->origin_conn_id = origin;
    state->admitted = !force_atomic;
    state->admission_generation = generation;
    state->now_cut_ms = atomic_flush_now_ms();
    state->arena_bytes = bytes;
    state->arena_charged = command_client_arena(origin, origin_client, arena_charge(*state), true);
    state->group_cap = state->shard_slots = state->nsub = server.nshards();
    init_arena_arrays(*state);
    if (state->admitted && !try_apply_open(server, io, state->apply_open)) {
        xshard_abandon_unpublished(state, pool, io);
        return ScatterPrepare::Backpressure;
    }
    for (uint32_t i = 0; i < state->nsub; ++i) {
        state->groups[i].shard = i;
        state->shard_groups[i] = i;
    }
    state->pending.store(state->nsub, std::memory_order_relaxed);
    if (!force_atomic &&
        (!txn_group_prepare(*state, server, io, &pool) || !aof_prepare_scatter_group(*state))) {
        xshard_abandon_unpublished(state, pool, io);
        set_oom(op);
        return ScatterPrepare::Error;
    }
    dispatch.state = state;
    dispatch.nshards = state->nsub;
    dispatch.barrier = dispatch.atomic_write = true;
    return ScatterPrepare::Ready;
}

namespace {

[[gnu::noinline]] void flush_cancel_group_record(AtomicEntry& entry) {
    auto& group = *entry.group;
    const uint32_t shard =
        entry.namespace_range ? entry.begin : group.keys[group.key_order[entry.begin]].shard;
    txn_group_cancel(group, shard);
}

[[gnu::cold, gnu::noinline]] ScatterTaskResult execute_flush(const Task& task, Shard& shard,
                                                             Op& op) {
    auto& state = *task.scatter;
    auto& group = *group_for(state, shard.id());
    auto& store = shard.store();
    const int ns = op.spec->verb() == CommandVerb::FlushDb ? op.physical_db : -1;
    if (state.phase == 1) {
        if (!txn_group_ready(state, shard, op))
            return state.aborted.load(std::memory_order_acquire) ? ScatterTaskResult::Complete
                                                                 : ScatterTaskResult::Defer;
        if (state.aborted.load(std::memory_order_acquire)) return ScatterTaskResult::Complete;
        if (!group.aux) group.aux = new (std::nothrow) GroupAux;
        if (!group.aux) {
            group.error = WorkError::Oom;
            state.aborted.store(true, std::memory_order_release);
            return ScatterTaskResult::Complete;
        }
        group.aux->flush_changed = store.flush_removes(ns);
        if (!shard.watch_reserve_flush(ns, &state, &state.epoch, &state.aborted,
                                       &state.watch_refs)) {
            group.error = WorkError::Oom;
            state.aborted.store(true, std::memory_order_release);
            return ScatterTaskResult::Complete;
        }
        group.aux->flush_range =
            store.atomic_install_flush(&state, ns, &state.epoch, &state.aborted, &state.record_refs,
                                       state.origin_conn_id, shard.id());
        if (!group.aux->flush_range) {
            group.error = WorkError::Oom;
            state.aborted.store(true, std::memory_order_release);
        }
        return ScatterTaskResult::Complete;
    }
    if (group.aux && group.aux->flush_waiting) {
        if (!store.flush_join()) return ScatterTaskResult::Defer;
        group.aux->flush_waiting = false;
        return ScatterTaskResult::Complete;
    }
    auto* range = group.aux ? group.aux->flush_range : nullptr;
    if (!range) return ScatterTaskResult::Complete;
    // The range waits until it is decided for every reader, and until none that began before is
    // left. While the watermark stands below its ticket, each new reader is one of those.
    if (!state.aborted.load(std::memory_order_acquire))
        (void)state.server->atomic_commit_decided(state.epoch.load(std::memory_order_acquire),
                                                  true);
    const uint64_t cutoff = state.server->atomic_snapshot();
    const uint64_t floor = state.server->atomic_read_floor();
    if (!store.atomic_flush_ready(range, floor, cutoff)) {
        // Both rings: the commit that holds the watermark back, and the last read from before.
        const uint64_t ticket = state.epoch.load(std::memory_order_acquire);
        if (!state.aborted.load(std::memory_order_acquire) &&
            (cutoff < ticket ? state.server->await_commit(ticket)
                             : floor <= ticket && state.server->await_read_floor(ticket)))
            step_wait_known = false;  // over meanwhile: look again
        return ScatterTaskResult::Defer;
    }
    if (!state.aborted.load(std::memory_order_acquire)) {
        if (store.flush_busy()) return ScatterTaskResult::Defer;
        const bool sync = op.argc() != 2 || !op.arg(1).eq_icase("async");
        if (!store.atomic_flush_has_post(*range))
            store.detach_flush(ns, sync);
        else if (!store.atomic_flush_erase(*range, sync))
            return ScatterTaskResult::Defer;
        if (group.aux->flush_changed && (shard.notify_mask() & NOTIFY_SAVE))
            shard.note_save_change();
        shard.publish_size();
        group.aux->flush_waiting = sync && !store.flush_join();
        if (shard.has_blocking_waiters()) shard.set_blocking_dirty();
        // One invalidation per completed range operation. Shard zero
        // always participates in both FLUSH variants.
        if (shard.id() == 0) state.server->invalidate_dispatch();
        atomic_flush_counters.collapses.fetch_add(1, std::memory_order_relaxed);
    }
    group.aux->flush_range = nullptr;
    store.atomic_flush_release(range);
    return group.aux->flush_waiting ? ScatterTaskResult::Defer : ScatterTaskResult::Complete;
}

void flush_aof_emit(ScatterState& state, Shard& shard, Op& op) {
    if (state.phase != 1 || !state.aof_group || state.aborted.load(std::memory_order_acquire))
        return;
    auto& producer = shard.store().aof();
    if (!producer.begin_group(state.aof_group)) return aof_refuse_scatter_group(state, shard);
    bool ok =
        producer.record_group_flush(op.spec->verb() == CommandVerb::FlushDb ? op.physical_db : -1);
    ok &= producer.finish_group();
    if (!ok) aof_refuse_scatter_group(state, shard);
}

// The existing IO retry lane owns phase-two dispatch backpressure, so a full
// owner channel can never discard an already committed flush.
void flush_after_decision(Server& server, ThreadCtx& self, Ring& ring, ScatterState& state) {
    if (!state.aborted.load(std::memory_order_acquire))
        atomic_flush_counters.units.fetch_add(1, std::memory_order_relaxed);
    state.phase = 2;
    // The retry consumer may retire the state as soon as it is published. Its next pass refreshes
    // completed read cuts before redispatching the collapse.
    multi_post_node(server, self, &ring, state.owner_io, state.group_attempt()->retry);
}

template <bool IofusedPrivateQueue>
bool flush_redispatch(Server& server, ThreadCtx& self, Ring& ring, ScatterState& state) {
    uint32_t needed[kMaxThreads] = {};
    for (uint32_t i = 0; i < state.nsub; ++i)
        ++needed[server.worker_of_shard(state.groups[i].shard)];
    for (uint32_t tid = 0; tid < server.nthreads(); ++tid)
        if (needed[tid] && !self.retry_task_room(server.thread(tid), needed)) return false;
    state.pending.store(state.nsub, std::memory_order_release);
    // The last post lets the wave complete; nothing of the state is read after it.
    const uint32_t nsub = state.nsub;
    for (uint32_t i = 0; i < nsub; ++i) {
        const auto sid = state.groups[i].shard;
        auto& owner = server.thread(server.worker_of_shard(sid));
        const Task task{state.commit_client, state.commit_op_id, sid, &state};
        if (!scatter_post_tasks_quiet<IofusedPrivateQueue>(owner, self.id(), &task, 1, self.sig()))
            std::abort();
        owner.flush_task_notify(self.id(), ring, self.sig());
    }
    return true;
}

[[gnu::cold, gnu::noinline]] ScatterFinish flush_complete(Server& server, ThreadCtx& self,
                                                          Ring& ring, const Task& task, Op& op) {
    auto& state = *task.scatter;
    if (state.pending.fetch_sub(1, std::memory_order_acq_rel) != 1) return ScatterFinish::Waiting;
    if (state.phase == 1) {
        WorkError error;
        if (first_error(state, error)) {
            state.aborted.store(true, std::memory_order_release);
            state.final_reply = FinalReply::Work;
            state.final_error = error;
        } else
            state.final_reply = FinalReply::Ok;
        return ScatterFinish::CommitQueued;
    }
    // A wound can follow another shard's install while placement is still in
    // progress. Its zero-key records need this explicit cleanup wave too;
    // ordinary prefix promotion deliberately never consumes a range record.
    if (state.epoch.load(std::memory_order_acquire) == kAtomicCancelledEpoch) {
        state.phase = 1;
        return txn_group_retry(server, self, ring, task);
    }
    // The decision and every owner collapse are complete. Hold apply admission
    // until the replacement is durable, including for ASYNC. A wound or aborted
    // placement must never replace a file. A disk error cannot undo the live cut.
    if (state.final_reply == FinalReply::Ok && !state.aborted.load(std::memory_order_acquire) &&
        op.spec->verb() == CommandVerb::FlushAll && server.save_schedule_armed() &&
        !server.snapshot().publish_empty(server)) {
        state.final_reply = FinalReply::Prepared;
        reply_err(op.sink(), "ERR FLUSHALL applied but could not persist the empty snapshot");
    }
    blocking_wake_published(server, self, ring, state);
    server.atomic_apply_close(self.id(), state.apply_open);
    // BUGS15: the FLUSH is complete on every shard: its admission-barrier count drops (this owner's
    // thread rings the IOs parked behind it). Held through phase two too: its collapse waits for
    // every reader registered below its ticket (atomic_flush_ready), and such a reader can itself
    // wait for the undecided blind groups of its keys; with new groups admitted it waited ~60 ms.
    if (auto* attempt = state.group_attempt();
        attempt && attempt->flush_barrier.load(std::memory_order_relaxed) &&
        attempt->flush_barrier.exchange(false, std::memory_order_acq_rel))
        server.census_barrier_lower();
    return ScatterFinish::Final;
}

}  // namespace

// SAVE/BGSAVE can occupy the IO that admitted this unit. Its drain must
// advance the already-admitted collapse continuation and completed read cuts;
// waiting for the ordinary IO pass here would wait on itself. No parsing,
// reply retirement, new admission or reader retry occurs in this cold pump.
uint32_t xshard_flush_snapshot_progress(Server& server, ThreadCtx& writer) {
    auto* loop = static_cast<IoLoop*>(writer.io_role_context_);
    if (!loop) return 0;  // serverless snapshot fixtures have no IO loop
    uint32_t work = loop->scatter_pool_.refresh_snapshot_floor(server, writer.id());
    multi_release_idle_reads(*loop);
    // The writer can enter the pump between a collapse's first room
    // refusal and its next ordinary IO visit. Advance that private debt too.
    for (auto** link = &loop->multi_wait_; *link;) {
        auto* pending = *link;
        auto* next = pending->next;
        if (pending->kind == MultiRetryNode::Kind::Group) {
            auto& state = *static_cast<ScatterState*>(pending->unit);
            if (state.kind == Kind::Flush && state.phase == 2 &&
                flush_redispatch<false>(server, writer, loop->ring_, state)) {
                *link = next;
                ++work;
                continue;
            }
        }
        link = &pending->next;
    }
    auto* node =
        server.multi_retry_lane(writer.id()).head.exchange(nullptr, std::memory_order_acq_rel);
    while (node) {
        auto* next = node->next;
        bool posted = false;
        if (node->kind == MultiRetryNode::Kind::Group) {
            auto& state = *static_cast<ScatterState*>(node->unit);
            if (state.kind == Kind::Flush && state.phase == 2) {
                posted = flush_redispatch<false>(server, writer, loop->ring_, state);
                work += posted;
            }
        }
        if (!posted) {
            multi_release_cut(*loop, *node);
            multi_enqueue_node(server, writer.id(), *node);
        }
        node = next;
    }
    // The last collapse may leave through this pump without another
    // multi_owner_pass_entry_impl to retire its priority. Preserve a
    // competing retry's floor until its next ordinary pass.
    if (!loop->multi_wait_ && loop->pending_multi_cleanups_.empty() &&
        !server.multi_retry_lane(writer.id()).head.load(std::memory_order_acquire)) {
        writer.task_line().retry = {};
        writer.task_line().retry_blocked = false;
    }
    return work;
}
}  // namespace tomo
