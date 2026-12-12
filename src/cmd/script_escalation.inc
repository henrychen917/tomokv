// AT4.12. Cold script admission and escalation, included after txn_group.inc.
#include <list>
namespace tomo {
struct ScriptWindow {
    // A waiter's EVAL/FCALL frame stays unconsumed, so nothing is published on its ROB while it
    // waits: `frame` (the ROB dispatch id at enqueue) identifies the frame the entry stands for.
    // If that frame is later consumed without admission (EVALSHA answered NOSCRIPT after a SCRIPT
    // FLUSH, an ACL or OOM refusal at re-parse, an arena allocation failure after the grant), the
    // dispatch id has moved and the entry is stale. A stale head would otherwise block every
    // later waiter on this IO until its connection happened to send another script or close.
    struct Member {
        Client* client;
        uint64_t frame;
    };
    std::list<Member> fifo;
    std::unordered_map<Client*, std::list<Member>::iterator> members;
    // The head granted a slot by script_window_wait; popped where the slot is counted.
    Client* granted = nullptr;
};
namespace {
void script_window_refresh(Server& server, uint32_t io) {
    auto& lane = server.multi_retry_lane(io);
    const auto released = lane.script_releases.exchange(0, std::memory_order_acquire);
    if (released > (lane.script_admission & 127u)) std::abort();
    lane.script_admission -= released;
}

bool script_window_stale(const ScriptWindow::Member& member) {
    return member.client->rob().dispatch_id() != member.frame;
}

void script_window_erase(MultiRetryLane& lane, ScriptWindow& window,
                         std::list<ScriptWindow::Member>::iterator member) {
    if (window.granted == member->client) window.granted = nullptr;
    window.members.erase(member->client);
    window.fifo.erase(member);
    if (window.fifo.empty()) lane.script_admission &= 127u;
}

Client* script_window_head(Server& server, MultiRetryLane& lane, ScriptWindow& window) {
    // Only a per-client drain can make an enqueued head undispatchable. Closing members stay
    // until close_client forgets them; stale members are dropped here (see ScriptWindow).
    uint64_t paused = 0;
    if (server.lb_stage() == LbStage::ClientDrain) {
        auto record = server.lb_client_read();
        if (record) paused = server.lb_client_move().id;
    }
    for (auto member = window.fifo.begin(); member != window.fifo.end();) {
        Client* client = member->client;
        if (client->closing() || client->dead() || client->id() == paused) {
            ++member;
            continue;
        }
        if (!script_window_stale(*member)) return client;
        auto next = std::next(member);
        script_window_erase(lane, window, member);
        member = next;
    }
    return nullptr;
}

// Plain read cuts reuse the script FIFO's (connection, ROB dispatch id) membership.
// Admission leaves the member in place until publish advances its dispatch id. Thus a credit
// or allocation refusal after the grant cannot lose its place; the next head lookup removes
// the completed frame. No additional successful-admission branch enters scatter preparation.
void cut_window_erase(MultiRetryLane& lane, ScriptWindow& window,
                      std::list<ScriptWindow::Member>::iterator member) {
    window.members.erase(member->client);
    window.fifo.erase(member);
    lane.cut_waiting = !window.fifo.empty();
}

Client* cut_window_head(Server& server, MultiRetryLane& lane, ScriptWindow& window) {
    uint64_t paused = 0;
    if (server.lb_stage() == LbStage::ClientDrain) {
        auto record = server.lb_client_read();
        if (record) paused = server.lb_client_move().id;
    }
    for (auto member = window.fifo.begin(); member != window.fifo.end();) {
        Client* client = member->client;
        if (client->closing() || client->dead() || script_window_stale(*member)) {
            auto next = std::next(member);
            cut_window_erase(lane, window, member);
            member = next;
            continue;
        }
        if (client->id() != paused) return client;
        ++member;
    }
    return nullptr;
}

bool cut_window_wait(Server& server, ScatterArenaPool& pool, uint32_t io, Client* client) {
    auto& lane = server.multi_retry_lane(io);
    // Internal/forced children never join a connection FIFO, and still wait behind its live
    // members. They must make the head lookup too: a completed frame's member leaves only
    // there, and a woken BLMOVE/BRPOPLPUSH continuation (blocking_resume_move, no connection
    // passed) that only read cut_waiting waited forever behind a stale member when no other
    // connection on this IO ever looked again (chaos11 B1).
    if (!client) {
        if (lane.cut_waiting && lane.cut_window) cut_window_head(server, lane, *lane.cut_window);
        return pool.can_register_snapshot() && !lane.cut_waiting;
    }
    try {
        if (!lane.cut_window) lane.cut_window = std::make_shared<ScriptWindow>();
        auto& window = *lane.cut_window;
        cut_window_head(server, lane, window);
        if (!lane.cut_waiting && pool.can_register_snapshot()) return true;
        const auto found = window.members.find(client);
        if (found != window.members.end() && script_window_stale(*found->second))
            cut_window_erase(lane, window, found->second);
        if (!window.members.contains(client)) {
            window.fifo.push_back({client, client->rob().dispatch_id()});
            try {
                window.members.emplace(client, std::prev(window.fifo.end()));
            } catch (...) {
                window.fifo.pop_back();
                throw;
            }
            lane.cut_waiting = true;
        }
        if (!pool.can_register_snapshot()) {
            server.note_atomic_cut_window_refusal();
            return false;
        }
        return cut_window_head(server, lane, window) == client;
    } catch (const std::bad_alloc&) {
        // Frame remains unconsumed; no cut, ROB entry or atomic credit has been taken.
        return false;
    }
}

// The FIFO above queues unconsumed FRAMES: a member is (connection, ROB dispatch id), and admission
// leaves it in place until that id is published. Only the request for the frame at the dispatch id
// may join it. The one caller that brings a connection's ALREADY-published work here is the fused
// read-local lane lowering a local MGET to its owners (ReadLocalDemotionPlan, and the reordered
// parser's demotion); escalated-script re-dispatches and EXEC children carry force_atomic and never
// reach this window. The lowered MGET has no frame at the dispatch id: joining registered the
// connection's NEXT frame, which this admission never publishes, so the member outlived the request
// at the FIFO head and every later cut on this IO waited for that connection to send another
// command -- the lane head behind it, the connections fenced behind lane MGETs, and through the
// lane parse gate every parse on the thread (hang12). The lowering needs only window room, as an
// already-dispatched EXEC retry does (multi_dispatch_attempt), and may take it ahead of a queued
// frame. A full ROB cannot be parsing a frame, and below 64 in flight an older op never shares the
// dispatch id's slot; a caller passing a connection must pass one of that connection's ROB ops.
bool cut_window_admits(Server& server, ScatterArenaPool& pool, uint32_t io, Client* client,
                       const Op& op) {
    if (client) {
        auto& rob = client->rob();
        if (rob.full() || &op != rob.materialized_at(rob.dispatch_id())) {
            if (pool.can_register_snapshot()) return true;
            server.note_atomic_cut_window_refusal();
            return false;
        }
    }
    return cut_window_wait(server, pool, io, client);
}

void cut_window_forget(MultiRetryLane& lane, Client& client) {
    if (!lane.cut_window) return;
    auto& window = *lane.cut_window;
    const auto found = window.members.find(&client);
    if (found != window.members.end()) cut_window_erase(lane, window, found->second);
}

bool script_window_wait(Server& server, uint32_t io, Client& client) {
    auto& lane = server.multi_retry_lane(io);
    script_window_refresh(server, io);
    if (lane.script_admission < 4) return true;
    try {
        if (!lane.script_window) lane.script_window = std::make_shared<ScriptWindow>();
        auto& window = *lane.script_window;
        const auto found = window.members.find(&client);
        // A member arriving with a different frame lost its earlier one without admission:
        // it queues again at the tail, like any newcomer.
        if (found != window.members.end() && script_window_stale(*found->second))
            script_window_erase(lane, window, found->second);
        if (!window.members.contains(&client)) {
            window.fifo.push_back({&client, client.rob().dispatch_id()});
            try {
                window.members.emplace(&client, std::prev(window.fifo.end()));
            } catch (...) {
                window.fifo.pop_back();
                throw;
            }
            lane.script_admission |= 128u;
            server.note_script_window_wait();
        }
        if ((lane.script_admission & 127u) >= 4 ||
            script_window_head(server, lane, window) != &client)
            return false;
        window.granted = &client;
        return true;
    } catch (const std::bad_alloc&) {
        // No slot, ROB entry or credit was taken. Retry the unconsumed frame.
        return false;
    }
}

bool script_window_admissible(Server& server, uint32_t io, Client* client, bool force_atomic) {
    // Escalated attempts take no slot (C8); a carrier without a client (internal) is not queued.
    if (force_atomic || !client) return true;
    // Not dispatchable while an older op of this connection is in flight: no slot, no FIFO entry.
    if (client->rob().in_flight() != 0) return false;
    if (server.multi_retry_lane(io).script_admission >= 4)
        return script_window_wait(server, io, *client);
    return true;
}

bool script_window_admit(ScatterState& state) {
    auto& lane = state.server->multi_retry_lane(state.owner_io);
    if ((lane.script_admission & 127u) >= 4) std::abort();
    // A granted FIFO head is popped where its slot is counted, so a credit refusal between the
    // grant and here keeps its place (design §3.2 step 3).
    if (lane.script_window && lane.script_window->granted &&
        lane.script_window->granted->id() == state.origin_conn_id)
        script_window_forget(*state.server, state.owner_io, *lane.script_window->granted);
    ++lane.script_admission;
    state.script_slot_live = true;
    return true;
}

void script_window_release(ScatterState& state) {
    if (!state.script_slot_live) return;
    state.script_slot_live = false;
    auto& lane = state.server->multi_retry_lane(state.owner_io);
    if (lane.script_releases.fetch_add(1, std::memory_order_release) >= 4) std::abort();
}

void script_window_retire(ScatterState& state) {
    script_window_release(state);
    script_window_refresh(*state.server, state.owner_io);
}

bool script_group_prepare(ScatterState& state, Server& server, uint32_t io, Op& op) {
    try {
        auto attempt = std::make_unique<TxnGroupAttempt>();
        attempt->retry.unit = &state;
        attempt->retry.owner_io = io;
        attempt->participants = state.nsub;
        attempt->slots.init(state.nsub, state.groups);
        { // Script claims borrow from the attempt-owned key arena.
            size_t bytes = 0;
            for (uint32_t i = 0; i < state.key_count; ++i) bytes += op.arg(state.keys[i].arg).n;
            attempt->claim_bytes = std::make_unique<char[]>(bytes ? bytes : 1);
            attempt->claim_keys.reserve(state.key_count);
            size_t offset = 0;
            for (uint32_t i = 0; i < state.key_count; ++i) {
                const auto key = op.arg(state.keys[i].arg);
                char* dest = attempt->claim_bytes.get() + offset;
                std::memcpy(dest, key.p, key.n);
                attempt->claim_keys.emplace_back(dest, key.n, key.ns);
                offset += key.n;
            }
            server.script_claim_first_lane(io).wave_arenas.fetch_add(1, std::memory_order_relaxed);
        }
        state.group_attempt_storage = attempt.release();
        state.watch_refs.fetch_or(ScatterState::kGroupAttemptRef, std::memory_order_relaxed);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

void script_cancel(ScatterState& state) {
    uint64_t zero = 0;
    state.epoch.compare_exchange_strong(zero, kAtomicCancelledEpoch, std::memory_order_acq_rel);
    state.aborted.store(true, std::memory_order_release);
}

ScatterFinish script_escalate_handoff(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                                      Op& op) {
    auto& state = *task.scatter;
    if (state.pending.load(std::memory_order_acquire) || state.script_ticket_live ||
        state.script_certifier || state.script_pins_live)
        std::abort();
    for (uint32_t i = 0; i < state.key_count; ++i)
        if (state.script_pinned[i]) std::abort();
    script_cancel(state);
    aof_abort_scatter_group(state);
    notify_discard_speculative(state.notify);
    server.atomic_apply_close(self.id(), state.apply_open);
    script_snapshot_done(server, state);
    if (!state.group_attempt()) {
        // Records are already decided before their state becomes a kind-2 unit.
        // An age of zero is reserved for drawing it at the first IO dispatch.
        if (!script_group_prepare(state, server, state.owner_io, op)) {
            script_engine_error_reply(op, state, WorkError::Oom);
            return ScatterFinish::Final;
        }
        server.note_script_escalation();
    }
    state.commit_client = task.client;
    state.commit_op_id = task.op_id;
    state.commit_shard = task.shard;
    // The retry consumer may retire the state as soon as it is published.
    const uint32_t owner_io = state.owner_io;
    multi_enqueue_node(server, owner_io, state.group_attempt()->retry);
    server.thread(owner_io).wake_if_parked(ring, self.sig());
    return ScatterFinish::Waiting;
}

ScatterTaskResult script_group_read(ScatterState& state, Shard& shard, Op& op) {
    auto& attempt = *state.group_attempt();
    state.server->note_script_onewave(state.server->worker_of_shard(shard.id()),
                                      Server::ScriptOnewaveCounter::Place);
    auto wounded = [&] {
        if (attempt.phase.load(std::memory_order_acquire) != TxnPhase::Wounded) return false;
        // Complete a cancellation observed before the wounder's epoch store.
        // This script-only guard does not modify the separate woundfix lane.
#ifdef TOMO_ONEWAVE_TEST
        if (TOMO_ONEWAVE_TEST(5)) return true;
#endif
        script_cancel(state);
        return true;
    };
    if (wounded()) return ScatterTaskResult::Complete;
    const auto prepared = txn_group_read_prepare(state, shard, op);
#if TOMO_STRICT_BUILD
    auto& collect = state.strict_script_reads[shard.id()];
    if ((attempt.arrived[shard.id()] & 2u) && !collect.expiry_hold) {
        shard.store().strict_expiry_pin();
        collect.expiry_hold = true;
    }
#endif
    if (wounded() || prepared == TxnGroupRead::Done) return ScatterTaskResult::Complete;
    if (prepared == TxnGroupRead::Wait) {
        auto& noted = attempt.arrived[shard.id()];
        if (noted & 16u)
            state.server->note_script_onewave(state.server->worker_of_shard(shard.id()),
                                              Server::ScriptOnewaveCounter::WaitPolls);
        noted |= 16u;
        if (state.server->debug_script_escalate_force())
            for (const auto& claim : attempt.claims[shard.id()])
                if (claim.waiter.queue)
                    state.server->note_script_waiters(claim.waiter.queue->waiters);
        return ScatterTaskResult::Defer;
    }
    auto& group = *group_for(state, shard.id());
#if TOMO_STRICT_BUILD
    if (!collect.collected) {
        collect.collected = true;
        if (state.strict_script_ready.fetch_add(1, std::memory_order_acq_rel) + 1 == attempt.participants) {
            const auto instant = strict_claim_instant(*state.server, [&] {
                auto now = order::read_wall_ms();
                for (uint32_t sid = 0; sid < state.server->nshards(); ++sid)
                    if (group_for(state, sid))
                        now = std::max(now, state.server->shard(sid).store().strict_expired_through());
                return now;
            });
            state.strict_script_claim_cut = instant.first;
            state.strict_script_claim_now = instant.second;
            state.strict_script_cut_ready.store(true, std::memory_order_release);
        }
    }
    if (!state.strict_script_cut_ready.load(std::memory_order_acquire)) return ScatterTaskResult::Defer;
    PinnedNowMs strict_time(shard, state.strict_script_claim_now);
    shard.store().atomic_set_read_context(state.strict_script_claim_cut, state.origin_conn_id);
#else
    shard.store().atomic_set_read_context(UINT64_MAX, state.origin_conn_id);
#endif
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < group.count; ++i) {
        const uint32_t pos = state.key_order[group.begin + i];
        const auto& key = state.keys[pos];
        if (!serialize_object(shard.store().find(key.hash, op.arg(key.arg)), state.images[pos])) {
            group.error = WorkError::Oom;
            state.aborted.store(true, std::memory_order_release);
            break;
        }
        bytes += sizeof(ObjectImage) + op.arg(key.arg).n + state.images[pos].payload.size();
    }
    shard.store().atomic_clear_read_epoch();
    state.server->note_script_stage_owner(bytes);
    if (state.script_staged_bytes.fetch_add(bytes, std::memory_order_relaxed) + bytes >
        state.server->script_crossshard_max_bytes()) {
        state.script_stage_limit = true;
        group.error = WorkError::Oom;
        state.aborted.store(true, std::memory_order_release);
    }
    // Preserve the original ordering: capture this shard's declared values before
    // admission can evict budget victims; only its owner may perform that check.
    if (state.script_front_run && shard.id() == state.script_coordinator_shard &&
        !state.aborted.load(std::memory_order_acquire)) {
        attempt.script_type_limits = shard.type_limits();
        attempt.script_stream_limits = shard.stream_limits();
        attempt.script_notify_mask = shard.notify_mask();
        attempt.script_memory_admitted = FunctionMemoryScope::admit(shard, op.arg(state.keys[0].arg));
    }
    return ScatterTaskResult::Complete;
}

ScatterFinish script_group_final(Server& server, ThreadCtx& self, Ring& ring, const Task& task,
                                 Op& op, WorkError error) {
    auto& state = *task.scatter;
    if (state.script_ticket_live || state.script_certifier || state.script_pins_live ||
        state.script_slot_live ||
#if TOMO_STRICT_BUILD
        (state.snapshot_registered && state.script_claim_first))
#else
        state.snapshot_registered)
#endif
        std::abort();
    if (error != WorkError::None) {
        script_cancel(state);
        aof_abort_scatter_group(state);
        notify_discard_speculative(state.notify);
        server.note_script_abort_oom();
        script_engine_error_reply(op, state, error);
    } else {
        if (state.group_attempt()->phase.load(std::memory_order_acquire) != TxnPhase::Executing)
            std::abort();
        // H3: no bracket spans placement, Lua, APPLY, or an owner-queue wait.
#if TOMO_STRICT_BUILD
        order::assert_gate(op, order::kThreads, "script final draw");
        // strict13aof: the GCMT's commit-order slot before the script's ticket is published.
        if (state.aof_group) {
            AofOwnerContext aof_context{self.id(), &ring, &self.sig()};
            (void)aof_prepare_commit(server.aof(), state.aof_group, aof_context);
        }
#endif
        const uint64_t ticket = server.atomic_commit_reserve();
        uint64_t zero = 0;
        const bool won =
            state.epoch.compare_exchange_strong(zero, ticket, std::memory_order_acq_rel);
#if TOMO_STRICT_BUILD
        // Escalated read-only waves use the decision ticket to release their
        // claims. They publish no write, so rule R must not hold their reply
        // behind an unrelated gap in M.
        if (state.script_has_writes) op.ord_record_x(ticket);
        server.atomic_commit_publish(ticket);
#else
        server.atomic_commit_publish();
#endif
        if (!won) std::abort();  // executing kind-2 scripts are immune
        aof_commit_scatter_group(state, self, ring, ticket);
        server.note_script_activation();
        server.note_script_group_commit();
        server.note_script_escalated_commit();
        if (server.blocking_waiters()) blocking_atomic_published(server, self, ring, state);
    }
#if TOMO_STRICT_BUILD
    // RO fallback keeps its immutable GC floor until every owner image has
    // been consumed; the finite claimed cut may otherwise lose predecessors
    // if M advances while another participant has yet to collect.
    script_snapshot_done(server, state);
#endif
    return ScatterFinish::Final;
}

// The existing retry inbox exclusively transfers this activation to its IO owner.
// Queue-full APPLY publication is retried here without executing Lua again.
template <bool IofusedPrivateQueue, bool Drain>
void script_front_resume(Server& server, ThreadCtx& self, Ring& ring, ScatterState& state, Op& op) {
    const Task task = state.group_attempt()->script_front_task;
    const auto config = server.live_config_snapshot(self.id());
    const SlowlogArm arm{config.slowlog_log_slower_than, config.latency_monitor_threshold,
                         config.latency_tracking};
    const uint64_t started = arm.armed() ? now_ns() : 0;
    SlowlogTiming timing(started ? &op : nullptr, task.client->id(), self.id(), started,
                         state.now_cut_ms, arm);
    if (!state.script_resume_post) {
        if (task.client->closing() || task.client->dead() || script_front_cancelled(state)) {
            state.final_error = WorkError::Oom;
            state.aborted.store(true, std::memory_order_release);
        } else {
            // Split scripts RUN on their connection IO, including snapshot drains.
            // They must publish the same slow-owner word as executor RUN tasks.
            wblat::SlowScope wb_slow(server.wb_group_thread(self.id()), true, [&] {
                for (unsigned i = 0; i < server.nthreads(); ++i)
                    if (i != self.id()) server.thread(i).wake_if_parked(ring, self.sig());
                ring.submit_and_reap();
            });
            script_run_front_body<Drain>(server, self, state, op);
        }
        state.pending.store(1, std::memory_order_release);
    }
    const auto result = xshard_complete_script_final<IofusedPrivateQueue>(
        server, self, ring, task, op, state);
    // A snapshot drain waits on this IO, so its own pass cannot submit the owners' wakes.
    if constexpr (Drain) ring.submit_and_reap();
    if (result == ScatterFinish::Retry) {
        multi_enqueue_node(server, self.id(), state.group_attempt()->retry);
        return;
    }
    state.group_attempt()->script_front_waiting = false;
    if (result == ScatterFinish::Final) {
        notify_tracking_commit(op);
        if (started) slowlog_complete(op);
        // A Final still in RUN published no APPLY, so this activation logged nothing and its
        // reply owes no AOF receipt. A receipt deferred on this IO's id would never be finished:
        // only executor loops finish deferred completions (appendfsync always).
        if (state.script_phase != ScriptPhase::Run && server.aof().configured() &&
            server.aof().defer_completion(self.id(), op, task.client))
            return;
        op.state.store(OpState::Done, std::memory_order_release);
    } else if (result != ScatterFinish::Waiting) std::abort();
}

template <bool IofusedPrivateQueue>
void script_escalate_redispatch(Server& server, ThreadCtx& self, Ring& ring, ScatterArenaPool& pool,
                                ScatterState& previous) {
    auto& old = *previous.group_attempt();
    Client& client = *previous.commit_client;
    Op& op = client.rob().at(previous.commit_op_id);
    auto again = [&] { multi_enqueue_node(server, self.id(), old.retry); };
    if (previous.apply_open.load(std::memory_order_acquire)) std::abort();
    if (client.closing() || client.dead()) {
        op.clear_reply();
        op.state.store(OpState::Done, std::memory_order_release);
        return;
    }
    if (server.txn_retry_held() || now_ns() < old.retry_after_ns) {
        again();
        return;
    }
    op.clear_reply();
    ScatterDispatch dispatch;
    const auto prepared =
        xshard_prepare(server, op, pool, self.id(), client.id(), dispatch, true, &client);
    if (prepared != ScatterPrepare::Ready) {
        if (prepared == ScatterPrepare::Backpressure) {
            again();
            return;
        }
        op.state.store(OpState::Done, std::memory_order_release);
        return;
    }
    auto* next = dispatch.state;
    if (next->group_attempt() || !next->atomic_group) std::abort();
    // Ordinary prepare's read-cut computation is unchanged (as for TO-B groups): an escalated
    // attempt reads at UINT64_MAX under its claims, so it releases that temporary cut before
    // dispatch and never holds one (C8).
#if TOMO_STRICT_BUILD
    if (previous.script_claim_first) {
#endif
        if (next->snapshot_registered) pool.unregister_snapshot(server, next, self.id());
        next->snapshot = UINT64_MAX;
#if TOMO_STRICT_BUILD
    } else if (!next->snapshot_registered) {
        // prepare normally registered the script cut. Fail closed if a future
        // route changes that precondition; no owner task is visible yet.
        xshard_abandon_unpublished(next, pool, self.id());
        again();
        return;
    }
#endif
    uint32_t needed[kMaxThreads] = {};
    for (uint32_t i = 0; i < next->nsub; ++i)
        ++needed[server.worker_of_shard(next->groups[i].shard)];
    for (uint32_t tid = 0; tid < server.nthreads(); ++tid)
        if (needed[tid] && scatter_task_free_slots<IofusedPrivateQueue>(server.thread(tid),
                                                                        self.id()) < needed[tid]) {
            xshard_abandon_unpublished(next, pool, self.id());
            again();
            return;
        }
    if (!script_group_prepare(*next, server, self.id(), op)) {
        xshard_abandon_unpublished(next, pool, self.id());
        script_engine_error_reply(op, previous, WorkError::Oom);
        op.state.store(OpState::Done, std::memory_order_release);
        return;
    }
    auto& attempt = *next->group_attempt();
    attempt.attempt = old.attempt + 1;
    attempt.age_ns = old.age_ns ? old.age_ns : now_ns();
    attempt.age_io = old.age_ns ? old.age_io : self.id();
    attempt.age_seq = old.age_ns ? old.age_seq : ++server.multi_retry_lane(self.id()).age_seq;
    next->script_claim_first = previous.script_claim_first;
    next->script_front_run = previous.script_front_run;
    next->script_hint_identity = previous.script_hint_identity;
    next->script_hint_live = previous.script_hint_live;
    next->script_cut = UINT64_MAX;
    next->script_phase = ScriptPhase::Place;
    next->admitted = previous.admitted;
    next->admission_generation = previous.admission_generation;
    previous.admitted = false;
    next->commit_client = &client;
    next->commit_op_id = previous.commit_op_id;
    const uint64_t op_id = previous.commit_op_id;
    op.attach_scatter_state(next);
    script_window_release(previous);
    script_window_refresh(server, self.id());
    server.atomic_apply_open(self.id(), next->apply_open);
    xshard_destroy(&previous, pool, self.id());
    // The last post lets the wave complete and its completer rebuild the groups.
    const uint32_t nsub = next->nsub;
    for (uint32_t i = 0; i < nsub; ++i) {
        const int32_t sid = next->groups[i].shard;
        auto& owner = server.thread(server.worker_of_shard(sid));
        if (!scatter_post_task_quiet<IofusedPrivateQueue>(
                owner, self.id(), Task{&client, op_id, sid, next}, self.sig()))
            std::abort();
    }
    for (uint32_t tid = 0; tid < server.nthreads(); ++tid)
        if (needed[tid]) server.thread(tid).flush_task_notify(self.id(), ring, self.sig());
}
}  // namespace

void script_window_forget(Server& server, uint32_t io, Client& client) {
    auto& lane = server.multi_retry_lane(io);
    cut_window_forget(lane, client);
    if (!lane.script_window) return;
    auto& window = *lane.script_window;
    const auto found = window.members.find(&client);
    if (found == window.members.end()) return;
    script_window_erase(lane, window, found->second);
}

void script_window_resume(Server& server, ScatterArenaPool& pool, uint32_t io, Client& client) {
    auto& lane = server.multi_retry_lane(io);
    script_window_refresh(server, io);
    // STRICT7STARVE (lean engine) and BUGS9 (default and switch-off strict engines), INT10A (one rule
    // for every engine): a full window (no snapshot barrier) holds back only a frame that would need
    // a credit it cannot get. A frame of a connection with no admitted group takes the bounded
    // waiver (Server::atomic_admit_over, while the overshoot bound has room), and in the strict
    // engines a frame parked by its own connection's order takes no credit by being re-parsed (its
    // dispatch checks admission again). Waiting here for a free credit let either wait for seconds
    // while other connections' fresh frames took every freed credit. (Lean engine: a frame of a
    // connection at its group bound, strict_lean_group_cap, is re-parsed here and refused at
    // dispatch until one of its own groups retires: measured, holding it here without the re-parse
    // cost 40% of the throughput at c16d32k32x11, docs/mkopt/starve.)
    if (!server.atomic_can_admit(io) &&
#if !(TOMO_STRICT_BUILD && defined(TOMO_STRICT7STARVE_NC_UNFAIR))
        !(server.atomic_window_full_only() &&
          (
#if TOMO_STRICT_BUILD
              client.strict_order_parked() ||
#endif
              (!client.has_atomic_group_io() && server.atomic_over_room()))) &&
#endif
        true) {
        // Only another thread's credit retirement (or barrier clear) can admit this frame.
        // This IO's park publishes itself as a credit waiter (Server::atomic_credit_wait_arm).
        server.thread(io).atomic_admission_state().credit_wait = true;
        return;
    }
    if (lane.script_window) {
        auto& window = *lane.script_window;
        const auto found = window.members.find(&client);
        if (found != window.members.end()) {
            if (!script_window_stale(*found->second)) {
                if ((lane.script_admission & 127u) < 4 &&
                    script_window_head(server, lane, window) == &client)
                    client.set_atomic_backpressure(false);
                return;
            }
            // Flagged again for another frame: the old membership is void.
            script_window_erase(lane, window, found->second);
        }
    }
    if (lane.cut_waiting) {
        auto& window = *lane.cut_window;
        Client* head = cut_window_head(server, lane, window);
        // Only cut waiters owe FIFO admission. Credit-blocked writes keep their
        // existing retry rule; a new read joins the FIFO when prepare sees it.
        if (head && head != &client && window.members.contains(&client)) return;
    }
#if TOMO_STRICT_BUILD
    // STRICT4FIX: a frame parked by its own connection's order (the key-scoped hold or a strict
    // reader's older-op precondition) takes no cut by being re-parsed; if its dispatch needs one,
    // it joins the cut FIFO there, in arrival order. Gating its re-parse on free cut room let the
    // connections visited earlier in this IO's fixed active order take every slot freed since
    // the previous pass, so a connection late in that order could wait without bound.
    if (client.strict_order_parked()) {
        if (strict_order_still_held(client)) return;  // its keyed reader has not retired
        client.set_strict_order_parked(false);
        client.set_atomic_backpressure(false);
        return;
    }
#endif
    if (pool.can_register_snapshot()) client.set_atomic_backpressure(false);
}
}  // namespace tomo
