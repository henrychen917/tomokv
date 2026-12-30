// atomics_glue.inc — epoch-MVCC integration for cross-shard execution.
//
// This file is textually included by xshard.cc. It deliberately remains part of that one
// translation unit and shares its anonymous namespace; there are no new external symbols or
// build-system inputs.

namespace tomo {
namespace {

// A bug counter, not an activity counter: every caller is a writer and must pass the newest
// cut. Healthy calls perform no RMW and allocate nothing; DEBUG reads the process-wide total.
std::atomic<uint64_t> g_plain_stale_cuts{0};
// Owner-private evidence; read on the same executor through the diagnostic API.
thread_local uint64_t t_script_unit_prepares = 0;

// Only an explicit conflict with an already-installed script image reaches this
// arbitration. A writer that wins aborts the undecided activation; a script that
// wins has published its ticket, so the writer's newest-version clone sees it.
// Reads continue to resolve immutable predecessors without any retry or wait.
void cancel_applied_scripts(FlatStore& store, uint64_t hash, Slice key, const ScatterState* self) {
#ifndef TOMO_ATOMHOT_ALWAYS_WALK
    if (!store.atomic_cancel_walk_needed(self != nullptr)) return;
#else
    store.atomic_cancel_walk_needed(self != nullptr);
#endif
    store.atomic_visit_key_groups(hash, key, [&](auto& record) {
        if constexpr (std::is_same_v<std::remove_reference_t<decltype(record)>, AtomicEntry>)
            multi_cancel_record(record, self);
        else
            multi_cancel_intent(record, self);
    });
}
// A plain write that took its slot from a lapsed key which an open unit still sees
// (expiry_held) ends that key for everybody else, and its events begin with that. A command that was
// parsed before anybody wanted events has none, so there it goes the way of the active timer.
// `state`: what the key held before the write, if that was not visible any more.
void note_plain_replaced(Shard& shard, Op* source, uint64_t hash, Slice key, const KvObj* state) {
    FlatStore& store = shard.store();
    if (source) return notify_state_over(shard, source, hash, key, state);
    if (!store.atomic_end_untold(hash, key, state)) return;
    owner_increment(shard.stats().expired);
    notify_flat_store_emit(&store, NOTIFY_EXPIRED, NotifyEventId::Expired, state->key());
}
// A ticket that an owner draws for versions of its own is seen at once, and they get there a little later.
// Nobody looks at this shard in between. But a strict reader of several keys asks their change marks from
// another thread (strict_lean_remote_check), and can have seen a group by then that comes after this ticket.
// So the marks come first.
template <typename Each>
uint64_t draw_own(Server& server, [[maybe_unused]] FlatStore& store, [[maybe_unused]] Each&& each) {
#if TOMO_STRICT_BUILD
    each([&](uint64_t hash, Slice) { store.strict_mark_key(hash); });
#endif
    return server.atomic_commit();
}
// The ticket of a write that builds on the values that its keys have, while groups that wrote them too
// (MSET) are not decided. Read first and draw then would lose a group's value: it can take its ticket
// before this one and be seen only after the read, and the new version would cover it without having
// it in it. So the ticket comes first, then every decision below it is awaited, and the
// caller reads and writes at this ticket. A group that decides later comes after this write.
// No other task runs on this shard meanwhile, so each round has one group less that can be newer.
template <typename Each>
uint64_t draw_over_groups(Server& server, FlatStore& store, Each&& each) {
    for (;;) {
        const uint64_t ticket = draw_own(server, store, each);
        server.atomic_await_decisions();
        bool newest = true;
        each([&](uint64_t hash, Slice key) {
            newest &= store.atomic_newest_ticket(hash, key) < ticket;
        });
        if (newest) return ticket;
    }
}
// `op`: the command, if its handler has not armed the notifications of the shard yet.
WorkError begin_plain_version(Server& server, Shard& shard, Slice key, uint64_t hash,
                              uint64_t snapshot, uint64_t origin_conn_id, Op* op) {
    if (__builtin_expect(snapshot != UINT64_MAX, false))
        g_plain_stale_cuts.fetch_add(1, std::memory_order_relaxed);
    // Cleanup is owner-pass work: every caller has already made the pass's single promotion
    // attempt before asking individual keys whether they still need a version.
    FlatStore& store = shard.store();
    cancel_applied_scripts(store, hash, key);
    const bool had_record = store.atomic_has_record(hash, key);
    // A key reserved by a staged cross-owner script carries no MVCC record of its own, so the
    // record test alone sent this write down the untracked physical path -- it mutated the value
    // in place, drew no ticket, and left the script's APPLY-side validation nothing to detect.
    // The reservation is exactly a demand that this branch be taken.
    // So is a read that an EXEC keeps: it still reads the value from before this write.
    const bool script_forced = !had_record && store.atomic_has_script_intent(hash, key);
    if (!had_record && !script_forced && !store.atomic_read_kept(hash)) {
        if (snapshot != UINT64_MAX) store.atomic_set_read_context(snapshot, origin_conn_id);
        return WorkError::None;
    }
    if (script_forced) {
        if (store.atomic_has_script_pin(hash, key)) server.note_script_forced_write();
    }

    // Writers must clone the newest committed version, even while an unrelated reservation
    // holds the safe read watermark behind a completed foreign write.
    store.atomic_set_read_context(snapshot, origin_conn_id);
    // Unless the newest version is a plain one that nobody can tell from its successor: then the
    // handler changes it where it is, and reads at its ticket as it would at a new one.
    // Here it is settled which undecided groups come after this write, and its event takes its place.
    std::optional<NotifyHold> hold;
    if (Op* carrier = op ? op : shard.notify_carrier();
        __builtin_expect(carrier && notify_any_interest(), false) &&
        store.atomic_group_undecided(hash, key))
        hold.emplace(shard, *carrier);
    uint64_t newest = 0;
    if (had_record && snapshot == UINT64_MAX && store.atomic_writes_in_place(hash, key, newest)) {
        if (hold) hold->place(hash);
#if TOMO_STRICT_BUILD
        // Others see the version from its ticket on: the reply waits for that as for a new one.
        order::assert_install("in-place write");
        order::record_current(newest);
#endif
        store.atomic_set_read_context(newest, origin_conn_id);
        return WorkError::None;
    }
    uint64_t ticket = 0;
    if (__builtin_expect(had_record && store.atomic_group_undecided(hash, key), false)) {
        ticket = draw_over_groups(server, store, [&](auto&& one) { one(hash, key); });
        store.atomic_set_read_context(ticket, origin_conn_id);
        if (hold) hold->place(hash);
    }
    hold.reset();
    KvObj* visible = store.find(hash, key);
    KvObj* clone = nullptr;
    if (visible) {
        ObjectImage image;
        if (!serialize_object(visible, image)) {
            store.atomic_clear_read_epoch();
            return WorkError::Oom;
        }
        const SnapshotHookStatus loaded =
            load_object_image(key, image, shard.type_limits(), clone, shard.store());
        if (loaded != SnapshotHookStatus::Ok || !clone) {
            store.atomic_clear_read_epoch();
            return loaded == SnapshotHookStatus::Oom ? WorkError::Oom : WorkError::Corrupt;
        }
    }

    void* prepared = nullptr;
    bool over_budget = false;
    FlatStore::SlotPromise promise(store, 1);
    if (!promise || !store.atomic_prepare_plain(key, hash, origin_conn_id, prepared) ||
        !promise.admit(hash, key, clone, &over_budget)) {
        if (prepared) store.atomic_discard_plain(prepared);
        if (clone) kvobj_free(clone);
        store.atomic_clear_read_epoch();
        if (!promise) return WorkError::InsertFailed;
        return over_budget ? WorkError::Maxmemory : WorkError::Oom;
    }
    if (!ticket) ticket = draw_own(server, store, [&](auto&& one) { one(hash, key); });
    const KvObj* const over = visible ? nullptr : store.atomic_state_before(hash, key);
    store.atomic_install_plain(hash, key, prepared, clone, ticket);
    if (over) note_plain_replaced(shard, op ? op : shard.notify_source(), hash, key, over);
    // The handler works at this ticket: a group that is decided meanwhile is newer, and not its business.
    store.atomic_set_read_context(ticket, origin_conn_id);
    return WorkError::None;
}

ScatterTaskResult execute_atomic_direct_rename(const Task& task, Shard& shard, Op& op,
                                               uint32_t owner_thread_id) {
    ScatterState& state = *task.scatter;
    ShardGroup& group = *group_for(state, shard.id());
    const auto source_done = [&](uint8_t outcome) {
        state.direct_ready.store(outcome, std::memory_order_release);
        step_taken(state, owner_thread_id);
    };
    bool source_group = false;
    for (uint32_t i = 0; i < group.count; i++)
        source_group |= state.key_order[group.begin + i] == 0;

    if (!txn_group_ready(state, shard, op)) {
        if (!state.aborted.load(std::memory_order_acquire)) return ScatterTaskResult::Defer;
        if (source_group) source_done(2);
        return ScatterTaskResult::Complete;
    }

    for (uint32_t i = 0; i < group.count; ++i) {
        const KeyRef& key = state.keys[state.key_order[group.begin + i]];
        if (!txn_group_touch(state, shard, key.hash, op.arg(key.arg))) {
            if (!state.aborted.load(std::memory_order_acquire)) return ScatterTaskResult::Defer;
            if (source_group) source_done(2);
            return ScatterTaskResult::Complete;
        }
    }

    if (!source_group) {
        const uint8_t ready = state.direct_ready.load(std::memory_order_acquire);
        if (ready == 0) return ScatterTaskResult::Retry;
        if (ready == 2 || state.aborted.load(std::memory_order_acquire))
            return ScatterTaskResult::Complete;
        return execute_atomic_apply(task, shard, op, owner_thread_id);
    }

    const KeyRef& source_key = state.keys[0];
    KvObj* source = shard.store().find(source_key.hash, op.arg(source_key.arg));
    if (!source) {
        state.final_reply = FinalReply::NoSuchKey;
        state.aborted.store(true, std::memory_order_release);
        source_done(2);
        return ScatterTaskResult::Complete;
    }

    KeyRef& destination_key = state.keys[1];
    ObjectImage& destination = state.apply[1];
    destination.present = true;
    destination.type = static_cast<Type>(source->type);
    destination.expire_at_ms = source->expire_at_ms();
    // Foreign destinations build against their own cache and quota.
    if (destination.type == Type::String && destination_key.shard != uint32_t(shard.id())) {
        if (!serialize_object(source, destination)) {
            group.error = WorkError::Oom;
            state.aborted.store(true, std::memory_order_release);
            source_done(2);
            return ScatterTaskResult::Complete;
        }
        source_done(1);
        return execute_atomic_apply(task, shard, op, owner_thread_id);
    }
    KvObj* clone = nullptr;
    if (destination.type == Type::String) {
        KvObjRawReadBuffer raw;
        clone = source->is_int()
                    ? kvobj_new_int(op.arg(destination_key.arg), source->int_value(),
                                    destination.expire_at_ms, source->has_ttl_slot())
                    : xshard_make_string(op.arg(destination_key.arg),
                                         kvobj_string_value(source, raw), destination.expire_at_ms,
                                         false, source->has_ttl_slot(), &shard.store());
    } else {
        if (!serialize_object(source, destination)) {
            group.error = WorkError::Oom;
        } else {
            const SnapshotHookStatus loaded =
                load_object_image(op.arg(destination_key.arg), destination, shard.type_limits(),
                                  clone, shard.store());
            if (loaded != SnapshotHookStatus::Ok || !clone)
                group.error =
                    loaded == SnapshotHookStatus::Oom ? WorkError::Oom : WorkError::Corrupt;
        }
    }
    if (!clone || group.error != WorkError::None) {
        if (clone) kvobj_free(clone);
        if (group.error == WorkError::None) group.error = WorkError::Oom;
        state.aborted.store(true, std::memory_order_release);
        source_done(2);
        return ScatterTaskResult::Complete;
    }
    destination_key.stable_object = clone;
    destination_key.key_anchor = clone;
    source_done(1);
    return execute_atomic_apply(task, shard, op, owner_thread_id);
}

ScatterTaskResult execute_atomic_apply(const Task& task, Shard& shard, Op& op,
                                       uint32_t owner_thread_id) {
    ScatterState& state = *task.scatter;
    ShardGroup& group = *group_for(state, shard.id());
    FlatStore& store = shard.store();

    // The phase-one destination observation is sufficient for computing an unconditional image.
    // NX decisions are different: their precondition must still hold at the owner immediately
    // before installation. The owner cannot interleave another task between this validation and
    // the physical exchange.
    if (!state.aborted.load(std::memory_order_acquire) &&
        (state.kind == Kind::Renamenx || (state.kind == Kind::Copy && !state.copy_replace))) {
        for (uint32_t i = 0; i < group.count; i++) {
            const uint32_t pos = state.key_order[group.begin + i];
            if (pos != 1) continue;
            const KeyRef& key = state.keys[pos];
            store.atomic_set_read_context(UINT64_MAX, state.multi_child ? state.origin_conn_id : 0);
            if (store.atomic_has_record(key.hash, op.arg(key.arg))) {
                // A foreign undecided value is deliberately invisible to ordinary reads. For an
                // NX validator it is a reservation: let its group decide, then re-run validation.
                // One hash probe of both tables answers "is there a physical candidate"; the
                // previous full for_each walk of the shard ran on every Retry of this arm and
                // stalled the owner for the whole table while the foreign group was undecided.
                bool undecided = false;
                store.atomic_visit_unit_records(
                    key.hash, op.arg(key.arg), false,
                    [&](AtomicEntry& entry) {
                        if (state.multi_parent) {
                            // A child validates against earlier private writes
                            // of its parent, including sibling child installs.
                            const void* parent =
                                entry.plain()
                                    ? (entry.group_epoch
                                           ? reinterpret_cast<MultiDecision*>(entry.group_epoch)
                                                 ->owner
                                           : nullptr)
                                    : (entry.group->multi_child ? entry.group->multi_parent
                                                                : nullptr);
                            if (parent == state.multi_parent) return;
                        }
                        if (entry.group != &state && entry.group_epoch &&
                            !entry.group_epoch->load(std::memory_order_acquire) &&
                            !(entry.group_aborted &&
                              entry.group_aborted->load(std::memory_order_acquire)))
                            undecided = true;
                    },
                    UINT64_MAX);
                if (undecided && store.atomic_has_physical(key.hash, op.arg(key.arg)))
                    return ScatterTaskResult::Defer;
            }
            // A foreign finalizer can publish its ticket during this owner turn.
            // Check decisions before reading: finding absence first, then seeing
            // a committed word here, could incorrectly pass both validations.
            if (store.find(key.hash, op.arg(key.arg))) {
                state.conditional_failed.store(true, std::memory_order_release);
                state.aborted.store(true, std::memory_order_release);
                return ScatterTaskResult::Complete;
            }
        }
    }
    if (state.aborted.load(std::memory_order_acquire)) return ScatterTaskResult::Complete;

    // A mover is admitted once, before any visible change. A DENYOOM mover is admitted on
    // every participating owner here, while the group is still undecided, so a refusal aborts it
    // whole; every mover then installs with the shard budget lifted (no DENYOOM: never refused).
    std::optional<MoverMemoryScope> mover_memory;
    if (is_two_key_mover(state.kind)) {
        if ((op.spec->flags & CmdFlags::DenyOom) &&
            !store.budget_admit(op.arg(state.keys[state.key_order[group.begin]].arg))) {
            group.error = WorkError::Maxmemory;
            state.aborted.store(true, std::memory_order_release);
            return ScatterTaskResult::Complete;
        }
        mover_memory.emplace(store);
    }

    FlatStore::SlotPromise promise(store, group.count);
    if (!promise) {
        group.error = WorkError::InsertFailed;
        state.aborted.store(true, std::memory_order_release);
        return ScatterTaskResult::Complete;
    }

    // Materialize the entire owner pass before admission or any exchange. This makes loader OOM
    // and corrupt images pure validation failures, and leaves the normal install loop infallible.
    for (uint32_t i = 0; i < group.count; i++) {
        const uint32_t pos = state.key_order[group.begin + i];
        KeyRef& key = state.keys[pos];
        const Slice key_slice = op.arg(key.arg);
        const ObjectImage& image = state.apply[pos];
        // RENAME/COPY string sources can hand an already materialized, unlinked destination
        // object across the hop. Its source owner built it while the bytes were hot, avoiding a
        // serialize-vector/load round trip; key_anchor remains the ownership bit until install.
        if (key.stable_object && (state.kind == Kind::Lmove || state.kind == Kind::Rpoplpush) &&
            state.images[pos].expanded && !op.arg(1).key_mem_eq(op.arg(2))) {
            if (!xshard_finish_list_candidate(key.stable_object, shard.type_limits().list, pos != 0,
                                              pos ? state.to_left : state.from_left,
                                              Slice(state.result->bulk))) {
                group.error = WorkError::Oom;
                state.aborted.store(true, std::memory_order_release);
                return ScatterTaskResult::Complete;
            }
        }
        if (key.stable_object) continue;
        KvObj* value = nullptr;
        if (image.present) {
            const SnapshotHookStatus loaded =
                load_object_image(key_slice, image, shard.type_limits(), value, shard.store());
            if (loaded != SnapshotHookStatus::Ok || !value) {
                group.error =
                    loaded == SnapshotHookStatus::Oom ? WorkError::Oom : WorkError::Corrupt;
                state.aborted.store(true, std::memory_order_release);
                return ScatterTaskResult::Complete;
            }
        } else {
            // A tombstone has no installed value from which the pending entry can borrow key
            // identity. Keep a tiny arena-owned anchor alive until the record itself retires.
            value = xshard_make_string(key_slice, Slice{}, -1, false, false, &shard.store());
            if (!value) {
                group.error = WorkError::Oom;
                state.aborted.store(true, std::memory_order_release);
                return ScatterTaskResult::Complete;
            }
        }
        key.stable_object = value;
        key.key_anchor = value;
    }

    // Allocate the record before the first budget check, as in MSET.
    // Reusing a cached entry transfers its charge to live metadata.
    const uint32_t owner_slot = state.server->executor_slot(owner_thread_id);
    if (owner_slot >= state.owner_slots) std::abort();
    auto* owner_refs = &state.owner_record_refs[owner_slot].nodes;
    void* pending_entry = store.atomic_prepare_group(
        &state, group.begin, group.count, publish_epoch(state), &state.record_refs,
        publish_aborted(state), state.origin_conn_id, owner_refs, group.membership);
    if (!pending_entry) {
        group.error = WorkError::Oom;
        state.aborted.store(true, std::memory_order_release);
        return ScatterTaskResult::Complete;
    }

    uint32_t admitted = 0;
    bool over_budget = false;
    for (; admitted < group.count; admitted++) {
        const uint32_t pos = state.key_order[group.begin + admitted];
        KeyRef& key = state.keys[pos];
        KvObj* incoming = state.apply[pos].present ? key.stable_object : nullptr;
        if (!promise.admit(key.hash, op.arg(key.arg), incoming, &over_budget)) break;
    }
    if (admitted != group.count) {
        for (uint32_t i = 0; i < admitted; i++) {
            const uint32_t pos = state.key_order[group.begin + i];
            store.atomic_unadmit(state.apply[pos].present ? state.keys[pos].stable_object
                                                          : nullptr);
        }
        store.atomic_discard_group(pending_entry);
        group.error = over_budget ? WorkError::Maxmemory : WorkError::Oom;
        state.aborted.store(true, std::memory_order_release);
        return ScatterTaskResult::Complete;
    }

    if (state.aborted.load(std::memory_order_acquire)) {
        for (uint32_t i = 0; i < group.count; i++) {
            const uint32_t pos = state.key_order[group.begin + i];
            store.atomic_unadmit(state.apply[pos].present ? state.keys[pos].stable_object
                                                          : nullptr);
        }
        store.atomic_discard_group(pending_entry);
        return ScatterTaskResult::Complete;
    }

    size_t parked_bytes = 0;
    size_t installed_bytes = 0;
    // As in xshard_execute, whose notification scope is still open.
    const bool notify = (op.spec->flags & CmdFlags::NotifySelected) || shard.has_watches();
    for (uint32_t i = 0; i < group.count; i++) {
        const uint32_t pos = state.key_order[group.begin + i];
        KeyRef& key = state.keys[pos];
        KvObj* value = state.apply[pos].present ? key.stable_object : nullptr;
        if (value && state.apply[pos].preserve_eviction_meta)
            geo_store_preserve_metadata(shard, op.arg(key.arg), key.hash, value);
        KvObj* watch_previous = nullptr;
        if (shard.has_watches())
            watch_previous = store.find_and_leave(key.hash, op.arg(key.arg));
        const bool watch_changed =
            shard.has_watches() &&
            (state.kind != Kind::Script || (state.status[pos] & kScriptModified)) &&
            (value || watch_previous) &&
            !(state.kind == Kind::Smove && pos == 1 &&
              state.images[pos].entries == state.apply[pos].entries);
        KvObj* old = store.atomic_install_group(pending_entry, key.hash, op.arg(key.arg), value);
        // Empty STORE results notify only when their owner actually replaced a
        // destination. Phase one intentionally reads only the sources. Like Redis
        // dbDelete they delete a lapsed one too; anything else ends it by expiry.
        if (!value && pos == 0 &&
            (state.kind == Kind::Bitop || is_store_setop(state.kind) ||
             is_store_zsetop(state.kind) || state.kind == Kind::Zrangestore ||
             (is_geo_kind(state.kind) && state.geo_store) ||
             (state.kind == Kind::Sort && state.sort_options.store)))
            state.images[pos].present =
                store.atomic_state_before(key.hash, op.arg(key.arg), old) != nullptr;
        else
            notify_displaced(shard, notify ? &op : nullptr, key.hash, op.arg(key.arg), old);
        if (watch_changed) watch_record_modified(shard, op.arg(key.arg));
        if (old) parked_bytes += kvobj_size(old);
        if (value) {
            installed_bytes += kvobj_size(value);
            key.key_anchor = nullptr;  // the store owns the installed candidate
        }
    }
    store.atomic_finish_group_install(parked_bytes, installed_bytes);
    // A claim unit cannot be cancelled by a scatter writer. Plain writers
    // retain the separate blind-record census and their claim gate.
    bool cancel_target = state.multi_child;
#ifdef TOMO_ONEWAVE_TEST
    if (TOMO_ONEWAVE_TEST(11)) cancel_target = state.kind == Kind::Script || state.multi_child;
#endif
    store.atomic_publish_group(pending_entry, cancel_target);
    note_owner_record_install(state, *owner_refs);
    return ScatterTaskResult::Complete;
}

}  // namespace

uint64_t xshard_atomic_key_hash(const ScatterState* state, uint32_t ordered_index) {
    if (!state || ordered_index >= state->key_count) std::abort();
    return state->keys[state->key_order[ordered_index]].hash;
}

Slice xshard_atomic_key_slice(const ScatterState* state, uint32_t ordered_index) {
    if (!state || ordered_index >= state->key_count) std::abort();
    const KeyRef& key = state->keys[state->key_order[ordered_index]];
    if (!key.stable_object) std::abort();
    return key.stable_object->key();
}

namespace {

// THE KEY THIS OP WAS ROUTED ON, which is not always argv[1].  Op::key() is argv[1] by
// construction; the registry has carried the real key position since OBJECT ENCODING arrived, and
// the IO router already hashes arg(spec->first_key) into op.hash.  The program-order and MVCC
// bookkeeping below must name the SAME key the router hashed.  Pairing op.hash with argv[1] made a
// container subcommand record its hazard under the literal "ENCODING"/"USAGE": no record ever
// matched, so a younger OBJECT ENCODING overtook an older cross-shard group of its own connection
// and answered from before it -- nil for a key its own MSET had already created, and the old
// encoding for a key its own DEL had already removed.  For every ordinary single-key row
// (first_key == 1) this is argv[1] and nothing changes.
inline Slice op_routed_key(const Op& op) {
    const int16_t first = op.spec->first_key;
    if (first >= 1 && static_cast<uint32_t>(first) < op.argc())
        return op.arg(static_cast<uint32_t>(first));
    return op.key();
}

template <typename Fn>
bool with_touched_keys(Op& op, Fn&& fn) {
    Kind kind;
    if (!classify(op, kind)) {
        const uint32_t count = op.argc() > 1 ? 1 : 0;
        fn(count, [&](uint32_t) { return std::pair<uint64_t, Slice>{op.hash, op_routed_key(op)}; });
        return true;
    }
    XshardKeyPlan keys;
    if (!classify_keys(op, kind, keys)) return false;
    const uint32_t count = key_count_for(keys);
    fn(count, [&](uint32_t i) {
        const uint32_t arg = key_arg_for(keys, i);
        const Slice key = op.arg(arg);
        return std::pair<uint64_t, Slice>{FlatStore::hash_key(key), key};
    });
    return true;
}

template <typename Fn>
bool for_each_touched_key(Op& op, Fn&& fn) {
    return with_touched_keys(op, [&](uint32_t count, auto&& key_at) {
        for (uint32_t i = 0; i < count; i++) {
            const auto [hash, key] = key_at(i);
            fn(hash, key);
        }
    });
}

uint64_t snapshot_exclusive_floor(uint64_t snapshot) {
    return snapshot == UINT64_MAX ? UINT64_MAX : snapshot + 1;
}

struct SnapshotFloor {
    uint64_t floor = UINT64_MAX;
    uint32_t refs = 0;
};

}  // namespace

// LAT16: the floor a registered cut was counted under. Its snapshot can have moved up since
// (xshard.h, RegisteredCut), so recomputing the floor from it misses the cached minimum's
// refcount and pins this IO's published floor.
uint64_t ScatterArenaPool::counted_cut(size_t slot) const {
#ifdef TOMO_LAT16_NC_RECOMPUTE
    // Negative-control only (forced rows lat16-floor-*): the pre-lat16 recomputation.
    return snapshot_exclusive_floor(unresolved_snapshots_[slot].state->snapshot);
#else
    return unresolved_snapshots_[slot].cut;
#endif
}

void ScatterArenaPool::recount_snapshot_floor() {
    SnapshotFloor exact;
    for (size_t i = 0; i < unresolved_snapshots_.size(); i++) {
        const uint64_t cut = counted_cut(i);
        if (cut < exact.floor) {
            exact.floor = cut;
            exact.refs = 1;
        } else if (cut == exact.floor) {
            exact.refs++;
        }
    }
    unresolved_snapshot_floor_ = exact.floor;
    unresolved_floor_refs_ = exact.refs;
}

// IO only. Publish all obligations, including equal minima, plain holds and
// strict private pools. The global minimum stays conservative for unscoped
// consumers. A new registration publishes both before confirming its cut.
void ScatterArenaPool::publish_shard_floors(Server& server, uint32_t owner_io) {
    auto* row = server.shard_floors().row(owner_io);
    if (!row || !row->tracking) return;
    uint64_t common = UINT64_MAX;
    std::array<uint64_t, UINT8_MAX + 1> floors;
    const auto n = server.nshards();
    std::fill_n(floors.begin(), n, UINT64_MAX);
    bool scoped = false;
    auto collect = [&](ScatterArenaPool& pool) {
        common = std::min(common, pool.holds_.floor());
        for (const auto& slot : pool.unresolved_snapshots_) {
            if (!slot.state->shard_scoped) {
                common = std::min(common, slot.cut);
                continue;
            }
            scoped = true;
            auto& scan = *static_cast<ScatterState*>(slot.state);
            // KEYS always has a dense all-shard array. At registration the
            // group IDs have not yet been filled but no group is released.
            for (uint32_t sid = 0; sid < n; ++sid)
                if (!std::atomic_ref(scan.groups[sid].cut_released).load(std::memory_order_acquire))
                    floors[sid] = std::min(floors[sid], slot.cut);
        }
    };
#if TOMO_STRICT_BUILD && !defined(TOMO_POOL20_NC_LAST_WRITER)
    for (auto* p = server.strict_floor_pools(owner_io); p; p = p->floor_next_) collect(*p);
#else
    collect(*this);
#endif
    if (scoped)
        for (uint32_t sid = 0; sid < n; ++sid) row->floor[sid].store(std::min(common, floors[sid]));
    row->active.store(scoped);
    row->tracking = scoped;
}

#if TOMO_STRICT_BUILD && !defined(TOMO_POOL20_NC_LAST_WRITER)
// POOL20 (xshard.h, ONE PUBLISHED READ CUT): the strict engine's slot is the minimum over every
// pool of the IO thread that holds a finite floor -- its own pool and the private pools of the EXEC
// states it dispatched -- so no pool's publication can lift it over a cut another pool still
// holds. Each pool keeps its exact local minimum (published_snapshot_floor_); a pool joins its IO's
// list when that minimum becomes finite and leaves it at UINT64_MAX. The list is short (the IO pool
// and the EXEC states with a registered RANDOMKEY/PFCOUNT child), IO-thread only, and walked only
// when a member's minimum changes. The store is still seq_cst, and still precedes the
// registration's confirmation load (register_snapshot); a registration that leaves the slot
// unchanged is already covered by a lower floor in the slot.
void ScatterArenaPool::floor_unlink() {
    ScatterArenaPool*& head = floor_server_->strict_floor_pools(floor_io_);
    if (floor_prev_)
        floor_prev_->floor_next_ = floor_next_;
    else
        head = floor_next_;
    if (floor_next_) floor_next_->floor_prev_ = floor_prev_;
    floor_next_ = floor_prev_ = nullptr;
    floor_linked_ = false;
}

void ScatterArenaPool::publish_snapshot_floor(Server& server, uint32_t owner_io) {
    const uint64_t floor = std::min(unresolved_snapshot_floor_, holds_.floor());
    if (floor == published_snapshot_floor_) {
        publish_shard_floors(server, owner_io);
        return;
    }
    published_snapshot_floor_ = floor;
    // A pool serves one IO while it holds a floor (a recycled EXEC state's pool may move between
    // IOs only after its last cut is gone, when it is no longer linked).
    if (floor_linked_ && (floor_server_ != &server || floor_io_ != owner_io)) std::abort();
    ScatterArenaPool*& head = server.strict_floor_pools(owner_io);
    if (floor != UINT64_MAX && !floor_linked_) {
        floor_server_ = &server;
        floor_io_ = owner_io;
        floor_prev_ = nullptr;
        floor_next_ = head;
        if (head) head->floor_prev_ = this;
        head = this;
        floor_linked_ = true;
    } else if (floor == UINT64_MAX && floor_linked_) {
        floor_unlink();
    }
    uint64_t slot = UINT64_MAX;
    for (const ScatterArenaPool* pool = head; pool; pool = pool->floor_next_)
        slot = std::min(slot, pool->published_snapshot_floor_);
    uint64_t& stored = server.strict_floor_slot(owner_io);
    if (slot != stored) {
        stored = slot;
        server.publish_atomic_read_floor(owner_io, slot);
    }
    publish_shard_floors(server, owner_io);
}
#else
#if TOMO_STRICT_BUILD
void ScatterArenaPool::floor_unlink() {}  // negative-control image: no list (last writer wins)
#endif
void ScatterArenaPool::publish_snapshot_floor(Server& server, uint32_t owner_io) {
    const uint64_t floor = std::min(unresolved_snapshot_floor_, holds_.floor());
    if (floor != published_snapshot_floor_) {
        published_snapshot_floor_ = floor;
        server.publish_atomic_read_floor(owner_io, floor);
    }
    publish_shard_floors(server, owner_io);
}
#endif

void ScatterArenaPool::raise_cut(Server& server, Op& op, uint64_t ticket) {
    server.atomic_commit_reach(ticket);
    confirmed_snapshot_cut_ = std::max(confirmed_snapshot_cut_, ticket);
    if (op.has_read_cut() && op.read_cut(ticket) < ticket) op.set_read_cut(ticket);
}

uint64_t ScatterArenaPool::plain_hold_begin(Server& server, PlainReadHold& hold, uint64_t cut,
                                            uint16_t next_id, uint8_t& bucket, uint32_t owner_io) {
    cut = std::max(cut, confirmed_snapshot_cut_);
#ifndef TOMO_TORNREG_PER_READ
    if (hold.b_slot != PlainReadHold::kNone) {
        bucket = 2;
        return cut;
    }
#else
    // Allocate before publishing a cut. The negative control aborts on OOM;
    // it is an instruction/count control, never a supported production mode.
    per_read_holds_.reserve(per_read_holds_.size() + 1);
#endif
    bool created = false;
    const uint16_t slot = holds_.acquire(cut, created);
    if (created) {
        publish_snapshot_floor(server, owner_io);
        // A cleanup that missed publication sampled its cutoff before this confirmation.
        const uint64_t confirmed = server.atomic_snapshot();
        if (confirmed != cut) {
            holds_.raise_newest(confirmed);
            cut = confirmed;
            publish_snapshot_floor(server, owner_io);
        }
    }
#ifdef TOMO_TORNREG_PER_READ
    per_read_holds_.push_back({&hold, slot, static_cast<uint16_t>(next_id + 1)});
    hold.a_slot = slot;
    hold.a_end = static_cast<uint16_t>(next_id + 1);
    bucket = 1;
#else
    if (!hold.live()) {
        hold.a_slot = slot;
        hold.a_end = next_id;
        bucket = 1;
    } else {
        hold.b_slot = slot;
        hold.b_end = next_id;
        bucket = 2;
    }
#endif
    return cut;
}

void ScatterArenaPool::plain_hold_retire(Server& server, PlainReadHold& hold, uint64_t flush,
                                         bool quiesced, uint32_t owner_io) {
#ifdef TOMO_TORNREG_PER_READ
    hold.a_slot = PlainReadHold::kNone;
    for (size_t i = 0; i < per_read_holds_.size();) {
        const auto ref = per_read_holds_[i];
        if (ref.connection != &hold) {
            ++i;
            continue;
        }
        if (quiesced || static_cast<int16_t>(ref.end - uint16_t(flush)) <= 0) {
            holds_.release(ref.slot);
            per_read_holds_.erase(per_read_holds_.begin() + i);
        } else {
            hold.a_slot = ref.slot;
            ++i;
        }
    }
    publish_snapshot_floor(server, owner_io);
    return;
#endif
    const uint16_t frontier = static_cast<uint16_t>(flush);
    const auto done = [&](uint16_t end) {
        return quiesced || static_cast<int16_t>(end - frontier) <= 0;
    };
    if (!done(hold.a_end)) return;
    holds_.release(hold.a_slot);
    hold.a_slot = hold.b_slot;
    hold.a_end = hold.b_end;
    hold.b_slot = PlainReadHold::kNone;
    if (hold.live() && done(hold.a_end)) {
        holds_.release(hold.a_slot);
        hold.a_slot = PlainReadHold::kNone;
    }
    publish_snapshot_floor(server, owner_io);
}

void ScatterArenaPool::plain_hold_drop(Server& server, PlainReadHold& hold, uint8_t bucket,
                                       uint32_t owner_io) {
#ifndef TOMO_TORNREG_PER_READ
    uint16_t& slot = bucket == 1 ? hold.a_slot : hold.b_slot;
    holds_.release(slot);
    slot = PlainReadHold::kNone;
    publish_snapshot_floor(server, owner_io);
#endif
}

void ScatterArenaPool::plain_hold_discard(Server& server, PlainReadHold& hold, uint32_t owner_io) {
    if (!hold.live()) return;
#ifdef TOMO_TORNREG_PER_READ
    plain_hold_retire(server, hold, 0, true, owner_io);
    return;
#endif
    holds_.release(hold.a_slot);
    if (hold.b_slot != PlainReadHold::kNone) holds_.release(hold.b_slot);
    hold.a_slot = hold.b_slot = PlainReadHold::kNone;
    publish_snapshot_floor(server, owner_io);
}

bool ScatterArenaPool::register_snapshot(Server& server, SnapshotCut* state, uint32_t owner_io) {
    uint64_t cut = snapshot_exclusive_floor(state->snapshot);
    try {
        unresolved_snapshots_.push_back({state, cut});  // LAT16: the floor it is counted under
    } catch (const std::bad_alloc&) {
        return false;
    }
    state->snapshot_slot = static_cast<uint32_t>(unresolved_snapshots_.size() - 1);
    state->snapshot_registered = true;
    if (cut < unresolved_snapshot_floor_) {
        unresolved_snapshot_floor_ = cut;
        unresolved_floor_refs_ = 1;
    } else if (cut == unresolved_snapshot_floor_) {
        unresolved_floor_refs_++;
    }
    publish_snapshot_floor(server, owner_io);

    // Publish the successor of each inclusive read cut. A version visible at the oldest snapshot
    // is then strictly below the floor and may become the sole physical representation without
    // violating the freeing invariant. Publishing the cut is a hazard-pointer handshake: cleanup
    // may have sampled the old floor
    // between our first commit_seq load and the store above. If a commit raced through that
    // window, adopt the confirmed (newer) cut; cleanup can only have retained its winner. If the
    // sequence is unchanged, promotion of that winner is also a valid representation of our cut.
    const uint64_t confirmed = server.atomic_snapshot();
    confirmed_snapshot_cut_ = std::max(confirmed_snapshot_cut_, confirmed);
    if (confirmed != state->snapshot) {
        const uint64_t old_cut = cut;
        state->snapshot = confirmed;
        cut = snapshot_exclusive_floor(confirmed);
        unresolved_snapshots_[state->snapshot_slot].cut = cut;
        if (old_cut == unresolved_snapshot_floor_) {
            if (!unresolved_floor_refs_) std::abort();
            unresolved_floor_refs_--;
        }
        if (cut < unresolved_snapshot_floor_) {
            unresolved_snapshot_floor_ = cut;
            unresolved_floor_refs_ = 1;
        } else if (cut == unresolved_snapshot_floor_) {
            unresolved_floor_refs_++;
        }
        if (!unresolved_floor_refs_) recount_snapshot_floor();
        publish_snapshot_floor(server, owner_io);
    }
    return true;
}

void ScatterArenaPool::unregister_snapshot(Server& server, SnapshotCut* state, uint32_t owner_io) {
    if (!state->snapshot_registered) return;
    const uint32_t slot = state->snapshot_slot;
    if (slot != UINT32_MAX) {
        if (slot >= unresolved_snapshots_.size() || unresolved_snapshots_[slot].state != state)
            std::abort();
        const uint64_t cut = counted_cut(slot);  // LAT16: the floor it was counted under
        if (cut == unresolved_snapshot_floor_) {
            if (!unresolved_floor_refs_) std::abort();
            unresolved_floor_refs_--;
        }
        const RegisteredCut moved = unresolved_snapshots_.back();
        unresolved_snapshots_[slot] = moved;
        moved.state->snapshot_slot = slot;
        unresolved_snapshots_.pop_back();
        state->snapshot_slot = UINT32_MAX;
    }
    state->snapshot_registered = false;
    if (!unresolved_floor_refs_) recount_snapshot_floor();
    publish_snapshot_floor(server, owner_io);
}

uint32_t ScatterArenaPool::refresh_snapshot_floor(Server& server, uint32_t owner_io) {
    // The time axis of the same floor: units their owners completed since the last pass.
    const uint32_t settled = ExpiryCuts::settle(owner_io);
    const uint64_t completed = server.atomic_snapshot_completions(owner_io);
    if (completed == observed_snapshot_completions_) {
        if (__builtin_expect(settled != 0, false)) server.idle_stats(owner_io).upkeep += settled;
        return settled;
    }
    observed_snapshot_completions_ = completed;
#if TOMO_STRICT_BUILD
    // STRICT14 LEANWIN: lean readers an owner accepted (strict14_window_done) free their slots here,
    // in the same pass as the completed cuts below.
    for (size_t i = 0; i < lean_slots_.size();) {
        ScatterState* reader = lean_slots_[i];
        if (reader->strict_lean->window_done.load(std::memory_order_acquire))
            lean_slot_release(reader);  // moves the last slot into i
        else
            ++i;
    }
#endif
    for (size_t i = 0; i < unresolved_snapshots_.size();) {
        SnapshotCut* state = unresolved_snapshots_[i].state;
        if (!state->snapshot_complete.load(std::memory_order_acquire)) {
            i++;
            continue;
        }
        const uint64_t cut = counted_cut(i);  // LAT16: the floor it was counted under
        if (cut == unresolved_snapshot_floor_) {
            if (!unresolved_floor_refs_) std::abort();
            unresolved_floor_refs_--;
        }
        const RegisteredCut moved = unresolved_snapshots_.back();
        unresolved_snapshots_[i] = moved;
        moved.state->snapshot_slot = static_cast<uint32_t>(i);
        unresolved_snapshots_.pop_back();
        state->snapshot_slot = UINT32_MAX;
    }
    if (!unresolved_floor_refs_) recount_snapshot_floor();
    publish_snapshot_floor(server, owner_io);
#if !TOMO_STRICT_BUILD
    server.idle_stats(owner_io).upkeep +=
        1 + settled;  // the window has no limit here: nobody waits
#endif
    return 1;
}

#if TOMO_STRICT_BUILD
// STRICT14 LEANWIN: one window for the cuts and the lean readers' admission-only slots.
bool ScatterArenaPool::can_register_snapshot() const {
    return unresolved_snapshots_.size() + lean_slots_.size() < snapshot_window;
}

bool ScatterArenaPool::lean_slot_take(ScatterState* reader) {
    if (!reader->strict_lean || reader->strict_lean->window_slot) std::abort();
    try {
        lean_slots_.push_back(reader);
    } catch (const std::bad_alloc&) {
        return false;
    }
    reader->strict_lean->window_index = static_cast<uint32_t>(lean_slots_.size() - 1);
    reader->strict_lean->window_slot = true;
    return true;
}

void ScatterArenaPool::lean_slot_release(ScatterState* reader) {
    StrictLeanState& lean = *reader->strict_lean;
    if (!lean.window_slot) return;
    const uint32_t index = lean.window_index;
    if (index >= lean_slots_.size() || lean_slots_[index] != reader) std::abort();
    ScatterState* moved = lean_slots_.back();
    lean_slots_[index] = moved;
    moved->strict_lean->window_index = index;
    lean_slots_.pop_back();
    lean.window_index = UINT32_MAX;
    lean.window_slot = false;
}
#else
bool ScatterArenaPool::can_register_snapshot() const {
    return unresolved_snapshots_.size() < snapshot_window;
}
#endif

// Included from atomics_glue.inc.
void ScatterArenaPool::defer_destroy(ScatterState* state) {
    // Retired states cannot be enqueued again. Use a separate link from the
    // commit/second-wave lists. Even at OOM every pinned arena stays reachable.
    if (deferred_tail_) {
        state->retired_next = deferred_tail_->retired_next;
        deferred_tail_->retired_next = state;
    } else {
        state->retired_next = state;
    }
    deferred_tail_ = state;
    ++deferred_count_;
    if (state->pooled)
        memory_->deferred_bytes.fetch_add(size_t{1} << arena_class(state->arena_bytes),
                                          std::memory_order_relaxed);
    if (state->server) {
        auto& stats = state->server->thread(state->owner_io).atomic_admission_state();
        stats.deferred_waiting_hwm =
            std::max<uint64_t>(stats.deferred_waiting_hwm, deferred_count_);
    }
}

uint32_t ScatterArenaPool::reap_deferred(uint64_t now_ms, uint32_t beat_ms) {
    // Called once at pass entry. The pool keeps its blocks as long as multi-key commands come at
    // all: a pass or a nap without one says nothing, and refilling cost an MGET with 16 workers
    // 3,000 cycles. A whole background beat without a plan closes the busy period.
    const auto retired = std::exchange(retired_, 0);
    if (std::exchange(active_, false) || retired)
        trim_ms_ = now_ms + beat_ms;
    else if (now_ms >= trim_ms_ && live_ == deferred_count_ + (warm_ != nullptr) &&
             (cached_classes_ || warm_))
        trim();
    return reap_deferred(retired + 1);
}

// What the watch of a client still refers to goes with the end of that watch, and not on a beat.
bool ScatterArenaPool::upkeep_left() const {
    if (active_ || retired_ ||
        ((cached_classes_ || warm_) && live_ == deferred_count_ + (warm_ != nullptr)))
        return true;
    const ScatterState* state = deferred_tail_;
    for (size_t left = deferred_count_; left; --left) {
        state = state->retired_next;
        if (!(state->watch_refs.load(std::memory_order_acquire) & ~ScatterState::kGroupAttemptRef))
            return true;
    }
    return false;
}

uint32_t ScatterArenaPool::reap_deferred(size_t budget) {
    uint32_t reaped = 0;
    deferred_last_examined_ = 0;
    const size_t limit = std::min(budget, deferred_count_);
    while (deferred_last_examined_ < limit) {
        auto* state = deferred_tail_->retired_next;
        ++deferred_last_examined_;
        if (state->server) {
            auto& stats = state->server->thread(state->owner_io).atomic_admission_state();
            ++stats.deferred_examined;
            if (budget != UINT32_MAX)
                stats.deferred_examined_max =
                    std::max<uint64_t>(stats.deferred_examined_max, deferred_last_examined_);
        }
#ifndef TOMO_ATOMHOT_EARLY_DESTROY
        if ((state->record_refs.load(std::memory_order_acquire) != 0 ||
             state->watch_refs.load(std::memory_order_acquire) != 0) &&
            !txn_group_release(*state)) {
            deferred_tail_ = state;
            continue;
        }
#endif
        if (--deferred_count_)
            deferred_tail_->retired_next = state->retired_next;
        else
            deferred_tail_ = nullptr;
        if (state->pooled)
            memory_->deferred_bytes.fetch_sub(size_t{1} << arena_class(state->arena_bytes),
                                              std::memory_order_relaxed);
        free_state_key_anchors(*state);
        destroy_storage(state);
        ++reaped;
    }
    return reaped;
}

namespace {

// A command that writes several keys, at the gate of the save under way. It goes on after a look that has
// found every key ready, from the first to the last, and after nothing else. What an earlier look has found
// says nothing: the command can have been parked since, over the cut of this save or into the next one, and
// then changes a value whose picture is not taken, or is half done. The save itself knows what it is done
// with (its cursor, the mark on a key whose picture was taken), so asking again costs two lookups a key.
// `waits` is the key that was not ready last time, and is asked first: a long picture takes many looks, and
// in all of them but the last the other keys are left alone.
template <class Ask>
FlatStore::SnapshotWriteResult snapshot_prepare_keys(uint32_t count, uint32_t& waits, Ask&& ask) {
    using Result = FlatStore::SnapshotWriteResult;
    if (waits && waits < count)
        if (const Result result = ask(waits); result != Result::Ready) return result;
    for (uint32_t i = 0; i < count; ++i)
        if (const Result result = ask(i); result != Result::Ready) {
            waits = i;
            return result;
        }
    return Result::Ready;
}

}  // namespace

FlatStore::SnapshotWriteResult xshard_local_snapshot_prepare(Op& op, Shard& shard) {
    Kind kind;
    if (!classify(op, kind)) return FlatStore::SnapshotWriteResult::Ready;
    XshardKeyPlan keys;
    if (!classify_keys(op, kind, keys)) return FlatStore::SnapshotWriteResult::Error;
    return snapshot_prepare_keys(key_count_for(keys, true), op.zc_len, [&](uint32_t i) {
        const uint32_t arg = key_arg_for(keys, i, true);
        const Slice key = op.arg(arg);
        return shard.store().snapshot_prepare_write(arg == 1 ? op.hash : FlatStore::hash_key(key),
                                                    key);
    });
}

FlatStore::SnapshotWriteResult xshard_snapshot_prepare(ScatterState& state, Op& op, Shard& shard) {
    ShardGroup* group = group_for(state, shard.id());
    if (!group || !shard.store().snapshot_active()) return FlatStore::SnapshotWriteResult::Ready;
    // Detaching leaves the frozen words in place. Only their original
    // snapshot cursor may consume them until capture releases table 1.
    if (state.kind == Kind::Flush) return FlatStore::SnapshotWriteResult::Ready;
    const auto key = [&](uint32_t i) -> const KeyRef& {
        return state.keys[state.key_order[group->begin + i]];
    };
    // The first phase of every other command only reads. But that of a move between shards prepares the next
    // version of its value, and for that a list may get other nodes (list_writable) and a set another table
    // (SetVal::writable). A capture in the middle of that value would lose its place.
    if (state.phase == 1 &&
        !(state.kind == Kind::Mset || state.kind == Kind::Del || state.kind == Kind::Unlink ||
          (state.atomic_write && state.kind == Kind::Msetnx))) {
        if (!is_element_mover(state.kind)) return FlatStore::SnapshotWriteResult::Ready;
        return snapshot_prepare_keys(group->count, group->snapshot_waits, [&](uint32_t i) {
            return shard.store().snapshot_leave_value(op.arg(key(i).arg));
        });
    }
    return snapshot_prepare_keys(group->count, group->snapshot_waits, [&](uint32_t i) {
        return shard.store().snapshot_prepare_write(key(i).hash, op.arg(key(i).arg));
    });
}

[[gnu::noinline]] static bool check_dispatch_wait(Server& server, Shard& shard, const Task& task,
                                                  Op& op) {
    if (task.scatter && task.scatter->check_dispatch) {
        ScatterState& state = *task.scatter;
        // TEST HOOK (DEBUG ATOMIC-OFF-HOP-DELAY): the lead owner publishes its mutation wave while
        // every other participating owner parks here. Returning true feeds the task back through
        // atomic_deferred_, so the executor remains available to run the readers that observe the
        // deliberately widened physical tear. The state word is zero unless prepare classified a
        // non-atomic cross-owner mutation; GET/SET and read/probe waves never reach this branch.
        if (__builtin_expect(state.debug_hop_deadline != 0, false) &&
            xshard_owner_mutation_phase(state, op)) {
            // Direct RENAME's source needs every ARRIVE before it may install.
            // The held destination must participate in ARRIVE before parking,
            // otherwise the source-complete witness can never become true.
            if (state.atomic_direct && !txn_group_arrive(state, shard, op)) return true;
            if (server.worker_of_shard(shard.id()) != state.debug_hop_lead_owner &&
                debug_hop_pending(state))
                return true;
        }
        // TEST HOOK (DEBUG ATOMIC-CONDITIONAL-DEFER): park, do not stall, the atomic-OFF
        // destination check. Both contenders' destination tasks then reach this deferred queue
        // before either newly posted phase-two task can install its result.
        if (__builtin_expect(state.debug_conditional_deadline != 0, false) && state.phase == 1 &&
            task.shard == state.keys[1].shard && now_ns() < state.debug_conditional_deadline)
            return true;
        // TEST HOOK (DEBUG ATOMIC-FANOUT-DEFER): park every fragment but the lead one until the
        // deadline. A park, not a stall -- the owner returns to its queue, so the transaction this
        // widened window exists to race is free to execute and publish its ticket in the middle of
        // the read. Off, this is one load of an arena word the task already touched.
        if (__builtin_expect(state.debug_fanout_deadline != 0, false) &&
            shard.id() != state.debug_fanout_lead && now_ns() < state.debug_fanout_deadline)
            return true;
        // TEST HOOK (DEBUG SCRIPT-STAGE-DEFER): same shape for the cross-owner script GATHER wave.
        // The coordinator's own shard reads immediately; every other declared key's owner is parked
        // until the deadline, which is the interval a competing plain write has to land in.
        if (__builtin_expect(state.debug_script_defer_deadline != 0, false) &&
            state.script_phase == ScriptPhase::Read &&
            shard.id() != state.script_coordinator_shard &&
            now_ns() < state.debug_script_defer_deadline)
            return true;
        if (state.atomic_direct) {
            if (!txn_group_arrive(state, shard, op)) return true;
            if (state.direct_ready.load(std::memory_order_acquire) == 0 ||
                __builtin_expect(state.debug_direct_defer != 0, false)) {
                ShardGroup* group = group_for(state, shard.id());
                bool source_group = false;
                for (uint32_t i = 0; group && i < group->count; i++)
                    source_group |= state.key_order[group->begin + i] == 0;
                if (!source_group) {
                    // The hook only lengthens an existing park; it never invents one, and it never
                    // touches the source hop, so the group still completes on its own.
                    if (state.debug_direct_defer)
                        state.debug_direct_defer--;
                    else
                        step_wait_known = true;  // the source hop
                    return true;
                }
            }
        }
    }
    if (!op.atomic_hazard()) return false;
    const uint64_t origin_conn_id = task.client->id();
    if (task.scatter) {
        ScatterState& state = *task.scatter;
        FlatStore& store = shard.store();
        if (!store.atomic_has_records()) return false;
        ShardGroup* group = group_for(state, shard.id());
        if (sort_deref_gathering(state)) {
            if (!group) return false;
            SortDerefState& sort = *state.sort_deref;
            return step_wait_known = store.atomic_group_has_own_undecided(
                       &state, group->count, origin_conn_id, group->membership,
                       [&](uint32_t i) -> const SortDerefRequest& {
                           return sort.requests[sort.key_order[group->begin + i]];
                       },
                       sort_deref_key);
        }
        // KEYS/DBSIZE/all-shards commands have a zero-key group for every shard: logically they
        // touch the whole owner, so any own undecided node is their precise program-order hazard.
        if (!group || state.key_count == 0)
            return step_wait_known = store.atomic_has_any_own_undecided(origin_conn_id, &state);
        return step_wait_known = store.atomic_group_has_own_undecided(
                   &state, group->count, origin_conn_id, group->membership,
                   [&](uint32_t i) -> const KeyRef& {
                       return state.keys[state.key_order[group->begin + i]];
                   },
                   [&](const KeyRef& key) { return op.arg(key.arg); });
    }

    // An undecided group of its own connection comes first: a command that such a group holds up must not
    // ask the line of its keys, where it would leave a mark (txn_writer_episode, rule 1).
    FlatStore& store = shard.store();
    if (store.atomic_has_records()) {
        bool own_undecided = false;
        auto check_own = [&](uint64_t hash, Slice key) {
            own_undecided |= store.atomic_has_own_undecided(hash, key, origin_conn_id);
        };
        if (op.local_xshard())
            for_each_touched_key(op, check_own);
        else
            check_own(op.hash, op_routed_key(op));
        if (own_undecided) return step_wait_known = true;
    }
    // multi_plain_write_ready marks a blocked reservation on the first pass.
    // Keep its retry off xshard_retries_: that queue stops incoming waves,
    // including the unit's next wave that releases this writer.
    if ((op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) && shard.has_watches() &&
        !multi_plain_write_probe(shard, op))
        return step_wait_known = true;  // the decision of the unit that holds the key

    // Committed entries never park a localfast write. xshard_plain_prepare() materializes one
    // direct plain version for each surviving touched key and the original same-owner handler
    // mutates those versions inline. Only an own undecided predecessor above is a true hazard.
    return false;
}

bool xshard_task_should_defer(Server& server, Shard& shard, const Task& task, Op& op) {
    step_wait_known = false;
    // A tagged MULTI carries MultiExecState. Its predecessors are checked by
    // has_parked_predecessor and its own undecided writes by the transaction engine.
    if (!task.client || multi_task_tagged(task)) return false;
    // All deadline setters and direct RENAME arm check_dispatch before publication.
    // The connection hazard is independent and still checked on every ordinary task.
    if (!(task.scatter && task.scatter->check_dispatch) && !op.atomic_hazard()) return false;
    return check_dispatch_wait(server, shard, task, op);
}

namespace {

template <typename Fn>
bool for_each_task_key(const Task& task, Op& op, int32_t shard_id, Fn&& fn) {
    // A tagged MULTI child carries a MultiExecState, not a ScatterState -- reading scatter fields
    // through that pointer is garbage. For program-order overlap a transaction fragment counts as
    // touching every key on ITS OWN shard (the zero-key whole-owner rule below, with the same
    // own-shard scoping that avoided the walker livelock): a younger fragment must defer behind
    // any parked older same-connection task there, and a parked fragment holds younger ones.
    // This blindness was the seed-19 EXISTS divergence: an EXEC child ran past its own
    // connection's older cross-shard DEL parked in atomic_deferred_ and read the pre-DEL world.
    if (multi_task_tagged(task)) return (task.shard >= 0 ? task.shard : op.shard) == shard_id;
    if (task.scatter) {
        ScatterState& state = *task.scatter;
        // WHOLE-OWNER COMMANDS NAME NO KEYS, AND THAT IS THE POINT. KEYS, exact DBSIZE and
        // FLUSHDB/FLUSHALL carry a zero-key ShardGroup for EVERY shard, so group_for() succeeds
        // and the old `!group` test below never produced the whole-owner answer for them. They
        // therefore reported "touches nothing", xshard_tasks_share_key() found no overlap, and
        // has_atomic_deferred_predecessor() let a younger walker run past an older
        // same-connection group still parked in atomic_deferred_ (a direct RENAME's destination
        // task waiting on direct_ready is the common case). The walker's bounded cursor then
        // swept the destination slot before the install landed and the key was silently absent
        // from a listing whose own RENAME had already answered +OK. A zero-key group logically
        // touches every key this owner holds, so it overlaps every other task on this shard.
        //
        // Scoped to THIS task's own shard on purpose. A whole-owner command carries a group for
        // every shard, so answering "touches everything" for a shard the parked task is not
        // executing on would make one parked walker hold every younger task on every other shard
        // its executor owns -- which livelocked the xshard differ at ~1/20 (a walker parked on an
        // undecided entry stalled the very groups whose completion would decide it).
        if (state.key_count == 0) return (task.shard >= 0 ? task.shard : op.shard) == shard_id;
        ShardGroup* group = group_for(state, shard_id);
        if (!group) return false;
        if (sort_deref_gathering(state)) {
            SortDerefState& sort = *state.sort_deref;
            for (uint32_t i = 0; i < group->count; i++) {
                const SortDerefRequest& request = sort.requests[sort.key_order[group->begin + i]];
                fn(request.hash, sort_deref_key(request));
            }
            return false;
        }
        for (uint32_t i = 0; i < group->count; i++) {
            const uint32_t pos = state.key_order[group->begin + i];
            const KeyRef& key = state.keys[pos];
            fn(key.hash, op.arg(key.arg));
        }
        return false;
    }
    if (op.local_xshard()) {
        for_each_touched_key(op, std::forward<Fn>(fn));
    } else {
        fn(op.hash, op_routed_key(op));
    }
    return false;
}

}  // namespace

bool xshard_task_is_whole_owner(const Task& task) {
    return task.scatter != nullptr && !multi_task_tagged(task) && task.scatter->key_count == 0;
}

bool xshard_drain_progress(const Task& task) {
    // The queued fragment pins its state. Check the ROB marker before reading
    // through scatter, which also transports tagged MULTI and blocking tasks.
    if (!task.scatter || !task.client || task.op_id == UINT64_MAX || multi_task_tagged(task))
        return false;
    const Op& op = task.client->rob().at(task.op_id);
    // A top-level fragment can release a snapshot or complete a reply.
    // Charge actual service at the batch boundary, including script waves.
    return op.scatter_state() == task.scatter && !task.scatter->multi_child && op.spec;
}

namespace {

uint64_t tripwire_scatter_slot(const ScatterState& state, const Shard& shard, uint32_t pos) {
    return (static_cast<uint64_t>(state.phase) << 56) |
           (static_cast<uint64_t>(static_cast<uint32_t>(shard.id())) << 32) | pos;
}

bool tripwire_scatter_read_phase(const ScatterState& state) {
    if (!state.key_count || state.runtime_loading || state.kind == Kind::Script) return false;
    if (state.atomic_write || (state.atomic_pop && !state.multi_child)) return false;
    if ((state.atomic_apply || state.two_hop) && state.phase == 2) return false;
    return !sort_deref_gathering(state);
}

}  // namespace

void xshard_tripwire_fragment_begin(const Task& task, Shard& shard, Op& op) {
    if (!atomic_tripwire_enabled() || !task.scatter || multi_task_tagged(task)) return;
    ScatterState& state = *task.scatter;
    if (!tripwire_scatter_read_phase(state)) return;
    ShardGroup* group = group_for(state, shard.id());
    if (!group) return;
    const uint64_t cut = state.snapshot;
    for (uint32_t i = 0; i < group->count; i++) {
        const uint32_t pos = state.key_order[group->begin + i];
        const KeyRef& key = state.keys[pos];
        const Slice bytes = op.arg(key.arg);
        atomic_tripwire_plain_begin(&state, &state, tripwire_scatter_slot(state, shard, pos),
                                    key.hash, cut,
                                    shard.store().atomic_tripwire_ticket(key.hash, bytes),
                                    shard.store().atomic_key_reserved(key.hash, bytes));
    }
}

void xshard_tripwire_fragment_execute(const Task& task, Shard& shard, Op& op, bool plain_path,
                                      uint64_t cut) {
    if (!atomic_tripwire_enabled() || !task.scatter || multi_task_tagged(task)) return;
    ScatterState& state = *task.scatter;
    if (!tripwire_scatter_read_phase(state)) return;
    ShardGroup* group = group_for(state, shard.id());
    if (!group) return;
    for (uint32_t i = 0; i < group->count; i++) {
        const uint32_t pos = state.key_order[group->begin + i];
        const KeyRef& key = state.keys[pos];
        const Slice bytes = op.arg(key.arg);
        atomic_tripwire_plain_execution(
            &state, &state, tripwire_scatter_slot(state, shard, pos), key.hash, cut,
            shard.store().atomic_tripwire_ticket(key.hash, bytes),
            shard.store().atomic_key_reserved(key.hash, bytes), plain_path);
    }
}

bool xshard_tasks_share_key(const Task& older, Op& older_op, const Task& younger, Op& younger_op,
                            int32_t shard_id) {
    if (!older.client || older.client != younger.client || older.op_id >= younger.op_id)
        return false;
    bool overlap = false;
    const bool older_all =
        for_each_task_key(older, older_op, shard_id, [&](uint64_t older_hash, Slice older_key) {
            const bool younger_all = for_each_task_key(
                younger, younger_op, shard_id, [&](uint64_t younger_hash, Slice younger_key) {
                    overlap |= older_hash == younger_hash && older_key == younger_key;
                });
            overlap |= younger_all;
        });
    return overlap || older_all;
}

// The cut this command reads at. IO pinned it in the connection's program order (Op::read_cut_lo);
// `now` is a sequence value this owner has already loaded, which is all the widening needs. An
// unstamped op -- a write, or any op parsed while the engine had no atomic tracking at all -- keeps
// the newest world, exactly as before.
// A read that comes while nothing of its connection is under way keeps no version (IoLoop::plain_hold_begin).
// By the time it runs, the one that it could see at its stamp can have gone (FlatStore::atomic_cleaned).
[[gnu::always_inline]] inline uint64_t plain_read_cut(Server& server, const FlatStore& store,
                                                      const Op& op, uint64_t now) {
#if TOMO_STRICT_BUILD && !defined(TOMO_STRICT3_READ_PUBLICATION_CUT)
    (void)server;
    (void)store;
    (void)op;
    return now;
#else
    if (!op.has_read_cut()) return now;
    const uint64_t cut = std::max(op.read_cut(now), store.atomic_cleaned());
    if (cut != now) server.note_atomic_read_cut_held();
    return cut;
#endif
}

bool xshard_plain_prepare(Server& server, Shard& shard, Op& op, uint64_t origin_conn_id,
                          PlainForeignReadScope& foreign_scope) {
    FlatStore& store = shard.store();
    const bool scoped_foreign_write =
        store.read_local_enabled() &&
        (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) &&
        (op.local_xshard() || (op.spec->flags & CmdFlags::ScriptRoute));
    if (scoped_foreign_write) {
        bool allocation_failed = false;
        const bool enumerated = for_each_touched_key(op, [&](uint64_t hash, Slice key) {
            if (allocation_failed) return;
            try {
                foreign_scope.keys.push_back({hash, key});
            } catch (const std::bad_alloc&) {
                allocation_failed = true;
            }
        });
        foreign_scope.active = true;
        if (!enumerated || allocation_failed) {
            // Optional safety metadata must never make an otherwise-valid write fail. A write whose
            // complete key set cannot be retained runs under the fixed-size shard poison instead;
            // if MVCC records below independently require exact keys, their established preparation
            // may still reject the handler for its own parse/allocation failure.
            foreign_scope.keys.clear();
            foreign_scope.poisoned = true;
            store.foreign_read_unenumerable_open();
            // The shared route parsers install their precise syntax/OOM reply before returning
            // false. Do not run the handler a second time over that reply. A failure only in this
            // optional retained vector has no reply and safely continues under the poison.
            if (!enumerated) return false;
        } else {
            store.foreign_read_scope_open_span(
                static_cast<uint32_t>(foreign_scope.keys.size()),
                [&](uint32_t index) { return foreign_scope.keys[index].hash; });
        }
    }
    if (!store.atomic_has_records()) return true;
    const uint32_t read_stall = server.debug_atomic_read_delay();
    if (__builtin_expect(read_stall != 0, false) &&
        !(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)))
        Server::debug_stall_us(read_stall);
#if !TOMO_STRICT_BUILD
    // No version here, only keys that somebody wants versions of: nothing to clean up or to read,
    // and a write to any other key goes on as always.
    if (!store.atomic_pending_entries() && !op.local_xshard() &&
        !store.atomic_needs_version(op.hash, op_routed_key(op)))
        return true;
#endif
    const uint64_t cleanup_cutoff = server.atomic_snapshot();
    const uint64_t floor = server.atomic_read_floor();
#if TOMO_STRICT_BUILD
    store.strict_forget_seen(
        cleanup_cutoff);  // a unit that can be seen by now holds this write to nothing
#endif
    if (op.local_xshard()) {
        struct RecordedKey {
            uint64_t hash;
            Slice key;
            bool written = true;
            bool versioned = true;  // or it is here because another key of the command is
        };
        std::vector<RecordedKey> recorded;
        // The first pass finds versioned keys. The second extends that same
        // ordered list to the rest of a write. Both must use the same index.
        std::optional<std::unordered_multimap<uint64_t, size_t>> positions;
        const auto locate = [&](uint64_t hash, Slice key) -> RecordedKey* {
            if (!positions && recorded.size() < AtomicKeyIndex::kInline) {
                for (auto& prior : recorded)
                    if (prior.hash == hash && prior.key == key) return &prior;
                return nullptr;
            }
            if (!positions) {
                positions.emplace();
                for (size_t i = 0; i < recorded.size(); ++i)
                    positions->emplace(recorded[i].hash, i);
            }
            const auto [first, last] = positions->equal_range(hash);
            for (auto it = first; it != last; ++it)
                if (recorded[it->second].key == key) return &recorded[it->second];
            return nullptr;
        };
        const auto remember = [&](uint64_t hash, Slice key, bool versioned = true) {
            if (locate(hash, key)) return;
            if (positions) positions->emplace(hash, recorded.size());
            recorded.push_back({hash, key, true, versioned});
        };
        bool allocation_failed = false;
        const auto inspect_key = [&](uint64_t hash, Slice key) {
            if (allocation_failed) return;
            if (!store.atomic_needs_version(hash, key)) return;
            if (!store.atomic_has_record(hash, key) &&
                (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))) {
                if (store.atomic_has_script_pin(hash, key)) server.note_script_forced_write();
            }
            try {
                remember(hash, key);
            } catch (const std::bad_alloc&) {
                allocation_failed = true;
            }
        };
        bool enumerated = true;
        if (foreign_scope.active && !foreign_scope.poisoned) {
            store.atomic_promote_keys(static_cast<uint32_t>(foreign_scope.keys.size()), floor,
                                      cleanup_cutoff, [&](uint32_t index) {
                                          const PlainForeignReadScope::Key& key =
                                              foreign_scope.keys[index];
                                          return std::pair<uint64_t, Slice>{key.hash, key.key};
                                      });
            for (const PlainForeignReadScope::Key& key : foreign_scope.keys)
                inspect_key(key.hash, key.key);
        } else {
            enumerated = with_touched_keys(op, [&](uint32_t count, auto&& key_at) {
                store.atomic_promote_keys(count, floor, cleanup_cutoff, key_at);
                for (uint32_t i = 0; i < count; i++) {
                    const auto [hash, key] = key_at(i);
                    inspect_key(hash, key);
                }
            });
        }
        if (!enumerated) return false;
        if (allocation_failed) {
            set_oom(op);
            return false;
        }
        if (recorded.empty()) return true;
#if TOMO_STRICT_BUILD
        // The keys of a read are looked at in one step here, and one cut makes that one moment. It has to
        // cover what the connection has written itself or found, because it finds that at any cut
        // (order::resolved_above).
        const auto cover_own = [&](uint64_t cut) {
            const uint64_t shown = cut;
            if (recorded.size() > 1)
                for (const RecordedKey& item : recorded)
                    cut = std::max(cut, store.atomic_newest_seen(item.hash, item.key,
                                                                 origin_conn_id, shown));
            server.atomic_commit_reach(cut);
            return cut;
        };
#endif

