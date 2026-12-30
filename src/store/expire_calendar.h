// Included by flatstore.h inside namespace tomo. Each owner has a key
// calendar and a field calendar. A registry slot and two wheel links name
// the same stable entry. A number is reusable only after synchronous unlink
// from both structures. No number or pointer escapes an owner action.
#pragma once

class ExpireIndex {
    static constexpr unsigned width = std::numeric_limits<uint64_t>::digits;
    static constexpr unsigned bits = std::countr_zero(width);
    static constexpr unsigned levels = (width + bits - 1) / bits;
    static_assert(std::has_single_bit(width));
    static constexpr size_t kMinCap = 16;
    static constexpr size_t limit(size_t n) { return (n * table_rule::kLoadPct - 1) / 100; }
    using Id = uint32_t;
    static uint64_t key_hash(Slice key);

    struct Extra {
        uint64_t hash;
        uint32_t length;
    };

public:
    struct Entry {
        uint64_t when;
        Id prev, next;
        // Seven bytes of a DB0 key, or six and a physical namespace.
        // Longer keys keep the hash so migration never hashes a long name.
        char data[7];
        uint8_t length : 3;
        bool external : 1;
        bool reserved : 1;
        bool color : 1;
        bool first : 1;
        bool last : 1;

        uint8_t ns() const { return length == 7 ? 0 : uint8_t(data[6]); }
        Extra* extra() const {
            uintptr_t address = 0;
            std::memcpy(&address, data, 6);
            return reinterpret_cast<Extra*>(address);
        }
        Slice key() const {
            if (!external) return {data, length, ns()};
            auto* x = extra();
            return {reinterpret_cast<const char*>(x + 1), x->length, ns()};
        }
        uint64_t hash() const { return external ? extra()->hash : key_hash(key()); }
        bool matches(uint64_t h, Slice k) const {
            if (external && extra()->hash != h) return false;
            return key().key_eq(k) && (external || hash() == h);
        }
        bool init(uint64_t h, Slice k, size_t& bytes) {
            static_assert(kStoreAddressBits == 48 && std::endian::native == std::endian::little);
            data[6] = char(k.ns);
            // Noncanonical hashes (including forced collisions) retain their
            // full supplied hash exactly like the out-of-line key path.
            external = k.n > 7 || (k.n == 7 && k.ns) || key_hash(k) != h;
            if (!external) {
                length = k.n;
                if (k.n) std::memcpy(data, k.p, k.n);
                return true;
            }
            length = 0;
            const size_t n = good_size(sizeof(Extra) + k.n);
            auto* x = static_cast<Extra*>(alloc_raw(n));
            if (!x) return false;
            x->hash = h;
            x->length = k.n;
            if (k.n) std::memcpy(x + 1, k.p, k.n);
            const auto address = reinterpret_cast<uintptr_t>(x);
            std::memcpy(data, &address, 6);
            bytes += n;
            return true;
        }
        void release(size_t& bytes) {
            if (!external) return;
            auto* x = extra();
            const size_t n = good_size(sizeof(Extra) + x->length);
            bytes -= n;
            free_sized(x, n);
        }
    };
    static_assert(sizeof(Entry) == 24);

private:
    // A four-byte id addresses three directory digits and one entry
    // digit. Only full children set a bit. Allocation and empty-page
    // return touch one path, even after a large calendar becomes sparse.
    struct Occupancy {
        uint64_t mask[4]{};
        bool full() const { return (mask[0] & mask[1] & mask[2] & mask[3]) == UINT64_MAX; }
        unsigned free_index() const {
            for (unsigned i = 0; i < 4; ++i)
                if (~mask[i]) return i * width + std::countr_zero(~mask[i]);
            std::abort();
        }
        void set(unsigned i) { mask[i / width] |= uint64_t{1} << (i % width); }
        void reset(unsigned i) { mask[i / width] &= ~(uint64_t{1} << (i % width)); }
    };
    struct Page : Occupancy {
        Entry* slots = nullptr;
        uint32_t count = 0;
        Id take(Id base, size_t& bytes) {
            if (!slots) {
                slots = static_cast<Entry*>(std::malloc(256 * sizeof(Entry)));
                if (!slots) return 0;
                bytes += good_size(256 * sizeof(Entry));
                if (!base) set(0); // null link
            }
            const auto i = free_index();
            set(i);
            ++count;
            return base + i;
        }
        void release(Id id, size_t& bytes) {
            reset(id % 256);
            if (--count) return;
            std::free(slots);
            slots = nullptr;
            bytes -= good_size(256 * sizeof(Entry));
        }
    };
    template<class Child, unsigned shift>
    struct Directory : Occupancy {
        Child* child[256]{};
        uint32_t count = 0;
        Child* get(Id id) const { return child[(id >> shift) & 255]; }
        Id take(Id base, size_t& bytes) {
            const auto i = free_index();
            auto*& c = child[i];
            if (!c) {
                c = new (std::nothrow) Child;
                if (!c) return 0;
                bytes += good_size(sizeof(Child));
                ++count;
            }
            const Id id = c->take(base | (i << shift), bytes);
            if (c->full()) set(i);
            if (!id) trim(c, bytes);
            return id;
        }
        void trim(Child*& c, size_t& bytes) {
            if (c->count) return;
            delete c;
            c = nullptr;
            bytes -= good_size(sizeof(Child));
            --count;
        }
        void release(Id id, size_t& bytes) {
            const auto i = (id >> shift) & 255;
            auto*& c = child[i];
            c->release(id, bytes);
            reset(i);
            trim(c, bytes);
        }
    };
    using Pages = Directory<Page, 8>;
    using Pool = Directory<Directory<Pages, 16>, 24>;

