// ExLoop members. A hash special captures only the immutable header and published
// view. No HashVal, compact tail or field-map byte is read on the parsing thread.
template<bool Prefix = false>
[[gnu::noinline]] PreparedLocalRead prepare_local_hash_read(Op& op) {
    auto& store = srv_->shard(op.shard).store();
    self_->require_read_local_capture();
    store.read_local_prefetch(op.hash);
    const auto capture = store.read_local_prefetch_capture(op.hash, op.key());
    read_local_clear_reply(op);
    if (capture.result == FlatStore::ReadLocalProbeResult::AtomicPending)
        return decline_capture(op, CaptureReason::AtomicPending);
    if (capture.result == FlatStore::ReadLocalProbeResult::Missing) {
        if (read_local_keymiss_notify_armed())
            return decline_capture(op, CaptureReason::ContextKeymissNotify);
        read_local_hash_reply(op, nullptr);
        const auto check = validate_point(store, op.hash, capture);
        if (check == CaptureCheck::Safe) return accept_capture(op, 0, 1, Prefix);
        return decline_capture(op, capture_failure(check, CaptureReason::SeqChurn));
    } else if (capture.result != FlatStore::ReadLocalProbeResult::Churn) {
        const KvObj* object = capture.object;
        if (!object || !capture.slot) std::abort();
        if (!object->is_type(Type::Hash)) return decline_capture(op, CaptureReason::Typed);
        const uint8_t flags = object->read_local_flags();
        if (flags & KvObjFlags::HasTtl) {
            const int64_t deadline = object->read_local_expire_at_ms(flags);
            if (deadline >= 0 && deadline < cached_now_ms_)
                return decline_capture(op, CaptureReason::Expired);
        }
        self_->require_read_local_capture();
        const HashReadView* view = store.hash_view_acquire(op.hash);
        if (!view || view->source != object || view->key_hash != op.hash || !read_local_hash_fits(op, *view))
            return decline_capture(op, CaptureReason::HashView);
        read_local_hash_reply(op, view);
#ifdef TOMO_CORE_CONCURRENCY_TEST
        if (test_local_read_copied_) test_local_read_copied_();
#endif
        const auto check = validate_point(store, op.hash, capture);
        if (check != CaptureCheck::Safe)
            return decline_capture(op, capture_failure(check, CaptureReason::SeqChurn));
        // HSET can replace the view even when the source header survives.
        // Its address cannot be reused within this scope.
        self_->require_read_local_capture();
        if (store.hash_view_acquire(op.hash) != view)
            return decline_capture(op, CaptureReason::HashView);
        view->note_used();
        if (__builtin_expect(maxmemory_enabled_, false) &&
            !stage_access(op, store, op.hash, op.key(), object))
            return decline_capture(op, CaptureReason::ContextRoute);
        return accept_capture(op, 1, 0, Prefix);
    }
    return decline_capture(op, CaptureReason::SeqChurn);
}

// Keep the special-kind test outside prepare_local_read's ordinary GET body.
template<bool Prefix = false>
[[gnu::noinline]] PreparedLocalRead prepare_captured_local_special(Op& op) {
    if (!read_local_mget(op)) return prepare_local_hash_read<Prefix>(op);
    return prepare_captured_local_mget<Prefix>(op);
}
