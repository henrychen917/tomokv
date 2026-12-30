// Owner-only generation tracking. live_ includes both generations so that
// admission never promises a physically occupied slot. Retiring words keep
// their original probe chains. A replacement probes past the old word.
uint32_t retired_slots() const {
    uint32_t count;
    std::memcpy(&count, reader_owner_gap_ + 12, sizeof(count));
    return count;
}
void set_retired_slots(uint32_t count) {
    std::memcpy(reader_owner_gap_ + 12, &count, sizeof(count));
}
FlushIndex& flush_index(int t) const { return storesize_state()->index[t]; }
// `next` belongs to a table of `cap` slots that becomes the current one; the current becomes the
// source of a migration.
void install_flush_index(FlushIndex& next, uint32_t cap) {
    if constexpr (!kSingleDatabase) index_tables(cap, false);
    auto* index = storesize_state()->index;
    index[1] = std::move(index[0]);
    index[0] = std::move(next);
    next = {};
}
// The source of a migration is empty and goes.
void release_source_index() {
    flush_index(1) = {};
    if constexpr (!kSingleDatabase)
        if (storesize_state()->index_partial) index_source_gone();
}
bool slot_hidden(int t, uint32_t slot, const KvObj* object) const {
    return __builtin_expect(retired_slots() != 0, false) &&
           flush_index(t).hidden(slot, object->key_namespace());
}
KvObj* visible_ptr(int t, uint32_t slot, uint64_t word) const {
    auto* object = ptr_of(word);
    return object && slot_hidden(t, slot, object) ? nullptr : object;
}
KvObj* snapshot_ptr(uint32_t slot, uint64_t word) const {
    return !retired_slots() || storesize_state()->frozen_before_flush
               ? ptr_of(word) : visible_ptr(1, slot, word);
}
uint32_t reclaimable_slots() const {
    // A capture which predates the cut still owns its frozen source.
    return snapshot_active_ && retired_slots() && storesize_state()->frozen_before_flush
               ? retired_slots() - flush_index(1).remaining : retired_slots();
}
void clear_flush_index() {
    if (copying()) drop_copy();
    for (int t = 0; t < 2; ++t)
        if (tab_[t]) flush_index(t).clear();
    if (retired_slots() && read_local_enabled_) foreign_read_poison_close();
    set_retired_slots(0);
}
bool move_source_slot(KvObj* object) {
    const uint64_t hash = hash_key(object->key());
    const bool old = slot_hidden(1, rehash_pos_, object);
    if (!old) {
        if (!insert_into(0, hash, object, false)) return false;
    } else {
        // A newer value with this name can already be in the destination.
        // Move the old word without performing an exchange.
        uint32_t i = slot_start(0, hash);
        while (ptr_of(tab_[0][i])) i = (i + 1) & mask_[0];
        if (tab_[0][i]) --tombs_[0];
        flush_index(0).attach(i, object->key_namespace(), true);
        const auto word = make_word(tag_of(hash), object);
        if (read_local_enabled_) read_local_slot_store(&tab_[0][i], word);
        else tab_[0][i] = word;
        ++live_[0];
    }
    flush_index(1).unlink(rehash_pos_, object->key_namespace(), old);
    return true;
}
void begin_flush(int ns, bool sync);
void preserve_post(uint64_t hash, Slice key, uint64_t& work);
void retire_flush_object(KvObj* object);
KvObj* next_detached(int& t, uint32_t& slot);
bool reclaim_slot();