    // Absolute radix wheel. An occupied bucket at L>0 differs from the
    // cursor first in digit L. All lower digits are therefore earlier.
    // Finish the current cascade before advancing to any later millisecond.
    struct Wheel {
        struct Bucket { Id head, tail; };
        // Behind the levels one more row, `parked`: entries that came up and have to wait for
        // something else than time. It is in `occupied`, never in `nonempty`.
        static constexpr unsigned parked = levels * width;
        Bucket heads[(levels + 1) * width]{};
        Pool pool;
        // UINT32_MAX also denotes a tombstone. Only one live slot can
        // name that id, even at the original UINT32_MAX-entry limit.
        const Id* max_slot = nullptr;
        Entry* get(Id id) const {
            return pool.get(id)->get(id)->get(id)->slots + (id & 255);
        }
        uint64_t occupied[levels + 1]{};
        uint64_t nonempty = 0;
        uint64_t cursor = 0;
        unsigned cascade = 0;
        unsigned __int128 sum = 0;
        // At most one cut has outstanding slots. The registry remains
        // physical for capacity and memory, even when attention is zero.
        static constexpr unsigned databases = kSingleDatabase ? 1 : 1u << CHAR_BIT;
        uint32_t current[databases]{};
        bool color[databases]{};
        uint32_t hidden = 0;
        bool detached(const Entry* e) const { return color[e->ns()] != e->color; }
        void adopt(Entry* e) {
            if (!detached(e)) return;
            --hidden;
            ++current[e->ns()];
            e->color = color[e->ns()];
            if constexpr (kSingleDatabase) sum += e->when;
        }

