// Immutable, owner-built RESP images. Readers hold the enclosing QSBR rotation and
// never inspect the hash representation. Only the CLOCK hint is mutable after publish.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include "../base/alloc.h"
#include "../base/slice.h"

namespace tomo {
class KvObj;
inline constexpr uint32_t kHashViewMaxEntries = 128;
inline constexpr uint32_t kHashViewMaxBytes = 4096;
inline constexpr uint32_t kHashViewStoreBudget = 512 * 1024;
inline constexpr uint32_t kHashViewAutoSlots = 256;

struct HashReadView {
    const KvObj* source;
    uint64_t key_hash;
    uint32_t entries;
    uint32_t items_bytes;
    uint32_t allocation;
    mutable std::atomic<uint8_t> used{0};
    uint8_t pad[3]{};

    struct Index {
        uint32_t field_item, value_item, field_len, value_len;
    };
    Index* index() { return reinterpret_cast<Index*>(this + 1); }
    const Index* index() const { return reinterpret_cast<const Index*>(this + 1); }
    char* items() { return reinterpret_cast<char*>(index() + entries); }
    const char* items() const { return reinterpret_cast<const char*>(index() + entries); }
    static uint32_t bulk_header_bytes(uint32_t length) {
        uint32_t bytes = 4;  // '$', one digit, CRLF
        while (length >= 10) { length /= 10; ++bytes; }
        return bytes;
    }
    static uint32_t bulk_bytes(uint32_t length) { return bulk_header_bytes(length) + length + 2; }
    const Index* find(Slice field) const {
        for (uint32_t i = 0; i < entries; ++i) {
            const Index& item = index()[i];
            if (item.field_len == field.n &&
                !std::memcmp(items() + item.field_item + bulk_header_bytes(item.field_len),
                             field.p, field.n)) return &item;
        }
        return nullptr;
    }
};
static_assert(sizeof(HashReadView) == 32);
static_assert(sizeof(HashReadView::Index) == 16);

enum class HashViewCounter : uint8_t {
    Built, Rebuilt, DroppedWrite, DroppedRetire, DroppedAtomic, EvictedClock,
    RefusedCap, RefusedBudget, RefusedUnsafe, RefusedTtl, RefusedOom, Count
};
enum class HashViewDrop : uint8_t { Write, Retire, Atomic, Clock };

struct alignas(64) HashViewCache {
    static constexpr uint64_t kPtrMask = (uint64_t{1} << 48) - 1;
    uint32_t mask = 0;
    std::unique_ptr<std::atomic<uint64_t>[]> slots;
    // Owner data starts on a different line from the immutable reader directory.
    alignas(64) std::unique_ptr<uint32_t[]> candidate;
    std::atomic<uint32_t> live{0};
    std::atomic<uint32_t> bytes{0};
    std::atomic<uint64_t> counters[static_cast<unsigned>(HashViewCounter::Count)]{};

    static uint32_t index(uint64_t h, uint32_t mask) {
        h ^= h >> 33; h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL;
        h ^= h >> 33;
        return static_cast<uint32_t>(h >> 32) & mask;
    }
    uint32_t index(uint64_t h) const { return index(h, mask); }
    static uint32_t candidate_tag(uint64_t h) { return static_cast<uint32_t>(h >> 32) | 1u; }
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
    static HashViewCache* create(uint32_t size) {
        if (size < 16 || size > 4096 || (size & (size - 1))) return nullptr;
        std::unique_ptr<HashViewCache> cache(new (std::nothrow) HashViewCache);
        if (!cache) return nullptr;
        cache->slots.reset(new (std::nothrow) std::atomic<uint64_t>[size]{});
        cache->candidate.reset(new (std::nothrow) uint32_t[size]{});
        if (!cache->slots || !cache->candidate) return nullptr;
        cache->mask = size - 1;
        return cache.release();
    }
    ~HashViewCache() {
        // Only shutdown (or failed boot): every foreign reader has left QSBR.
        if (slots)
            for (uint32_t i = 0; i <= mask; ++i)
                if (auto* v = pointer(slots[i].load(std::memory_order_relaxed)))
                    free_sized(v, v->allocation);
    }
};
static_assert(offsetof(HashViewCache, candidate) == 64);

#ifdef TOMO_RLHASH_TEST
inline thread_local uint32_t hash_view_fail_allocations = 0;
inline thread_local int32_t hash_view_test_entries = -1;
inline thread_local uint32_t hash_view_test_extra_bytes = 0;
#endif
}  // namespace tomo
