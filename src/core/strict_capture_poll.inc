// ExLoop members: the reads that wait for a cut, by chain. tests/v13_s1_strict.cc compiles this file by
// itself.
// Both polling paths enter with strict_servicing_ set. Never retain a pointer
// into entries or chains across dispatch, which can grow both vectors.
void strict_capture_poll() {
    auto& st = *strict_state_;
    // Reuse the two owner-private poll vectors. strict_servicing_ bars recursive polls.
    // Entries on the free list also retain their current generation. Reuse increments
    // it before insertion, including when a task immediately parks for a second time.
    auto& generations = st.repoll;
    auto& turn = st.repoll_next;
    {
        TOMO_STRICT_ALLOC_SCOPE();
        generations.resize(st.entries.size());
        for (size_t i = 0; i < generations.size(); ++i)
            generations[i] = st.entries[i].generation;
        turn.clear();
        for (uint32_t c = st.first; c != kStrictNone; c = st.chains[c].next)
            turn.push_back(c);
    }
}

// The batched poll: every chain's runnable prefix rides exec_batch, the pass's batched
// dispatch path. Both frontiers predate the first flush. An entry can be inserted
// ahead of a captured successor or reuse an index that flush just released.
template <bool IofusedPrivateQueue = false>
uint32_t strict_poll_batched(uint64_t& now, uint64_t& polls) {
    static_assert(std::is_trivially_copyable_v<Task> && std::is_trivially_destructible_v<Task>);
    alignas(Task) std::byte storage[sizeof(Task) * kExecBatch];
    auto& batch = *reinterpret_cast<Task(*)[kExecBatch]>(storage);
    auto& st = *strict_state_;
    const bool holds = srv_->strict_iop().holds_armed();
    uint32_t n = 0, work = 0;
    auto flush = [&] {
        if (!n) return;
        const uint32_t ran = n;
        n = 0;
        exec_batch<IofusedPrivateQueue>(batch, ran);
        work += ran;
    };
    strict_capture_poll();
    const auto& generations = st.repoll;
    auto& turn = st.repoll_next;
    while (!turn.empty()) {
        size_t keep = 0;
        for (const uint32_t c : turn) {
            uint32_t cap = n;
            // No dispatch occurs between checking the prefix and unlinking it. With
            // DEBUG holds the predicate can skip entries, so check the entire chain.
            bool fresh = false;
            for (uint32_t e = st.chains[c].head; e != kStrictNone; e = st.entries[e].next) {
                if (e >= generations.size() || st.entries[e].generation != generations[e]) {
                    fresh = true;
                    break;
                }
                if (cap < kExecBatch) ++cap;
                if (!holds && cap == kExecBatch) break;
            }
            if (holds && fresh) continue;
            if (cap == n || !strict_take_runnable(c, batch, n, cap, now, polls, holds)) continue;
            if (st.chains[c].size) turn[keep++] = c;
            else {
                TOMO_STRICT_ALLOC_SCOPE();
                strict_chain_close(c);
            }
            if (n == kExecBatch) flush();
        }
        turn.resize(keep);
        flush();
    }
    return work;
}
// While a snapshot is in progress, released tasks honour the freeze and pre-image capture
// through the snapshot scheduler, one at a time (R7).
template <bool IofusedPrivateQueue = false>
uint32_t strict_poll_snapshot(uint64_t& now, uint64_t& polls) {
    auto& st = *strict_state_;
    const bool holds = srv_->strict_iop().holds_armed();
    uint32_t work = 0;
    strict_capture_poll();
    for (const uint32_t c : st.repoll_next) {
        for (uint32_t e = st.chains[c].head; e != kStrictNone;) {
            // Re-read the head after dispatch for R6 and predecessor progress.
            // A repark (even in the released slot) ends this prefix.
            if (e >= st.repoll.size() || st.entries[e].generation != st.repoll[e]) break;
            ++polls;
#ifdef TOMO_CORE_CONCURRENCY_TEST
            ++st.probes;
#endif
#ifdef TOMO_STRICT5POLL_NC_EARLY_RELEASE
            const bool waits = false;  // negative-control (see strict_take_runnable)
#else
            const bool waits = strict_entry_waits(e, nullptr);
#endif
            if (waits) {
                if (!holds) break;
                e = st.entries[e].next;
                continue;
            }
            const Task task = strict_release(e, now);
            execute_or_retry<IofusedPrivateQueue>(task, true, false);
            ++work;
            e = st.chains[c].head;  // execution may have deferred again: start from the head
        }
        if (!st.chains[c].size) {
            TOMO_STRICT_ALLOC_SCOPE();
            strict_chain_close(c);
        }
    }
    return work;
}