        unsigned first() const {
            if (cascade) return cascade;
            const unsigned level = std::countr_zero(nonempty);
            return level * width + std::countr_zero(occupied[level]);
        }
        uint64_t start(unsigned bucket) const {
            const unsigned shift = bucket / width * bits;
            const uint64_t prefix = cursor & ~(uint64_t{width - 1} << shift |
                                               ((uint64_t{1} << shift) - 1));
            return prefix | (uint64_t(bucket % width) << shift);
        }
        // The unused link at each end holds the bucket number. In the
        // interior both links are ids. This keeps the full 64-bit deadline
        // independent of the (possibly early) appointment.
        void link(Id id, Entry* e, uint64_t when) {
            const uint64_t at = std::max(cursor, when);
            const unsigned level = (std::bit_width((at ^ cursor) | 1) - 1) / bits;
            const unsigned digit = (at >> (level * bits)) % width;
            const unsigned bucket = level * width + digit;
            auto& row = heads[bucket];
            e->first = !row.head;
            e->last = true;
            e->next = bucket;
            if (!row.head) {
                occupied[level] |= uint64_t{1} << digit;
                nonempty |= uint64_t{1} << level;
                row.head = id;
                e->prev = bucket;
            } else {
                e->prev = row.tail;
                auto* prev = get(row.tail);
                prev->last = false;
                prev->next = id;
            }
            row.tail = id;
        }
        void park(Id id, Entry* e, unsigned part) {
            const unsigned bucket = parked + part;
            auto& row = heads[bucket];
            e->first = !row.head;
            e->last = true;
            e->next = bucket;
            if (row.head) {
                e->prev = row.tail;
                auto* prev = get(row.tail);
                prev->last = false;
                prev->next = id;
            } else {
                occupied[levels] |= uint64_t{1} << part;
                row.head = id;
                e->prev = bucket;
            }
            row.tail = id;
        }
        // The whole list comes up now, behind what does already.
        void unpark(unsigned part) {
            const auto from = std::exchange(heads[parked + part], {});
            occupied[levels] &= ~(uint64_t{1} << part);
            const unsigned digit = cursor % width;
            auto& row = heads[digit];
            auto* const head = get(from.head);
            get(from.tail)->next = digit;
            if (row.head) {
                auto* prev = get(row.tail);
                prev->last = false;
                prev->next = from.head;
                head->first = false;
                head->prev = row.tail;
            } else {
                occupied[0] |= uint64_t{1} << digit;
                nonempty |= 1;
                row.head = from.head;
                head->prev = digit;
            }
            row.tail = from.tail;
        }
        Id unlink(Entry* e) {
            if (e->first && e->last) {
                const auto bucket = e->prev;
                const unsigned level = bucket / width;
                occupied[level] &= ~(uint64_t{1} << (bucket % width));
                if (!occupied[level]) nonempty &= ~(uint64_t{1} << level);
                if (cascade == bucket) cascade = 0;
                heads[bucket].tail = 0;
                return std::exchange(heads[bucket].head, 0);
            }
            Id id;
            if (e->first) {
                id = std::exchange(heads[e->prev].head, e->next);
            } else {
                auto* prev = get(e->prev);
                id = std::exchange(prev->next, e->next);
                prev->last = e->last;
            }
            if (e->last) {
                heads[e->next].tail = e->prev;
            } else {
                auto* next = get(e->next);
                next->prev = e->prev;
                next->first = e->first;
            }
            return id;
        }
    };
    static constexpr Id tomb = UINT32_MAX;
    Id* table_[2]{};
    size_t cap_[2]{};
    uint32_t live_[2]{}, tombs_[2]{};
    size_t migrate_ = 0;
    Wheel* wheel_ = nullptr;
    size_t bytes_ = 0;
    size_t sample_ = 0;

