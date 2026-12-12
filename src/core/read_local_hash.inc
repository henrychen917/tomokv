// ExLoopT members. A hash special captures only the immutable header and published
// view. No HashVal, compact tail or field-map byte is read on the parsing thread.
[[gnu::noinline]] PreparedLocalRead prepare_local_hash_read(Op& op) {
    auto& store = srv_->shard(op.shard).store();
    store.read_local_prefetch(op.hash);
    const auto capture = store.read_local_prefetch_capture(op.hash, op.key());
    read_local_clear_reply(op);
    if (capture.result == FlatStore::ReadLocalProbeResult::AtomicPending)
        return {ReadLocalFallbackReason::AtomicPending};
    if (capture.result == FlatStore::ReadLocalProbeResult::Missing) {
        if (read_local_keymiss_notify_armed())
            return {ReadLocalFallbackReason::ContextKeymissNotify};
        if (store.read_local_validate(capture.state)) {
            read_local_hash_reply(op, nullptr);
            return {ReadLocalFallbackReason::None, 0, 1};
        }
    } else if (capture.result != FlatStore::ReadLocalProbeResult::Churn) {
        const KvObj* object = capture.object;
        if (!object || !capture.slot) std::abort();
        if (!object->is_type(Type::Hash)) return {ReadLocalFallbackReason::Typed};
        const uint8_t flags = object->read_local_flags();
        if (flags & KvObjFlags::HasTtl) {
            const int64_t deadline = object->read_local_expire_at_ms(flags);
            if (deadline >= 0 && deadline < cached_now_ms_)
                return {ReadLocalFallbackReason::Expired};
        }
        const HashReadView* view = store.hash_view_acquire(op.hash);
        if (!view || view->source != object || view->key_hash != op.hash)
            return {ReadLocalFallbackReason::HashView};
        read_local_hash_reply(op, view);
        if (!view->used.load(std::memory_order_relaxed))
            view->used.store(1, std::memory_order_relaxed);
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if (test_local_read_copied_) test_local_read_copied_();
#endif
        if (store.read_local_validate(capture.state)) {
            if (__builtin_expect(maxmemory_enabled_, false))
                note_local_read_access(op, object, flags);
            return {ReadLocalFallbackReason::None, 1, 0};
        }
    }
    read_local_clear_reply(op);
    if (store.foreign_read_key_unsafe(op.hash)) return {ReadLocalFallbackReason::AtomicPending};
    return {ReadLocalFallbackReason::SeqChurn};
}

// Called only through the existing special-demand edge, and only for the
// prefix that complete_local_prefix will publish. Correct the special accumulator
// here so GET keeps its old demand ternary and aggregate counter stores, with no
// extra branch or per-GET counter operation in the completion loop.
[[gnu::noinline]] uint32_t read_local_special_prefix_demand(Op& op, uint32_t& prefix_mget_hits) {
    if (read_local_mget(op)) return std::min<uint32_t>(op.argc() - 1, srv_->nshards());
    --prefix_mget_hits;
    self_->read_local_hash_stats().hits.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

// Keep the special-kind test outside prepare_local_read's ordinary GET body.
[[gnu::noinline]] PreparedLocalRead prepare_captured_local_special(Op& op) {
    if (read_local_mget(op)) return prepare_captured_local_mget(op);
    return prepare_local_hash_read(op);
}