        if (!(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))
#if TOMO_STRICT_BUILD
            || !std::strcmp(op.spec->name, "PFCOUNT")
#endif
        ) {
            uint64_t cut = plain_read_cut(server, store, op, cleanup_cutoff);
#if TOMO_STRICT_BUILD
            cut = cover_own(cut);
#else
            // As for a read of one key (below): EVAL_RO with one key comes here. A read of several has
            // waited for whoever looked at one of them, and its cut covers that already.
            for (const RecordedKey& item : recorded)
                cut = std::max(cut, store.atomic_look(origin_conn_id, item.hash));
            server.atomic_commit_reach(cut);
#endif
            store.atomic_set_read_context(cut, origin_conn_id);
            return true;
        }
        {  // Complete history for every declared key in a recorded unit.
            // Read-only forms and no-writes metadata must not create history.
            if ((op.spec->flags & CmdFlags::ScriptRoute) &&
                !(function_is_fcall(op) ? function_metadata_write(op)
                                        : script_metadata_write(op))) {
                const uint64_t now = plain_read_cut(server, store, op, cleanup_cutoff);
                uint64_t cut = now;
#if TOMO_STRICT_BUILD
                cut = cover_own(cut);
#else
                // EVAL could write, so it has come without a cut. The one that it takes here covers
                // what its connection has made or found on these keys, and it is a look itself.
                for (const RecordedKey& item : recorded)
                    cut = std::max(
                        cut, store.atomic_newest_seen(item.hash, item.key, origin_conn_id, now));
                server.atomic_commit_reach(cut);
                for (const RecordedKey& item : recorded)
                    store.atomic_note_look(origin_conn_id, item.hash, cut,
                                           std::min(cleanup_cutoff, floor - 1));
#endif
                store.atomic_set_read_context(cut, origin_conn_id);
                return true;
            }
            // Only a nonempty existing version set triggers expansion. Enumerate again
            // here so an entirely in-place unit retains the existing discovery cost.
            const bool complete = for_each_touched_key(op, [&](uint64_t hash, Slice key) {
                if (allocation_failed) return;
                try {
                    remember(hash, key, false);
                } catch (const std::bad_alloc&) {
                    allocation_failed = true;
                }
            });
            if (!complete) return false;
            if (allocation_failed) {
                set_oom(op);
                return false;
            }
        }
        // What the command only reads (the sources of COPY, of a STORE command) decides with the others
        // whether there is history, and at which ticket. But it gets no new version: that would be a copy
        // of its whole value for nothing, and it would take the key out of the table that a save is
        // reading, which has been asked for the keys that are written (xshard_local_snapshot_prepare).
        // A script can write every key that it has declared.
        if (!(op.spec->flags & CmdFlags::ScriptRoute)) {
            Kind kind;
            XshardKeyPlan plan;
            if (classify(op, kind) && classify_keys(op, kind, plan)) {
                for (RecordedKey& item : recorded) item.written = false;
                for (uint32_t i = 0, count = key_count_for(plan, true); i < count; ++i) {
                    const Slice key = op.arg(key_arg_for(plan, i, true));
                    if (RecordedKey* item = locate(FlatStore::hash_key(key), key))
                        item->written = true;
                }
            }
        }
        const uint64_t snapshot = UINT64_MAX;

        struct PreparedLocal {
            RecordedKey key;
            void* entry = nullptr;
            KvObj* clone = nullptr;
            bool admitted = false;
        };
        std::vector<PreparedLocal> prepared;
        WorkError failure = WorkError::None;
        try {
            prepared.reserve(recorded.size());
        } catch (const std::bad_alloc&) {
            failure = WorkError::Oom;
        }
        store.atomic_set_read_context(snapshot, origin_conn_id);
        bool undecided = false;
        if (failure == WorkError::None)
            for (const RecordedKey& item : recorded) {
                if (item.written) cancel_applied_scripts(store, item.hash, item.key);
                undecided |= store.atomic_group_undecided(item.hash, item.key);
            }
        std::optional<NotifyHold> hold;  // as in begin_plain_version
        if (__builtin_expect(undecided, false) && (op.spec->flags & CmdFlags::NotifySelected) &&
            notify_any_interest())
            hold.emplace(shard, op);
        // A command over one key is a plain write to it, with the same rule (begin_plain_version).
        // Several keys keep one ticket for all: a reader below it sees none of them. A script
        // keeps its ticket too: its calls read every key of the shard at that one cut.
        if (failure == WorkError::None && recorded.size() == 1 &&
            !(op.spec->flags & CmdFlags::ScriptRoute)) {
            uint64_t newest = 0;
            if (store.atomic_writes_in_place(recorded[0].hash, recorded[0].key, newest)) {
                if (hold) hold->place(recorded[0].hash);
#if TOMO_STRICT_BUILD
                order::assert_install("in-place write");
                order::record_current(newest);
#endif
                store.atomic_set_read_context(newest, origin_conn_id);
                return true;
            }
        }
        uint64_t ticket = 0;
        if (__builtin_expect(undecided, false)) {
            ticket = draw_over_groups(server, store, [&](auto&& one) {
                for (const RecordedKey& item : recorded) one(item.hash, item.key);
            });
            store.atomic_set_read_context(ticket, origin_conn_id);
            for (const RecordedKey& item : recorded)
                if (hold && item.written) hold->place(item.hash);
        }
        hold.reset();
        uint64_t extra_history_keys = 0;
        for (const RecordedKey& item : recorded) {
            if (failure != WorkError::None) break;
            if (!item.written) continue;
            extra_history_keys += !item.versioned;
            PreparedLocal next{item};
            KvObj* visible = store.find(item.hash, item.key);
            if (visible) {
                ObjectImage image;
                if (!serialize_object(visible, image)) {
                    failure = WorkError::Oom;
                    break;
                }
                const SnapshotHookStatus loaded = load_object_image(
                    item.key, image, shard.type_limits(), next.clone, shard.store());
                if (loaded != SnapshotHookStatus::Ok || !next.clone) {
                    failure =
                        loaded == SnapshotHookStatus::Oom ? WorkError::Oom : WorkError::Corrupt;
                    break;
                }
            }
            if (!store.atomic_prepare_plain(item.key, item.hash, origin_conn_id, next.entry)) {
                if (next.clone) kvobj_free(next.clone);
                failure = WorkError::Oom;
                break;
            }
            try {
                prepared.push_back(next);
            } catch (const std::bad_alloc&) {
                store.atomic_discard_plain(next.entry);
                if (next.clone) kvobj_free(next.clone);
                failure = WorkError::Oom;
                break;
            }
        }
        FlatStore::SlotPromise promise(
            store, failure == WorkError::None ? static_cast<uint32_t>(prepared.size()) : 0);
        if (failure == WorkError::None && !promise) failure = WorkError::InsertFailed;
        for (PreparedLocal& item : prepared) {
            if (failure != WorkError::None) break;
            bool over_budget = false;
            if (!promise.admit(item.key.hash, item.key.key, item.clone, &over_budget)) {
                failure = over_budget ? WorkError::Maxmemory : WorkError::Oom;
                break;
            }
            item.admitted = true;
        }
        if (failure != WorkError::None) {
            for (PreparedLocal& item : prepared) {
                store.atomic_discard_plain(item.entry);
                if (item.admitted) store.atomic_unadmit(item.clone);
                if (item.clone) kvobj_free(item.clone);
            }
            store.atomic_clear_read_epoch();
            reply_work_error(op, failure);
            return false;
        }

        // The ticket is drawn once, before any physical install. No other task can enter this shard
        // until the handler finishes, so a snapshot that observes the ticket can only execute after
        // every key is installed; an older one resolves every recorded predecessor at the same cut.
        // Scripts (including FCALL) prepare their closed declared set here, before Lua.
        // Nested handlers must keep this view: drawing tickets inside Lua would split a cut.
        if (op.spec->flags & CmdFlags::ScriptRoute) ++t_script_unit_prepares;
        if (!ticket)
            ticket = draw_own(server, store, [&](auto&& one) {
                for (const RecordedKey& item : recorded) one(item.hash, item.key);
            });
        for (PreparedLocal& item : prepared) {
            const auto [hash, key] = std::pair(item.key.hash, item.key.key);
            const KvObj* const over =
                item.clone ? nullptr : store.atomic_state_before(hash, key);
            store.atomic_install_plain(hash, key, item.entry, item.clone, ticket);
            if (over)
                note_plain_replaced(
                    shard, op.spec->flags & CmdFlags::NotifySelected ? &op : nullptr, hash, key,
                    over);
        }
        store.atomic_set_read_context(ticket, origin_conn_id);  // as in begin_plain_version
