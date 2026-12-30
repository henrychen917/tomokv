// A complete index counts exactly the physical keys of its database. Without
// records or expiry the walk cannot change it. A position names one probe run
// in each table. Ignore other databases before hashing and stop after the last
// key at that position, even if other runs still follow it without an EMPTY.
template <typename Fn>
uint64_t list_index_keys(const DbIndex& index, uint8_t physical, uint64_t cursor,
                         uint32_t count, uint64_t* progress, Fn&& fn) {
    const auto visit = [&](uint32_t position, uint32_t left) {
        progress[0] += rehashing() ? 2 : 1;
        ++progress[1];
        const uint32_t home = scan_position_cursor(position);
        for (int t = 0; t < 2 && left; ++t) {
            if (!cap_[t]) continue;
            uint32_t i = home & mask_[t];
            for (uint32_t probes = 0; probes < cap_[t] && tab_[t][i];
                 ++probes, i = (i + 1) & mask_[t]) {
                const auto* object = visible_ptr(t, i, tab_[t][i]);
                if (!object || object->key_namespace() != physical) continue;
                const auto key = object->key();
                if (uint32_t(mix64(hash_key(key))) != home) continue;
                fn(key);
                if (!--left) break;
            }
        }
        TOMO_ASSERT(!left);
        return progress[0] < count;
    };
    return scan_position_cursor(index.visit_positions(scan_cursor_position(cursor), visit));
}

// KEYS has no public cursor. For a dense database keep the initial number of homes in
// the high half and the next home in the low half. Indexed walks keep their 32-bit
// reversed cursor throughout, including when the index comes or goes. Only numbers
// cross a pause. See docs/design/key-walk.md.
template <typename Fn>
uint64_t atomic_list_keys(uint8_t physical, uint64_t cursor, uint32_t count, uint64_t cut,
                          uint64_t* progress, Fn&& fn) {
    uint32_t width = cursor >> 32;
    if (!width) {
        if constexpr (!kSingleDatabase) {
            const auto* index = database_index(physical);
            if (index && index->complete() && !expire_count() && !atomic_has_records())
                return list_index_keys(*index, physical, cursor, count, progress, fn);
        }
        if (cursor || !cap_[0] || !dense_database(database_keys(physical)))
            return atomic_name_keys(physical, cursor, count, cut, progress, fn);
        width = rehashing() ? std::min(cap_[0], cap_[1]) : cap_[0];
    }

    // A larger table has one span per expansion of the initial homes. A smaller
    // one folds several initial homes into one. Stop at its wrap and check the
    // missing bits there. Each turn covers at least one whole logical home.
    const uint32_t first = cursor;
    uint32_t spans = 0, left = width - first;
    for (uint32_t cap : cap_) {
        if (!cap) continue;
        spans += std::max(1u, cap / width);
        left = std::min(left, cap - (first & (cap - 1)));
    }
    const uint32_t n = std::min(left, std::max(1u, count / spans));
    const uint32_t end = first + n;
    const bool versions = atomic_has_records();
    for (int t = 0; t < 2; ++t) {
        const uint32_t cap = cap_[t];
        if (!cap) continue;
        const uint32_t mask = mask_[t];
        const uint32_t check_mask = std::max(cap, width) - 1;
        const auto* table = tab_[t];
        for (uint32_t start = first;; start += width) {
            uint32_t i = start & mask;
            bool edge = table[(i - 1) & mask] != 0;
            uint32_t looked = 0;
            // A displaced row can precede our range in home order only until
            // the first EMPTY. Rows of the last run can spill past the end,
            // even around slot zero. Never go around the table twice.
            for (; looked < cap; ++looked, i = (i + 1) & mask) {
                const auto word = table[i];
                if (!word) {
                    if (looked >= n) break;
                    edge = false;
                    continue;
                }
                auto* object = visible_ptr(t, i, word);
                if (!object || object->key_namespace() != physical) continue;
                const bool check = edge || looked >= n || cap < width;
                if (!check && !versions && !object->has_ttl_slot()) {
                    fn(object->key());
                    continue;
                }
                const auto hash = hash_key(object->key());
                if (check && ((uint32_t(mix64(hash)) & check_mask) - start >= n)) continue;
                auto visit = [&](KvObj* o) {
                    if (!versions || atomic_physical_key_visible(hash, o->key(), cut)) fn(o->key());
                };
                scan_visit(t, hash, object, visit, true);
            }
            progress[0] += n;
            progress[1] += looked;
            if (cap <= width || start >= cap - width) break;
        }
    }
    if (versions)
        atomic_side_keys_if([&](uint64_t hash) {
            return (uint32_t(mix64(hash)) & (width - 1)) - first < n;
        }, cut, [&](Slice key) {
            if (key.ns == physical) fn(key);
        });
    return end == width ? 0 : (uint64_t(width) << 32) | end;
}