    bool live(const Id& id) const { return id && (id != tomb || wheel_->max_slot == &id); }
    Id* lookup(int t, uint64_t h, Slice key) const {
        if (!live_[t]) return nullptr;
        const size_t mask = cap_[t] - 1;
        for (size_t pos = mix64(h) & mask;; pos = (pos + 1) & mask) {
            auto* slot = table_[t] + pos;
            if (!*slot) return nullptr;
            if (live(*slot) && wheel_->get(*slot)->matches(h, key)) return slot;
        }
    }
    Entry* find(uint64_t h, Slice key) const {
        if (auto* hit = lookup(0, h, key)) return wheel_->get(*hit);
        if (auto* hit = lookup(1, h, key)) return wheel_->get(*hit);
        return nullptr;
    }
    bool allocate(int t, size_t cap) {
        if (cap > SIZE_MAX / sizeof(Id) || cap > SIZE_MAX / 70) return false;
        auto* slots = static_cast<Id*>(flatstore_table_calloc(cap, sizeof(Id)));
        if (!slots) return false;
        table_[t] = slots;
        cap_[t] = cap;
        return true;
    }
    void place(int t, Id id, uint64_t hash) {
        const size_t mask = cap_[t] - 1;
        size_t pos = mix64(hash) & mask;
        while (live(table_[t][pos])) pos = (pos + 1) & mask;
        auto& slot = table_[t][pos];
        if (slot) --tombs_[t];
        slot = id;
        if (id == tomb) wheel_->max_slot = &slot;
        ++live_[t];
    }
    // Pre-registration occupies a real slot, so there are no disjoint promises.
    // Moves cannot increase live + old owed + destination tombstones. Keep a
    // sentinel even under allocation failure. No final unbudgeted drain.
    bool make_slot() {
        if (!cap_[0] && !allocate(0, kMinCap)) return false;
        if (!migrating() && size_t(live_[0]) + tombs_[0] >= limit(cap_[0])) {
            const auto wanted = cap_[0] * (size_t(live_[0]) * 2 >= cap_[0] ? 2 : 1);
            // Best effort, as for every table (stepped_table.h): the free slots do as long as one is left.
            if (!allocate(1, wanted)) return size_t(live_[0]) + tombs_[0] + 1 < cap_[0];
        }
        if (migrating()) {
            const size_t used = size_t(size()) + tombs_[1];
            if (used >= limit(cap_[1])) return false;
            const size_t free = limit(cap_[1]) - used;
            advance(1 + (cap_[0] - migrate_ - 1) / free);
        }
        return true;
    }

public:
    ExpireIndex() = default;
    ~ExpireIndex() { clear(); }
    ExpireIndex(const ExpireIndex&) = delete;
    ExpireIndex& operator=(const ExpireIndex&) = delete;
    uint32_t size() const { return live_[0] + live_[1]; }
    bool migrating() const { return cap_[1] != 0; }
    size_t memory_bytes() const {
        return (cap_[0] + cap_[1]) * sizeof(Id) + bytes_ + (wheel_ ? good_size(sizeof(Wheel)) : 0);
    }
    uint32_t visible() const { return size() - (wheel_ ? wheel_->hidden : 0); }
    // Key appointments are deadline + 1, including the unsigned successor of INT64_MAX. Early
    // refiles move the link without changing this sum. In the single-database image detach()
    // takes a flushed generation out of it at once; multi-database sums are storesize's rows.
    unsigned __int128 key_deadline_sum() const {
        const uint32_t count = kSingleDatabase ? visible() : size();
        return count ? wheel_->sum - count : 0;
    }

    void detach(int ns) {
        if (!wheel_) return;
        TOMO_ASSERT(!wheel_->hidden);
        auto hide = [&](unsigned db) {
            wheel_->hidden += std::exchange(wheel_->current[db], 0);
            wheel_->color[db] = !wheel_->color[db];
        };
        if (ns < 0) for (unsigned db = 0; db < Wheel::databases; ++db) hide(db);
        else hide(ns);
        if constexpr (kSingleDatabase) wheel_->sum = 0;
    }
    void preserve(uint64_t hash, Slice key) {
        if (wheel_ && wheel_->hidden)
            if (auto* e = find(hash, key)) wheel_->adopt(e);
    }
    void withdraw(uint64_t hash, Slice key) {
        if (wheel_ && wheel_->hidden) erase(hash, key, true);
    }

    void advance(size_t slots) {
        if (!migrating()) return;
        while (slots-- && migrate_ < cap_[0]) {
            auto& e = table_[0][migrate_++];
            if (!live(e)) continue;
            place(1, e, wheel_->get(e)->hash());
            e = tomb;
            --live_[0];
            ++tombs_[0];
        }
        if (migrate_ != cap_[0]) return;
        std::free(table_[0]);
        table_[0] = std::exchange(table_[1], nullptr);
        cap_[0] = std::exchange(cap_[1], 0);
        live_[0] = std::exchange(live_[1], 0);
        tombs_[0] = std::exchange(tombs_[1], 0);
        migrate_ = 0;
    }

