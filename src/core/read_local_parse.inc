// Owns read-local admission and RYOW classification inside IoLoop::parse_and_dispatch
// in io_loop.h and the R7 parser in reorder.cc. It shares each enclosing parser's locals;
// there is no include guard because both template bodies instantiate these statements.
// Only the connection's IO owner enters, after arity checks and database-map stamping.
// Build reservations before stateful hooks; publication belongs to the enclosing parser.
// Retry exits leave the current frame unconsumed. Full local lanes defer reads; explicit
// key conflicts and conservative routes use the owner/demotion protocol.
if constexpr (Fused) {
    if (read_local_enabled) {
        // Only an owner route can need reservations or rollback. A read
        // staying on the lane, or a frame held at its fence, needs neither.
        const auto start_plan = [&] {
            read_local_demotion.emplace();
            ++read_local_plan_constructions_;
        };
        // Phase 1: classify the command and its older owner-route conflicts.
        constexpr uint32_t kWriteHazards = CmdFlags::Write | CmdFlags::SnapshotWrite |
                                           CmdFlags::Transaction | CmdFlags::ScriptRoute;
        constexpr uint32_t kReplaySensitiveClimon =
            Server::kClimonMonitor | Server::kClimonTracking | Server::kClimonReply;
        const bool write_hazard = (spec->flags & kWriteHazards) != 0;
        read_local_write_hazard = write_hazard;
        const bool point_route = command_point_route(*op);
        if (point_route) {
            op->hash = FlatStore::hash_key(op->arg(static_cast<uint32_t>(spec->first_key)));
            op->shard = srv_->router().shard_of(op->hash);
            read_local_point_prehashed = true;
        }
        auto classify_owner_conflict = [&](auto&& overlaps) {
            bool broad = false;
            const bool conflict =
                rob.read_local_owner_conflicts_before(rob.dispatch_id(), [&](const Op& owner) {
                    if (!overlaps(owner)) return false;
                    broad |= !read_local_owner_command_is_precise(owner);
                    return true;
                });
            return !conflict ? ReadLocalFallbackReason::None
                   : broad   ? ReadLocalFallbackReason::ContextRoute
                             : ReadLocalFallbackReason::ContextOwnerKey;
        };
        auto owner_conflict_for_hash = [&](uint64_t hash) {
            return classify_owner_conflict([&](const Op& owner) {
                return read_local_owner_command_touches_hash(owner, hash);
            });
        };
        // Only earlier commands touching this key set constrain local execution.
        // Broad routes conservatively overlap every key; disjoint reads may pass.
        auto owner_conflict_for_command = [&]() {
            bool nonoverlap = false;
            bool broad = false;
            const bool conflict =
                rob.read_local_owner_conflicts_before(rob.dispatch_id(), [&](const Op& owner) {
                    const bool overlaps = read_local_commands_overlap(*op, owner);
                    if (overlaps)
                        broad |= !read_local_owner_command_is_precise(owner);
                    else
                        nonoverlap = true;
#ifdef TOMO_RLKEY_NC_PARSE
                    return false;
#else
                    return overlaps;
#endif
                });
            if (nonoverlap && !conflict) srv_->rl_drain_counters(self_->id()).note_key_admit();
            return !conflict ? ReadLocalFallbackReason::None
                   : broad   ? ReadLocalFallbackReason::ContextRoute
                             : ReadLocalFallbackReason::ContextOwnerKey;
        };

        // Phase 2: stage write hazards and reserve any conflicting read demotion.
        if (write_hazard) {
            staged_write.target = &rob;
            const bool recording = rob.mark_current_write();
            const bool ordinary_point_write =
                point_route && (spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) != 0 &&
                !(spec->flags & CmdFlags::ConnLocal);
            if (ordinary_point_write) {
                if (climon_armed_cached_ & kReplaySensitiveClimon) {
                    read_local_owner_conflict_reason = owner_conflict_for_hash(op->hash);
                    read_local_owner_conflict =
                        read_local_owner_conflict_reason != ReadLocalFallbackReason::None;
                }
                const bool reserve_owner_fenced_current =
                    read_local_owner_conflict &&
                    (climon_armed_cached_ & kReplaySensitiveClimon) != 0;
                // Eviction and expiry are outside connection order. Demote
                // only overlapping reads, even if the policy changes at the owner.
                rob.refine_current_write_hash(op->hash);
                if ((reserve_owner_fenced_current && op->shard >= 0) ||
                    (rob.has_pending_read_local() && rob.read_local_pending_may_touch(op->hash))) {
                    start_plan();
                    if (!read_local_demotion->prepare(*this, c, op->hash, true, op->shard,
                                                      ReadLocalFallbackReason::InflightWrite,
                                                      reserve_owner_fenced_current))
                        break;
                    read_local_commit_at_ordinary = true;
                }
            } else {
                start_plan();
                // Use the same ordered, namespace-stamped key spans as scatter.
                // No slot boundary depends on key count. Unknowns stay all-keys.
                const auto keys = recording ? command_keys(*op) : XshardKeyPlan{};
                bool keyset = false, filter_miss = false;
                uint64_t hash = 0;
                if (keys.key_count == 1) {
                    hash = FlatStore::hash_key(command_key(*op, keys, 0));
                    rob.refine_current_write_hash(hash);
                } else if (keys.key_count) {
                    keyset = rob.refine_current_write_keyset(
                        keys.key_count,
                        [&](uint32_t i) { return FlatStore::hash_key(command_key(*op, keys, i)); },
                        filter_miss);
                }
                if (!read_local_demotion->prepare(*this, c, hash, keys.key_count == 1, -1,
                                                  ReadLocalFallbackReason::InflightWrite, false,
                                                  nullptr, nullptr, 0, keyset, filter_miss))
                    break;
                read_local_commit_before_lowering = true;
            }
        } else if ((spec->flags & CmdFlags::ReadLocalEligible) != 0 ||
                   ((spec->flags & CmdFlags::ReadLocalHash) && point_route &&
                    srv_->shard(op->shard).store().hash_view_present(op->hash))) {
            // Phase 3: evaluate local-read safety and capacity before admitting this read.
            const bool mget = command_is_read_local_mget(*spec);
            read_local_mget_candidate = mget;
            if (mget) {
                if constexpr (Strict || kStrictBuild)
                    if (rob.has_pending_read_local()) break;
                op->hash = FlatStore::hash_key(op->arg(1));
                op->shard = srv_->router().shard_of(op->hash);
                read_local_point_prehashed = true;
                read_local_lane_demand = op->argc() - 1;
            } else if (!point_route)
                std::abort();
            read_local_owner_conflict_reason = owner_conflict_for_command();
            read_local_owner_conflict =
                read_local_owner_conflict_reason != ReadLocalFallbackReason::None;
            bool write_conflict = false;
            bool mget_atomic_pending = false;
            if (mget) {
                // Sample the pending-key filter here: an open group can outlive the parse-to-execute
                // gap. Leave the transient table-mutation check to the executor's probe/validation,
                // which observes the store when the read is actually attempted.
                // Parse-time mutation sampling inflated mget_fallback_seq_churn (INFO
                // read_local_mget_fallback_seq_churn); it can be stale by execution time.
                for (uint32_t arg = 1; arg < op->argc(); arg++) {
                    const uint64_t hash = arg == 1 ? op->hash : FlatStore::hash_key(op->arg(arg));
                    const int32_t shard = arg == 1 ? op->shard : srv_->router().shard_of(hash);
                    read_local_pending_keys.add(hash);
                    write_conflict |= rob.read_local_write_conflicts(hash);
                    mget_atomic_pending |= srv_->shard(shard).store().foreign_read_key_unsafe(hash);
                }
            } else {
                write_conflict = rob.read_local_write_conflicts(op->hash);
            }
            if (extend_read_local_batch) {
                read_local_eligible = !write_conflict && !read_local_owner_conflict;
                if (!read_local_eligible) {
                    read_local_fallback_reason = write_conflict
                                                     ? read_local_write_fallback_reason(rob)
                                                     : read_local_owner_conflict_reason;
                    read_local_batch = false;
                }
            } else {
                read_local_eligible = true;
                if (multi_session_watch_size(conn) != 0) {
                    read_local_fallback_reason = ReadLocalFallbackReason::Watch;
                    read_local_eligible = false;
                } else if (c->blocked() || c->subscriber_mode()) {
                    read_local_fallback_reason = ReadLocalFallbackReason::ContextConnectionState;
                    read_local_eligible = false;
                } else if (op->has_scatter_state() ||
                           (spec->flags & (CmdFlags::ScriptRoute | CmdFlags::AllShards)) ||
                           (!mget && (spec->flags & CmdFlags::MultiShard))) {
                    read_local_fallback_reason = ReadLocalFallbackReason::ContextRoute;
                    read_local_eligible = false;
                } else if (mget && op->argc() - 1 > srv_->nthreads() * kReadLocalDrainChunkOps) {
                    // One local MGET is one attempt in one reader window: nothing else runs on this
                    // worker and no owner gets its memory back until the last key is copied. What it
                    // saves is a message to each owner. Once there is a whole batch of keys for
                    // every worker, that message is nothing beside the keys, and the owners share
                    // the work.
                    read_local_fallback_reason = ReadLocalFallbackReason::ContextRoute;
                    read_local_eligible = false;
                } else if (write_conflict) {
                    read_local_fallback_reason = read_local_write_fallback_reason(rob);
                    read_local_eligible = false;
                } else if (read_local_owner_conflict) {
                    read_local_fallback_reason = read_local_owner_conflict_reason;
                    read_local_eligible = false;
                } else if (mget && fused_executor_->read_local_keymiss_notify_armed()) {
                    // A notify-aware owner lookup can emit keymiss. Local MGET serves
                    // stable misses as nil, so keep the whole command on the
                    // owner/scatter path while key-miss notifications are configured.
                    read_local_fallback_reason = ReadLocalFallbackReason::ContextKeymissNotify;
                    read_local_eligible = false;
                } else {
                    bool atomic_pending = mget_atomic_pending;
                    bool seq_churn = false;
                    if (!mget) {
                        const uint64_t state =
                            srv_->shard(op->shard).store().read_local_state_acquire();
                        atomic_pending =
                            srv_->shard(op->shard).store().foreign_read_key_unsafe(state, op->hash);
                        seq_churn = !FlatStore::read_local_state_eligible(state);
                    }
                    if (atomic_pending) {
                        read_local_fallback_reason = ReadLocalFallbackReason::AtomicPending;
                        read_local_eligible = false;
                    } else if (seq_churn) {
                        read_local_fallback_reason = ReadLocalFallbackReason::SeqChurn;
                        read_local_eligible = false;
                    } else if (!fused_executor_->local_read_lane_has_room(read_local_lane_demand)) {
                        // Retry the same generation after the lane makes room.
                        self_->read_local_stats().defer_lane_full++;
                        capacity_wait_join(c, true);
                        break;
                    }
                }
            }
            read_local_eligible_decided = true;
            if (!read_local_eligible) {
                if (read_local_fallback_reason == ReadLocalFallbackReason::None) std::abort();
                // An owner read needs its cut after the queued MGETs. An
                // owner MGET likewise waits for any older local point.
                if (behind_local_mget() || (mget && rob.has_pending_read_local())) break;
                start_plan();
                // Keep the owner-routed read visible only to younger overlapping keys.
                // Disjoint reads may execute locally; ROB retirement orders replies.
                rob.extend_current_read_local_owner();
                if (mget) {
                    read_local_commit_before_lowering = true;
                } else {
                    const bool reserve_owner_fenced_current =
                        read_local_owner_conflict &&
                        (climon_armed_cached_ & kReplaySensitiveClimon) != 0;
                    // Move older overlapping lane reads before this owner-routed read.
                    if (!read_local_demotion->prepare(*this, c, op->hash, true, op->shard,
                                                      ReadLocalFallbackReason::ContextOwnerKey,
                                                      reserve_owner_fenced_current))
                        break;
                    read_local_commit_at_ordinary = true;
                }
            }
        } else if (!(spec->flags & CmdFlags::ConnLocal)) {
            if (behind_local_mget()) break;  // a hash read without a local view
            start_plan();
            read_local_owner_conflict_reason =
                point_route ? owner_conflict_for_hash(op->hash)
                            : classify_owner_conflict([](const Op&) { return true; });
            read_local_owner_conflict =
                read_local_owner_conflict_reason != ReadLocalFallbackReason::None;
            // Phase 4: preserve owner-route ordering for other read commands.
            // Every owner read is an ordering predecessor, even without an older
            // conflict or a pending local read to demote. Otherwise a younger GET
            // can run first and return an older value. The owner-slot overlap check
            // remains precise for point routes and conservative for broad routes.
            rob.extend_current_read_local_owner();
            const bool reserve_owner_fenced_current =
                read_local_owner_conflict && point_route &&
                (climon_armed_cached_ & kReplaySensitiveClimon) != 0;
            // Point reads move only overlapping predecessors; broad routes move all.
            if (!read_local_demotion->prepare(*this, c, point_route ? op->hash : 0, point_route,
                                              point_route ? op->shard : -1,
                                              point_route ? ReadLocalFallbackReason::ContextOwnerKey
                                                          : ReadLocalFallbackReason::ContextRoute,
                                              reserve_owner_fenced_current))
                break;
            if (point_route)
                read_local_commit_at_ordinary = true;
            else
                read_local_commit_before_lowering = true;
        }
    }
}