#if TOMO_STRICT_BUILD
        // A command over several keys of one shard is a unit without claims.
        for (const RecordedKey& item : recorded)
            if (!item.written) shard.read_until_seen(false, item.hash, ticket, origin_conn_id);
#else
        for (const RecordedKey& item : recorded)
            if (!item.written && item.versioned)
                store.atomic_note_look(origin_conn_id, item.hash, ticket,
                                       std::min(cleanup_cutoff, floor - 1));
#endif
        if (extra_history_keys) {
            server.note_unit_history_keys(server.worker_of_shard(shard.id()), extra_history_keys);
        }
        return true;
    }
    // Two fixes meet here and both are needed: the routed key (MEMORY/OBJECT do not route by
    // argv[1]) and atomic_needs_version as the single decision point (a key reserved by a script
    // carries no record yet, so has_record would bail out and the write would take the untracked
    // physical path).
    const Slice routed = op_routed_key(op);
    store.atomic_promote_key(op.hash, routed, floor, cleanup_cutoff);
    if (!store.atomic_needs_version(op.hash, routed)) {
        return true;
    }
    if (!(op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite))
#if TOMO_STRICT_BUILD
        || !std::strcmp(op.spec->name, "PFCOUNT")
#endif
    ) {
        uint64_t cut = plain_read_cut(server, store, op, cleanup_cutoff);
#if !TOMO_STRICT_BUILD
        // An earlier command of this connection has looked at the key: never older than what it has found.
        if (const uint64_t look = store.atomic_look(origin_conn_id, op.hash);
            __builtin_expect(look > cut, false)) {
            server.atomic_commit_reach(look);  // whatever is shown here, everybody sees from now on
            cut = look;
        }
#endif
        store.atomic_set_read_context(cut, origin_conn_id);
        return true;
    }
    const uint64_t snapshot = UINT64_MAX;
    const WorkError result =
        begin_plain_version(server, shard, routed, op.hash, snapshot, origin_conn_id,
                            op.spec->flags & CmdFlags::NotifySelected ? &op : nullptr);
    if (result == WorkError::None) return true;
    reply_work_error(op, result);
    return false;
}

