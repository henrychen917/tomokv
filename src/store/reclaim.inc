// One outstanding row per unlinked object. Each Progress creates the
// next debit, including the final free, and returns its share of the
// object's charge. Count the physical work here:
// live cardinality misses dead set slots, saved versions and stream PELs.
inline uint32_t FlatStore::reclaim_batch(uint32_t limit, uint32_t& charged) {
    auto advance = [](KvObj* object, CompactValue* value) -> ReclaimResult {
        switch (static_cast<Type>(object->type)) {
        case Type::Hash:
            return static_cast<HashVal*>(value)->reclaim_one();
        case Type::Set: {
            auto* set = static_cast<SetVal*>(value);
            if (set->pinned && set->pinned.use_count() != 1)
                return set->pinned->can_release() ? ReclaimResult::Empty : ReclaimResult::Pinned;
            return set->members().reclaim_one();
        }
        case Type::List: {
            auto* list = static_cast<ListVal*>(value);
            // A reader that goes on in slices still walks the nodes (list_pins.h).
            if (list->pins) return ReclaimResult::Pinned;
            if (!list->head || !list->take_chain()) return ReclaimResult::Empty;
            auto* node = list->head;
            list->head = node->next;
            delete node;
            return ReclaimResult::Progress;
        }
        case Type::Zset:
            return static_cast<ZsetVal*>(value)->reclaim_one();
        case Type::Stream:
            return static_cast<StreamVal*>(value)->reclaim_one();
        default:
            std::abort();
        }
    };
    auto& state = *storesize_state();
    auto value = [](KvObj* o) { return static_cast<CompactValue*>(o->external_ptr()); };
    auto append = [&](KvObj* first, KvObj* last) {
        if (state.destroy_tail) value(state.destroy_tail)->retire_link(first);
        else state.destroy_head = first;
        state.destroy_tail = last;
    };
    // Keep pins charged but outside this rotation until the batch ends.
    KvObj *held = nullptr, *last = nullptr;
    uint32_t work = 0;
    bool slots = true;
    while (limit--) {
        auto* object = state.destroy_head;
        if (slots && (state.flush_post_count || reclaimable_slots()) && (!object || state.slot_turn)) {
            state.slot_turn = false;
            ++charged;
            slots = reclaim_slot();
            work += slots;
            continue;
        }
        if (!object) {
            if (!spares_due() || !atomic_release_spare()) break;
            ++charged;
            ++work;
            continue;
        }
        ++charged;
        state.slot_turn = true;
        auto* row = value(object);
        const auto result = advance(object, row);
        if (result == ReclaimResult::Empty) {
            auto* fence = row->retire_fence();
            kvobj_free(pop_destroy());
            if (fence) --*fence;
            ++work;
            continue;
        }
        state.destroy_head = static_cast<KvObj*>(row->retire_next());
        if (!state.destroy_head) state.destroy_tail = nullptr;
        row->retire_link(nullptr);
        if (result == ReclaimResult::Progress) {
            const size_t share = row->retire_row();
            pending_bytes_ -= share;
            state.destroy_bytes -= share;
        }
        if (result == ReclaimResult::Pinned) {
            if (last) value(last)->retire_link(object);
            else held = object;
            last = object;
        } else {
            append(object, object);
            ++work;
        }
    }
    if (held) append(held, last);
    return work;
}