    // The registry follows its population down as it follows it up, with the slot table's rule: a
    // quarter of what it may hold leaves it as far from growing as a doubling does. Without
    // memory for the smaller one it stays.
    void fit() {
        if (!migrating() && cap_[0] > kMinCap && size_t(live_[0]) * 4 <= limit(cap_[0]))
            (void)allocate(1, cap_[0] / 2);
    }
    void maintain() {
        advance(1);
        if (!migrating()) fit();
    }

    void clear() {
        for (int t : {0, 1}) {
            if (live_[t])
                for (size_t i = 0; i < cap_[t]; ++i)
                    if (live(table_[t][i])) {
                        const auto id = table_[t][i];
                        wheel_->get(id)->release(bytes_);
                        wheel_->pool.release(id, bytes_);
                    }
            std::free(table_[t]);
            table_[t] = nullptr;
            live_[t] = tombs_[t] = cap_[t] = 0;
        }
        delete wheel_;
        wheel_ = nullptr;
        migrate_ = bytes_ = sample_ = 0;
    }

    [[gnu::noinline]] bool insert(uint64_t h, Slice key, uint64_t when, int64_t now) {
        if (Entry* e = find(h, key)) {
            // Even a same-deadline recreation is a new logical filing.
            wheel_->adopt(e);
            if (e->when == when) return true;
            wheel_->sum -= e->when;
            wheel_->sum += when;
            // A refresh leaves its one early appointment in place. It will
            // refile from the registry without a physical store probe.
            if (when < e->when) refile(e, when);
            e->when = when;
            return true;
        }
        if (size() == UINT32_MAX || !make_slot()) return false;
        if (!wheel_) {
            wheel_ = new (std::nothrow) Wheel;
            if (!wheel_) {
                clear();
                return false;
            }
            wheel_->cursor = std::max<int64_t>(0, now);
        }
        const Id id = wheel_->pool.take(0, bytes_);
        auto* e = id ? wheel_->get(id) : nullptr;
        if (!e || !e->init(h, key, bytes_)) {
            if (id) wheel_->pool.release(id, bytes_);
            if (!size()) clear();
            return false;
        }
        e->reserved = false;
        e->color = wheel_->color[key.ns];
        ++wheel_->current[key.ns];
        e->when = when;
        place(migrating(), id, h);
        wheel_->sum += when;
        wheel_->link(id, e, when);
        return true;
    }

    void reserve(uint64_t h, Slice key, bool held) {
        if (auto* e = find(h, key)) e->reserved = held;
    }
    bool reserved(uint64_t h, Slice key) const {
        const auto* e = find(h, key);
        return e && e->reserved;
    }

    // Asks for what `find` is going to wait for, one trip to memory per step: the slot, the entry that it
    // names, the copy of a long name behind that. For a group of commands at once, so that the trips
    // overlap. A hint: the entry can be another key's. False: this was the last step.
    bool ask(uint64_t h, uint32_t step, const void*& at) const {
        if (step == 0) {
            if (!size()) return false;
            const size_t home = mix64(h);
            const bool moved = migrating() && (home & (cap_[0] - 1)) < migrate_;
            at = table_[moved] + (home & (cap_[moved] - 1));
        } else if (step == 1) {
            const Id id = *static_cast<const Id*>(at);
            if (!id || id == tomb) return false;
            at = wheel_->get(id);
        } else {
            const auto* const entry = static_cast<const Entry*>(at);
            if (!entry->external) return false;
            at = entry->extra();
        }
        __builtin_prefetch(at, 0, 3);
        return step < 2;
    }

