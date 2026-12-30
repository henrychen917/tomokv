// Immutable, owner-built RESP images. Readers hold the enclosing QSBR rotation and
// never inspect the hash representation.
#pragma once
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include "../base/alloc.h"
#include "../base/slice.h"
#include "../core/round.h"

namespace tomo {
class KvObj;
inline uint64_t hash_view_field(Slice field);  // the store's own hash (flatstore.h)
// The directory starts with this many slots and doubles with the views that fill it. A start, not
// a limit: the one limit of the cache is a number of bytes for each shard (HashViewCache::limit).
inline constexpr uint32_t kHashViewFirstSlots = 16;

struct HashReadView {
    // The most lines that a view makes anybody go through at once: a gather of gathers, a few microseconds.
    // What is more than that goes on in slices, and for that a read goes to the owner. A number, and not what
    // the worker has learned about its slices: who serves a hash must not change from one second to the next.
    static constexpr uint32_t kOneGo = rounds::width * rounds::width;
    // More fields than a gather are found by their hash. Whoever makes the view clears the table at once.
    static constexpr uint32_t kMostFields = kOneGo * 64 / (2 * sizeof(uint32_t));
    static uint32_t table_size(uint32_t fields) {
        return fields > rounds::width ? std::bit_ceil(2 * fields) : 0;
    }

    const KvObj* source;
    uint64_t key_hash;
    uint32_t entries;
    uint32_t items_bytes;
    uint32_t allocation;
    // The one thing a reader writes: a hint for the owner's CLOCK, which takes it back. Written
    // only when it is missing, so a view in use stays shared by the workers that read it.
    mutable std::atomic<uint8_t> used{0};
    uint8_t looked_at = 0;  // owner only: the hand has been here since the build
    uint8_t pad[2]{};
    void note_used() const {
        if (!used.load(std::memory_order_relaxed)) used.store(1, std::memory_order_relaxed);
    }

    struct Index {
        uint32_t field_item, value_item, field_len, value_len;
    };
    Index* index() { return reinterpret_cast<Index*>(this + 1); }
    const Index* index() const { return reinterpret_cast<const Index*>(this + 1); }
    // One more than the number of the entry, or 0; the next place if somebody else has this one.
    uint32_t* table() { return reinterpret_cast<uint32_t*>(index() + entries); }
    const uint32_t* table() const { return reinterpret_cast<const uint32_t*>(index() + entries); }
    char* items() { return reinterpret_cast<char*>(table() + table_size(entries)); }
    const char* items() const { return reinterpret_cast<const char*>(table() + table_size(entries)); }
    static uint64_t bytes_before_items(uint32_t entries) {
        return sizeof(HashReadView) + uint64_t{entries} * sizeof(Index) + table_size(entries) * sizeof(uint32_t);
    }
    static uint32_t bulk_header_bytes(uint32_t length) {
        uint32_t bytes = 4;  // '$', one digit, CRLF
        while (length >= 10) { length /= 10; ++bytes; }
        return bytes;
    }
    static uint32_t bulk_bytes(uint32_t length) { return bulk_header_bytes(length) + length + 2; }
    bool names(const Index& item, Slice field) const {
        return item.field_len == field.n &&
               !std::memcmp(items() + item.field_item + bulk_header_bytes(item.field_len), field.p, field.n);
    }
    const Index* find(Slice field) const {
        if (const uint32_t mask = table_size(entries) - 1; mask != UINT32_MAX) {
            for (uint32_t at = hash_view_field(field) & mask; table()[at]; at = (at + 1) & mask)
                if (const Index& item = index()[table()[at] - 1]; names(item, field)) return &item;
            return nullptr;
        }
        for (uint32_t i = 0; i < entries; ++i)
            if (names(index()[i], field)) return &index()[i];
        return nullptr;
    }
    // Entry `i` has got its field.
    void enter(uint32_t i, Slice field) {
        const uint32_t mask = table_size(entries) - 1;
        if (mask == UINT32_MAX) return;
        uint32_t at = hash_view_field(field) & mask;
        while (table()[at]) at = (at + 1) & mask;
        table()[at] = i + 1;
    }
};
static_assert(sizeof(HashReadView) == 32);
static_assert(sizeof(HashReadView::Index) == 16);

// A view under way (t_hash_readlocal.cc). Its build is spread over the reads of the owner, and whatever drops
// a view drops it as well: nobody else has seen it.
struct HashViewDraft {
    const uint64_t hash;
    const KvObj* const source;
    HashViewDraft(uint64_t h, const KvObj* object) : hash(h), source(object) {}
    virtual ~HashViewDraft() = default;
};

enum class HashViewCounter : uint8_t {
    Built, DroppedWrite, DroppedRetire, DroppedAtomic, EvictedClock,
    RefusedCap, RefusedBudget, RefusedUnsafe, RefusedTtl, RefusedOom, Count
};
enum class HashViewDrop : uint8_t { Write, Retire, Atomic, Clock };

struct alignas(64) HashViewCache {
    static constexpr uint64_t kPtrMask = kStorePointerMask;
    using Slot = std::atomic<uint64_t>;
    // Where the slots are and how many. One word, so that a reader never pairs the address of one
    // directory with the size of another. The parser looks into a directory without a reader
    // window, so a directory that was outgrown stays allocated until shutdown.
    // Every one is half of the next, so all the old ones together are smaller than the last.
    struct Directory {
        Slot* slots;
        uint32_t mask;
    };
    std::atomic<uint64_t> directory_word{0};
    static constexpr unsigned kSizes = 32;
    std::unique_ptr<Slot[]> arrays[kSizes];
    Directory view_directory() const {
        const uint64_t word = directory_word.load(std::memory_order_acquire);
        return {reinterpret_cast<Slot*>(static_cast<uintptr_t>(word & kPtrMask)),
                (1u << (word >> 48)) - 1};
    }
    void install(uint32_t size, std::unique_ptr<Slot[]> made) {
        const unsigned order = std::countr_zero(size);
        const auto address = reinterpret_cast<uintptr_t>(made.get());
        if (address & ~kPtrMask) std::abort();
        arrays[order] = std::move(made);
        directory_word.store(uint64_t{order} << 48 | address, std::memory_order_release);
    }