void xshard_plain_finish(Shard& shard, PlainForeignReadScope& foreign_scope) {
    shard.store().atomic_finish_plain();
    FlatStore& store = shard.store();
    if (!foreign_scope.active) return;
    if (foreign_scope.poisoned) {
        store.foreign_read_unenumerable_close();
    } else {
        store.foreign_read_scope_close_span(
            static_cast<uint32_t>(foreign_scope.keys.size()),
            [&](uint32_t index) { return foreign_scope.keys[index].hash; });
    }
    foreign_scope.active = false;
}

uint64_t xshard_script_unit_prepares() { return t_script_unit_prepares; }

uint64_t xshard_plain_stale_cuts() { return g_plain_stale_cuts.load(std::memory_order_relaxed); }

uint32_t xshard_close_decided(Shard& shard, uint32_t* budget) {
    auto& store = shard.store();
    const uint32_t closed =
        budget ? store.atomic_sweep_intents(*budget) : store.atomic_cleanup_unit_intents();
    if (Server* server = shard.server(); closed && server)
        server->note_txn(server->worker_of_shard(shard.id()), TxnCounter::IntentsLive,
                         uint64_t{0} - closed);
    return closed;
}

uint32_t xshard_cleanup_shard(Server& server, Shard& shard, uint32_t budget) {
    // Load the commit cutoff before the floor. Together with snapshot registration's
    // publish-then-confirm sequence and seq_cst ordering, a cleanup that missed a newly published
    // reader can never reclaim a version committed after that reader's chosen cut.
    const uint64_t cleanup_cutoff = server.atomic_snapshot();
    return xshard_cleanup_shard_at(shard, server.atomic_read_floor(), cleanup_cutoff, budget);
}

uint32_t xshard_cleanup_shard_at(Shard& shard, uint64_t floor, uint64_t cleanup_cutoff,
                                 uint32_t budget, uint32_t* remaining) {
    auto& store = shard.store();
#if TOMO_STRICT_BUILD
    store.strict_forget_seen(cleanup_cutoff);
#endif
    xshard_close_decided(shard, &budget);
    if (shard.server()) floor = shard.server()->cleanup_floor(shard.id(), floor);
    // Charge the examined prefix to the pass even if none could be
    // freed. Do not report a blocked scan as productive event-loop work.
    uint32_t visits = 0;
    const uint32_t work = store.atomic_sweep(floor, cleanup_cutoff, budget, &visits);
    if (remaining) *remaining = budget - std::min(budget, visits);
    // Finish the already-pending owner sweep before cleanup can make the next
    // command bypass the atomic-record path. No table retirement is active here.
    if (work) blocking_cleanup_published(shard);
    return work;
}

}  // namespace tomo