    bool erase(uint64_t h, Slice key, bool withdrawn_only = false) {
        for (int t : {0, 1}) {
            Id* hit = lookup(t, h, key);
            if (!hit) continue;
            Entry* e = wheel_->get(*hit);
            const bool old = wheel_->detached(e);
            if (withdrawn_only && !old) return false;
            if (old) --wheel_->hidden;
            else --wheel_->current[e->ns()];
            const Id id = wheel_->unlink(e);
            TOMO_ASSERT(id == *hit);
            if (!kSingleDatabase || !old) wheel_->sum -= e->when;
            if (id == tomb) wheel_->max_slot = nullptr;
            e->release(bytes_);
            wheel_->pool.release(id, bytes_);
            *hit = tomb;
            --live_[t];
            ++tombs_[t];
            if (!size()) clear();
            // Few entries in many slots: down to the size that suits them, in the same steps as up.
            // Without the memory for it the larger table stays, and the next removal asks again.
            else if (!migrating() && cap_[0] > kMinCap && size() <= table_rule::sparse(cap_[0]))
                (void)allocate(1, std::max(kMinCap, table_rule::size_for(size(), uint64_t(size()) + 1, cap_[0])));
            return true;
        }
        return false;
    }

    uint64_t next() const {
        return visible() ? wheel_->start(wheel_->first()) : UINT64_MAX;
    }
    // The same while entries may be parked. Those of the parts in `free` are due.
    uint64_t next(uint64_t free) const {
        if (!visible()) return UINT64_MAX;
        if (wheel_->occupied[levels] & free) return 0;
        return wheel_->nonempty || wheel_->cascade ? next() : UINT64_MAX;
    }
    // An entry that has come up waits for a part of something, one of `parts`, instead of a time.
    static constexpr unsigned parts = width;
    void park(Entry* e, unsigned part) {
        const Id id = wheel_->unlink(e);
        wheel_->park(id, e, part);
    }
    void unpark(uint64_t free) {
        if (!wheel_) return;
        for (uint64_t due = wheel_->occupied[levels] & free; due; due &= due - 1)
            wheel_->unpark(std::countr_zero(due));
    }

    void reschedule(Entry* e, uint64_t when) {
        wheel_->sum -= e->when;
        wheel_->sum += when;
        e->when = when;
        refile(e, when);
    }
    void refile(Entry* e, uint64_t when) {
        const Id id = wheel_->unlink(e);
        wheel_->link(id, e, when);
    }
    // One debit moves one token, including a step of a large cascade.
    // Only a true fire returns a borrowed entry. Its deletion invalidates it.
    Entry* step(uint64_t now) {
        if (next() > now) return nullptr;
        const unsigned bucket = wheel_->first();
        auto* e = wheel_->get(wheel_->heads[bucket].head);
        if (wheel_->detached(e)) {
            erase(e->hash(), e->key());
            return nullptr;
        }
        wheel_->cursor = wheel_->start(bucket);
        if (bucket >= width) wheel_->cascade = bucket;
        if (e->when > wheel_->cursor) {
            refile(e, e->when);
            return nullptr;
        }
        return e;
    }

    // For a walk that must not miss an entry.
    size_t slots() const { return cap_[0] + cap_[1]; }
    const Entry* at(size_t pos) const {
        const Id& id = pos < cap_[0] ? table_[0][pos] : table_[1][pos - cap_[0]];
        return live(id) ? wheel_->get(id) : nullptr;
    }
    const Entry* random_entry(uint64_t random, uint32_t probes, uint64_t& examined) {
        if (!size()) return nullptr;
        const size_t span = cap_[0] + cap_[1];
        auto slot = [&](size_t i) -> const Id& { return i < cap_[0] ? table_[0][i] : table_[1][i - cap_[0]]; };
        for (uint32_t i = 0; i < probes; ++i) {
            ++examined;
            const auto& e = slot(mix64(random + i) % span);
            if (live(e)) return wheel_->get(e);
        }
        for (uint32_t i = 0; i < probes; ++i) {
            if (sample_ >= span) sample_ = 0;
            ++examined;
            const auto& e = slot(sample_++);
            if (live(e)) return wheel_->get(e);
        }
        return nullptr;
    }
};
static_assert(sizeof(ExpireIndex) == 80);
