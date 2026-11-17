// Owner-local transaction boundary and event-driven retry members, included inside ExLoopT
// by ex_loop.h in its executor translation units. No namespace or standalone TU is introduced.
// The chaining flag prevents recursive draining. Polling queues remain the liveness backstop
// for dependencies that provide no event; a boundary note must never block placed siblings.
//
// Contract: the current shard owner services boundary notes before starting a new transaction
// unit. It snapshots notes, removes markless Tasks from their indexes, then executes/forwards
// them without retaining stale Client/ROB references in an index. Only this owner clears notes;
// unconsumed watch/blind notes are restored on normal return. false means the notes reservation
// failed before state changed, or the boundary is still closed; only service_multi_chain acts
// on it. Later allocation failures propagate without restoring cleared notes or removed Tasks.
// Execution uses the ordinary retry and release-Done publication paths, in each connection's
// program order (txn_notes_program_order).
template <bool IofusedPrivateQueue>
__attribute__((noinline)) bool service_txn_boundary() {
    // Borrows this owner's recursion flag and restores its previous value on every exit,
    // including reserve failure. It owns no Tasks and publishes nothing to another thread.
    struct Guard {
        bool& flag;
        bool saved;
        explicit Guard(bool& value) : flag(value), saved(value) { flag = true; }
        ~Guard() { flag = saved; }
    } guard(multi_retries_.chaining);
    bool noted = multi_retries_.markless_count != 0;
    for (Shard* shard : self_->shards()) noted |= shard->txn_boundary_notes() != 0;
    const bool serves = srv_->blocking_waiters() != 0;
    if (!noted && !serves) return true;
    std::array<uint8_t, 256> pending{}, seen{};
    for (Shard* shard : self_->shards()) pending[shard->id()] = shard->txn_boundary_notes();
    std::vector<Task> notes;
    try {
        notes.reserve(multi_retries_.markless_count + atomic_deferred_.size());
        for (auto* head : {multi_retries_.fast_head, multi_retries_.rotation_head})
            for (auto* node = head; node;) {
                auto* next = node->next;
                if (node->markless) {
                    notes.push_back(node->task);
                    multi_retries_.unlink(*node);
                }
                node = next;
            }
        for (auto it = atomic_deferred_.begin(); it != atomic_deferred_.end();) {
            if (txn_task_markless(*it)) {
                notes.push_back(*it);
                it = atomic_deferred_.erase(it);
            } else
                ++it;
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    txn_notes_program_order(notes);
    // Only this owner clears notes. Every refusal below reinstates its bit.
    for (Shard* shard : self_->shards()) {
        if (pending[shard->id()] & Shard::TxnServeNote) shard->set_blocking_dirty();
        shard->clear_txn_boundary_notes();
    }
    if (serves) blocking_owner_cycle(*srv_, *self_, ring_, cached_now_ms_, true);
    for (const Task& task : notes) {
        const int32_t sid = task_shard(task);
        if (sid >= 0 && srv_->worker_of_shard(sid) == self_->id())
            seen[sid] |= multi_task_tagged(task) ? Shard::TxnWatchNote : Shard::TxnBlindNote;
        if (!execute_resumed<IofusedPrivateQueue>(task)) xshard_retries_.push_back(task);
    }
    // A note may have crossed a shard transfer before its task is forwarded.
    // Keep that boundary closed until the task reaches the new owner's queue.
    for (Shard* shard : self_->shards())
        shard->note_txn_boundary(pending[shard->id()] & ~seen[shard->id()] &
                                 (Shard::TxnWatchNote | Shard::TxnBlindNote));
    bool clear = multi_retries_.markless_count == 0;
    for (Shard* shard : self_->shards()) clear &= shard->txn_boundary_notes() == 0;
    for (const Task& task : atomic_deferred_) clear &= !txn_task_markless(task);
    return clear;
}

// SAME-CONNECTION PROGRAM ORDER for one boundary batch (hot8hang11). `notes` holds every markless
// Task in queue order, and none of them is in a parked index while the batch runs. Queue order is
// not program order: atomic_deferred_ appends a re-parked head behind younger tasks of its own
// connection. Run in that order, a younger bare atomic group part finds no parked predecessor
// (has_parked_predecessor cannot see an older part waiting in this batch) and installs on a key
// ahead of its connection's older part; the age-blind own-undecided check then makes the two groups
// wait for each other's undecided record forever. Same-connection program order is the only
// ordering dependency between these Tasks (FlatStore::atomic_has_own_undecided), so the batch runs
// grouped by connection, oldest op first; one group's shard parts (equal op ids) need no order.
// In place, no allocation, cannot throw; an already ordered batch costs one linear pass.
static void txn_notes_program_order(std::vector<Task>& notes) {
    const auto before = [](const Task& a, const Task& b) {
        const auto ca = reinterpret_cast<uintptr_t>(a.client);
        const auto cb = reinterpret_cast<uintptr_t>(b.client);
        return ca != cb ? ca < cb : a.op_id < b.op_id;
    };
    if (!std::is_sorted(notes.begin(), notes.end(), before))
        std::sort(notes.begin(), notes.end(), before);
}

// Contract: the owner drains its event-ready transaction queue without recursion. A new unit
// first closes boundary notes; a placed continuation may finish without that wait. The queue
// transfers each popped Task to execute_resumed, which owns subsequent deferral/completion.
// A closed boundary leaves ready work queued. Returns the number attempted, not replies sent.
template <bool IofusedPrivateQueue = false>
__attribute__((noinline)) uint32_t service_multi_chain() {
    if (multi_retries_.chaining || !multi_retries_.ready_head) return 0;
    multi_retries_.chaining = true;
    uint32_t work = 0;
    while (multi_retries_.ready_head) {
        // Close the boundary before a new unit. Already placed siblings must finish;
        // the note itself is never a wait target.
        if (!multi_task_continuation(multi_retries_.ready_head->task) &&
            !service_txn_boundary<IofusedPrivateQueue>())
            break;
        if (!multi_retries_.ready_head) break;
        if (!multi_exec_wait_ready(multi_retries_.ready_head->task, self_->id(), true)) {
            multi_retries_.clear_runnable(*multi_retries_.ready_head);
            continue;
        }
        const Task next = multi_retries_.pop_runnable();
        srv_->note_txn(self_->id(), TxnCounter::FastPolls);
        execute_resumed<IofusedPrivateQueue>(next);
        ++work;
    }
    multi_retries_.chaining = false;
    return work;
}