    // A hash that the owner has read and that has no view yet. `credit` is what the owner has sent
    // for it since the last build, `need` what the next build will cost, both in bytes.
    struct Candidate {
        uint64_t hash;
        uint32_t credit;
        uint32_t need : 31, contested : 1;
    };
    static_assert(sizeof(Candidate) == 16);
    // Owner data starts on a different line from the immutable reader directory.
    alignas(64) std::unique_ptr<Candidate[]> candidate;
    // The notes grow by themselves: there can be many more hashes to remember than views, and the
    // parsers look into the slots for every read, which is cheap only while those are few.
    uint32_t notes_mask = 0;
    std::atomic<uint32_t> live{0};
    std::atomic<uint32_t> bytes{0};  // reachable views
    std::atomic<uint64_t> counters[static_cast<unsigned>(HashViewCounter::Count)]{};

    // Each cache belongs to a physical shard, including through migration.
    // The sole builder spends its conserved share. Grace callbacks may only
    // return bytes. Neither grant nor release touches a reader-owned line.
    uint64_t ceiling = UINT64_MAX;
    // The one limit: bytes of views and directories together, in use, reserved or waiting for
    // their readers to leave.
    uint64_t limit = kMostBytes;
    uint32_t hand = 0;  // where the search for a view to give up goes on
    // Owner only. What became of the latest builds: how many views the hand has met for the first
    // time, and how many of those had been read by then. Halved with each round of the hand.
    uint32_t tried = 0, proved = 0;
    // In a full cache a new view takes the place of another. If only one build in n was ever read,
    // a build has to be paid n times: hashes that are all read alike, and are more than fit, would
    // else take each other's places for ever, and nobody would gain by it.
    uint64_t price_when_full(uint64_t cost) const {
        return cost * (uint64_t{tried} + 1) / (uint64_t{proved} + 1);
    }
    std::atomic<uint64_t> directory{0};
    // One lock-free word so INFO cannot miss a grant across commit or
    // mistake a live array for a grace refund. Every array is a multiple of
    // kUnit bytes, and each component is bounded by the limit, including
    // when every old array is still pinned.
    static constexpr unsigned width = 21;
    static constexpr uint64_t kUnit = 16;
    static constexpr uint64_t kMostBytes = ((uint64_t{1} << width) - 1) * kUnit;
    static_assert(3 * width <= 64 && std::atomic<uint64_t>::is_always_lock_free);
    static constexpr uint64_t live_unit = uint64_t{1} << width;
    static constexpr uint64_t reserve_unit = live_unit << width;
    static constexpr uint64_t mask_units = live_unit - 1;
    std::atomic<uint64_t> charges{0}, shed{0};
    struct Usage { uint64_t physical, live, reserved; };
    Usage usage() const {
        const auto word = charges.load(std::memory_order_acquire);
        return {directory.load(std::memory_order_relaxed) + (word & mask_units) * kUnit,
                (word >> width & mask_units) * kUnit, (word >> (2 * width)) * kUnit};
    }
    void unlink_array(uint32_t size) {
        charges.fetch_sub(size / kUnit * live_unit, std::memory_order_release);
    }
    void free_array(size_t size) {
        charges.fetch_sub(size / kUnit, std::memory_order_release);
    }
    uint64_t failed_key = 0, failed_room = 0;
    uint32_t failed_size = 0;
    bool draining = false;
    std::unique_ptr<HashViewDraft> draft;  // owner only
    void drop_draft(uint64_t h) {
        if (draft && draft->hash == h) draft.reset();
    }

    struct Grant {
        HashViewCache& cache;
        uint64_t hash, room;
        uint32_t size = 0;
        ~Grant() {
            if (!size) return;
            cache.failed_key = hash;
            cache.failed_room = room;
            cache.failed_size = size;
            cache.charges.fetch_sub(size / kUnit * reserve_unit, std::memory_order_release);
        }
        // Not refused, only not wanted any more.
        void give_back() {
            cache.charges.fetch_sub(size / kUnit * reserve_unit, std::memory_order_release);
            size = 0;
        }
        void commit() {
            // Exchange the complete reservation for equal physical and
            // live bytes. No intermediate credit is visible to observers.
            cache.charges.fetch_sub(size / kUnit * (reserve_unit - live_unit - 1),
                                    std::memory_order_release);
            cache.failed_size = size = 0;
            cache.draining = false;
        }
    };

    static uint32_t index(uint64_t h, uint32_t mask) {
        h ^= h >> 33; h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL;
        h ^= h >> 33;
        return static_cast<uint32_t>(h >> 32) & mask;
    }
    uint32_t index(uint64_t h) const { return index(h, view_directory().mask); }
    // A hash may use any slot of one cache line; the search starts at the slot its number names. The
    // number is taken from the low bits, so a directory of twice the size only splits a line, never
    // joins two.
    static constexpr uint32_t kWays = 64 / sizeof(Slot);
    static uint32_t moved_to(uint32_t home, uint32_t old) { return (home & ~(kWays - 1)) | (old & (kWays - 1)); }
    static constexpr uint32_t kNone = UINT32_MAX;
    // Owner only: the slot that holds this hash's view.
    uint32_t find(uint64_t h) const {
        const auto directory = view_directory();
        const uint32_t home = index(h, directory.mask);
        for (uint32_t way = 0; way < kWays; ++way) {
            const uint64_t word = directory.slots[home ^ way].load(std::memory_order_relaxed);
            // The word holds a part of the hash, so the views of others are not touched.
            if ((word ^ h) & ~kPtrMask) continue;
            const auto* view = pointer(word);
            if (view && view->key_hash == h) return home ^ way;
        }
        return kNone;
    }
    // Owner only: CLOCK's second chance, on the view installed in a slot.
    bool used(uint32_t i) const {
        const auto* view = pointer(view_directory().slots[i].load(std::memory_order_relaxed));
        return view && view->used.load(std::memory_order_relaxed);
    }
    void mark_used(uint32_t i, bool hot) {
        if (auto* view = pointer(view_directory().slots[i].load(std::memory_order_relaxed)))
            view->used.store(hot, std::memory_order_relaxed);
    }
    // Owner only: the note about this hash, and whether it was there before. A stranger takes a
    // free place or, if it may `replace`, that of a note that was not used since another stranger
    // came by. So hashes that are read in turn cannot keep others out.
    Candidate* note(uint64_t h, bool& known, bool replace) {
        const uint32_t home = index(h, notes_mask);
        const uint64_t name = h ? h : 1;  // 0 marks a free place
        Candidate* place = nullptr;
        for (uint32_t way = 0; way < kWays; ++way) {
            auto& entry = candidate[home ^ way];
            if (entry.hash == name) {
                entry.contested = 0;
                known = true;
                return &entry;
            }
            if (!place && (!entry.hash || (replace && entry.contested))) place = &entry;
        }
        known = false;
        if (place) *place = {name, 0, 0, 0};
        else if (replace) for (uint32_t way = 0; way < kWays; ++way) candidate[home ^ way].contested = 1;
        return place;
    }
    // Owner only, before the command runs: `find` and `note` come after it.
    void prefetch(uint64_t h) const {
        const auto directory = view_directory();
        __builtin_prefetch(&directory.slots[index(h, directory.mask) & ~(kWays - 1)]);
        const char* line = reinterpret_cast<const char*>(&candidate[index(h, notes_mask) & ~(kWays - 1)]);
        for (uint32_t at = 0; at < kWays * sizeof(Candidate); at += 64) __builtin_prefetch(line + at, 1);
    }
    static HashReadView* pointer(uint64_t word) {
        return reinterpret_cast<HashReadView*>(static_cast<uintptr_t>(word & kPtrMask));
    }
    static uint64_t word(HashReadView* view) {
        const auto pointer = reinterpret_cast<uintptr_t>(view);
        if (pointer & ~kPtrMask) std::abort();
        return (view->key_hash & ~kPtrMask) | pointer;
    }
    void count(HashViewCounter counter) {
        counters[static_cast<unsigned>(counter)].fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t count(HashViewCounter counter) const {
        return counters[static_cast<unsigned>(counter)].load(std::memory_order_relaxed);
    }
    static size_t directory_bytes(uint32_t slots) { return good_size(sizeof(Slot) * slots); }
    static size_t candidate_bytes(uint32_t slots) { return good_size(sizeof(Candidate) * slots); }
    static HashViewCache* create(uint32_t size) {
        if (size < kHashViewFirstSlots || (size & (size - 1))) return nullptr;
        std::unique_ptr<HashViewCache> cache(new (std::nothrow) HashViewCache);
        if (!cache) return nullptr;
        std::unique_ptr<Slot[]> slots(new (std::nothrow) Slot[size]{});
        cache->candidate.reset(new (std::nothrow) Candidate[size]{});
        if (!slots || !cache->candidate) return nullptr;
        cache->notes_mask = size - 1;
        cache->install(size, std::move(slots));
        return cache.release();
    }
    // What twice as many slots, or notes, add to the charge.
    uint64_t slots_growth() const { return directory_bytes(2 * (view_directory().mask + 1)); }
    uint64_t notes_growth() const {
        const uint32_t size = notes_mask + 1;
        return candidate_bytes(2 * size) - candidate_bytes(size);
    }
    // Owner only.
    bool grow_notes() {
        const uint32_t size = 2 * (notes_mask + 1), mask = size - 1;
        std::unique_ptr<Candidate[]> notes(new (std::nothrow) Candidate[size]{});
        if (!notes) return false;
        const uint64_t added = notes_growth();
        for (uint32_t i = 0; i <= notes_mask; ++i)
            if (candidate[i].hash) notes[moved_to(index(candidate[i].hash, mask), i)] = candidate[i];
        candidate = std::move(notes);
        notes_mask = mask;
        directory.fetch_add(added, std::memory_order_relaxed);
        return true;
    }
    // Owner only. The old directory keeps its words. A reader that still finds a view there opened
    // its window before the new directory was installed, so before any later write: that write's
    // owner waits for it before the view is freed, and its reply may be the older one.
    bool grow_slots() {
        const auto old = view_directory();
        const uint32_t size = 2 * (old.mask + 1), mask = size - 1;
        std::unique_ptr<Slot[]> slots(new (std::nothrow) Slot[size]{});
        if (!slots) return false;
        const uint64_t added = slots_growth();
        for (uint32_t i = 0; i <= old.mask; ++i) {
            const uint64_t word = old.slots[i].load(std::memory_order_relaxed);
            if (const auto* view = pointer(word)) {
                const uint32_t home = index(view->key_hash, mask);
                slots[moved_to(home, i)].store(word, std::memory_order_relaxed);
            }
        }
        directory.fetch_add(added, std::memory_order_relaxed);
        install(size, std::move(slots));
        return true;
    }
    ~HashViewCache() {
        // Only shutdown (or failed boot): every foreign reader has left QSBR.
        draft.reset();
        const auto last = view_directory();
        if (last.slots)
            for (uint32_t i = 0; i <= last.mask; ++i)
                if (auto* v = pointer(last.slots[i].load(std::memory_order_relaxed)))
                    free_sized(v, v->allocation);
    }
};
static_assert(offsetof(HashViewCache, candidate) % 64 == 0);

#ifdef TOMO_RLHASH_TEST
inline thread_local uint32_t hash_view_fail_allocations = 0;
inline thread_local int32_t hash_view_test_entries = -1;
inline thread_local uint32_t hash_view_test_extra_bytes = 0;
#endif
}  // namespace tomo
