// kv_block_cache.h — the physical owner's post-grace KvObj block cache.
// Included by atomic_mvcc.h and the core reclamation queue. A published read-local string must
// be replaced rather than overwritten; its displaced storage becomes reusable after QSBR grace.
// Each physical owner's cache serves all its shards. take uses the executing owner's sink, and
// reclaim offers blocks to the cache in the store's current sink (read_local_cache_put). A handoff
// therefore rebinds the sink only after the source's deferred queue is empty: owner_quiesced gates
// LB ExDrain acknowledgement. No old-owner retirement may survive to splice the destination's
// free list from the wrong thread. Cached memory is unreachable by readers before any FreeBlock write.
//
// A per-owner cache shares its head array and byte gauge across the owner's shards, matching
// jemalloc's thread-local reuse scope. It owns no live KvObj and does not shorten reader lifetimes.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include "../base/alloc.h"
#include "kvobj.h"
#include "read_local_reclaim.h"
#ifdef TOMO_RL_CACHE_DEBUG
#include <cstdio>
#include <unordered_set>
#include <unistd.h>
#include <sys/syscall.h>
#endif

namespace tomo {

// Size-class index for a good_size()-rounded allocation. Injective over good_size outputs, which
// is what lets a class head hold exactly one request size and a take() skip any header decode.
// AtomicPendingState's value/entry pools use the same table through atomic_pool_class().
inline uint32_t kv_block_class(size_t allocation) {
    if (allocation <= 8) return 0;
    if (allocation <= 128) return static_cast<uint32_t>(allocation / 16);
    const int k = 63 - __builtin_clzll(static_cast<unsigned long long>(allocation - 1));
    const size_t step = size_t{1} << (k - 2);
    const uint32_t quarter = static_cast<uint32_t>(allocation / step);
    return 9u + 4u * static_cast<uint32_t>(k - 7) + (quarter - 5u);
}

// The accepting physical owner alone calls take/put during operation; post-join shutdown also
// calls release_all. No list synchronization is provided. put takes ownership only on success,
// after reader grace, and requires a class-rounded block of the stated size; rejection leaves
// freeing to the caller. take transfers a cached block or returns null. Detected count/class
// corruption and an admitted duplicate of the class head abort. Relaxed byte-gauge stores allow INFO samples,
// but do not publish list contents. Call release_all before destroying this aggregate.
struct KvBlockCache {
    // Optional sidecar on a physical owner. Legacy synchronous test sinks
    // have no deferred byte debt and keep their one-slot availability hook.
    // `lifted`: the memory limit does not apply (FlatStore::memory_limit_lifted).
    bool (*preflight)(void*, uint32_t slots, size_t bytes, bool lifted) = nullptr;

    // The list node is written OVER the retired object; a block is either a live KvObj or a node,
    // never both. 16 bytes, so any class this cache accepts can hold one.
    struct FreeBlock {
        FreeBlock* next;
        size_t allocation;
    };

    // Classes through 112 KiB, the same span the shard pools accept. Larger blocks fall through
    // to the allocator, including large collection headers or strings with huge keys.
    static constexpr uint32_t kClasses = 48;

    // Standalone sinks still use the legacy admission ceiling. Bound owners
    // additionally enforce the graced byte window and their available credit.
    static constexpr uint32_t kMaxNodesPerClass = 2 * kReadLocalRetireRingCapacity;
    static constexpr size_t kMaxBytes = 8 * 1024 * 1024;
    enum Counter {
        AllocObject,
        AllocExternal,
        Takes,
        Puts,
        RejectBound,
        Frees,
        WriteHints,
        StringReclaims,
        KeyHints,
        Count
    };
    std::atomic<uint64_t> counters[Count]{};
    uint64_t owner_counters[Count]{};
    void count(Counter c) { ++owner_counters[c]; }
    void publish_counters() {
        uint64_t takes = 0;
        for (uint32_t cls = 0; cls < kClasses; ++cls) takes += class_takes[cls];
        owner_counters[Takes] = takes;
        for (unsigned c = 0; c < Count; ++c)
            counters[c].store(owner_counters[c], std::memory_order_relaxed);
    }
    void* allocate(size_t allocation, bool external = false) {
#ifndef TOMO_RLALLOC_NO_TAKE
        if (void* block = take(allocation)) return block;
#endif
        count(external ? AllocExternal : AllocObject);
        void* block = alloc_raw(allocation);
        if (!block) {
            release_all();
            count(external ? AllocExternal : AllocObject);
            block = alloc_raw(allocation);
        }
        return block;
    }
    void dispose(void* block, size_t allocation) {
        count(Frees);
        free_sized(block, allocation);
    }
    // These records are named by the auxiliary field of outstanding entries.
    // Extend in stable slabs before admitting a larger ring. The base spare
    // covers a post-unlink handoff from a caller without a preflight.
    struct StringRetirement {
        // Free records have no capacity. The space this saves on the
        // base slab pays for the whole direct return path below.
        union {
            size_t capacity = 0;
            StringRetirement* next;
        };
        void* external = nullptr;
        size_t external_bytes = 0;
        const char* borrow = nullptr;
        KvBlockCache* cache = nullptr;
    };

    // The first graced blocks of each class stay in owner-local descriptors.
    // Avoid writing a link into a cold value and chasing it again at SET.
    // Overflow remains intrusive. LIFO makes the representation a function
    // of depth, with identical class checks, eviction and prefetch order.
    struct Direct : FreeBlock {
        void* memory;
    };
    static constexpr size_t kDirect =
        kReadLocalRetireRingCapacity * sizeof(void*) / (kClasses * sizeof(Direct));
    Direct ready[kClasses][kDirect];
    static_assert(sizeof(ready) <= sizeof(void*) * kReadLocalRetireRingCapacity);

    void* address(FreeBlock* block, uint32_t depth) const {
        return history && depth <= kDirect ? static_cast<Direct*>(block)->memory : block;
    }
    FreeBlock* top(uint32_t cls) const {
        return heads[cls] ? static_cast<FreeBlock*>(address(heads[cls], class_nodes[cls]))
                          : nullptr;
    }
    void link(uint32_t cls, void* memory, size_t allocation) {
        if (history && !heads[cls]) {
            last_use[cls] = completed + 1;
            const auto expiry = last_use[cls] + window;
            if (expiry < next_expiry) next_expiry = expiry;
        }
        FreeBlock* block;
        if (history && class_nodes[cls] < kDirect) {
            auto& cell = ready[cls][class_nodes[cls]];
            cell.memory = memory;
            block = &cell;
        } else {
            block = static_cast<FreeBlock*>(memory);
        }
        block->next = heads[cls];
        block->allocation = allocation;
        heads[cls] = block;
        ++class_nodes[cls];
    }

    struct Extension {
        std::unique_ptr<StringRetirement[]> records;
        std::unique_ptr<Extension> older;
    };
    StringRetirement string_retirements[kReadLocalRetireRingCapacity + 1]{};
    uint32_t retirement_used = 0;
    StringRetirement* retirement_free = nullptr;
    StringRetirement* acquired = nullptr;
    std::unique_ptr<Extension> extensions;
    StringRetirement* acquire_retirement() {
        if (retirement_free) {
            acquired = retirement_free;
            retirement_free = acquired->next;
        } else {
            if (retirement_used == kReadLocalRetireRingCapacity + 1) std::abort();
            acquired = &string_retirements[retirement_used++];
        }
        return acquired;
    }
    size_t retirement_bytes(size_t auxiliary) {
        if (!acquired || auxiliary != reinterpret_cast<size_t>(acquired)) return auxiliary;
        const auto* record = acquired;
        acquired = nullptr;
        return record->capacity + (record->external ? record->external_bytes : 0);
    }
    void release_retirement(StringRetirement* record) {
        if (record == acquired) acquired = nullptr;
        record->next = retirement_free;
        retirement_free = record;
    }

    // The queue owns this optional cache. INFO reads gauges only. Pending
    // objects, detached tables and already reusable storage are disjoint.
    std::atomic<size_t> pending_bytes{0}, resize_bytes{0};
    std::atomic<uint64_t> pending_since_ns{0};
    std::atomic<uint32_t> capacity{kReadLocalRetireRingCapacity};
    std::atomic<uint64_t> denied_growth{0};
    size_t base_history[kReadLocalRetireRingCapacity]{};
    std::unique_ptr<size_t[]> larger_history;
    size_t* history = nullptr;
    size_t current_bytes = 0, graced_bytes = 0, headroom = kMaxBytes;
    uint32_t window = kReadLocalRetireRingCapacity;
    uint64_t completed = 0;
    uint64_t last_use[kClasses]{};
    uint64_t next_expiry = UINT64_MAX;

    void bind_ring() { history = base_history; }
    bool double_window() {
        auto extra = std::unique_ptr<Extension>(new (std::nothrow) Extension);
        if (!extra) return false;
        extra->records.reset(new (std::nothrow) StringRetirement[window]);
        std::unique_ptr<size_t[]> sizes(new (std::nothrow) size_t[2 * window]{});
        if (!extra->records || !sizes) return false;
        for (uint32_t i = 0; i < window; ++i) {
            const auto ordinal = completed - 1 - i;
            sizes[ordinal % (2 * window)] = history[ordinal % window];
            release_retirement(&extra->records[i]);
        }
        extra->older = std::move(extensions);
        extensions = std::move(extra);
        larger_history = std::move(sizes);
        history = larger_history.get();
        window *= 2;
        capacity.store(window, std::memory_order_relaxed);
        return true;
    }
    void reset_empty_window() {
        if (acquired) std::abort();
        release_all();
        extensions.reset();
        retirement_free = nullptr;
        retirement_used = 0;
        larger_history.reset();
        history = base_history;
        window = kReadLocalRetireRingCapacity;
        for (auto& n : base_history) n = 0;
        maintenance_passes = 0;
        graced_bytes = completed = 0;
        next_expiry = UINT64_MAX;
        capacity.store(window, std::memory_order_relaxed);
    }
    size_t byte_limit() const {
        if (!history) return kMaxBytes;
        return graced_bytes < headroom ? graced_bytes : headroom;
    }
    void trim_credit(size_t available) {
        headroom = available;
        const auto limit = byte_limit();
        for (uint32_t i = kClasses; i && bytes.load(std::memory_order_relaxed) > limit;)
            release_class(--i);
    }
    // Charge a completed retirement once, even if both a header and a
    // separately allocated value are offered, or neither can be cached.
    void begin_reclaim() {
        auto& oldest = history[completed & (window - 1)];
        graced_bytes -= oldest;
        oldest = 0;
        current_bytes = 0;
    }
    void end_reclaim() {
        history[completed & (window - 1)] = current_bytes;
        ++completed;
        if (bytes.load(std::memory_order_relaxed) > byte_limit()) trim_credit(headroom);
        if (completed >= next_expiry) {
            next_expiry = UINT64_MAX;
            for (uint32_t i = 0; i < kClasses; ++i) {
                if (!heads[i]) continue;
                const auto expiry = last_use[i] + window;
                if (expiry <= completed)
                    release_class(i);
                else if (expiry < next_expiry)
                    next_expiry = expiry;
            }
        }
    }
    // Pop-time lookahead preserves the intrusive list's exact LIFO order. Warm the
    // next header while the caller initializes the block just taken. No extra probe.
    void hint_next(FreeBlock* block, size_t allocation) {
#ifndef TOMO_RLWRITE_NO_BLOCK_HINT
        if (block) {
            // Bound very large strings, as the weave does; allocation is the
            // requested class, so no cold header decode is needed for these hints.
            for (size_t offset = 0; offset < allocation && offset < 1088; offset += 64)
                __builtin_prefetch(reinterpret_cast<char*>(block) + offset, 1, 3);
            count(WriteHints);
#ifdef TOMO_RLWRITE_BLOCK_WITNESS
            TOMO_RLWRITE_BLOCK_WITNESS(block);
#endif
        }
#else
        (void)block;
        (void)allocation;
#endif
    }
    // Sample owner-private totals and class activity here, never on individual takes.
    // A class without a successful take for two 1024-pass windows expires.
    void maintain() {
        if (history) {
            if (maintenance_passes++ == window - 1) {
                maintenance_passes = 0;
                publish_counters();
            }
            return;
        }
        if (++maintenance_passes != 1024) return;
        maintenance_passes = 0;
        for (uint32_t cls = 0; cls < kClasses; ++cls) {
            const bool active = class_takes[cls] != sampled_takes[cls];
            if (!active && !previous_requested[cls]) release_class(cls);
            previous_requested[cls] = active;
            sampled_takes[cls] = class_takes[cls];
        }
        publish_counters();
    }
    void release_class(uint32_t cls) {
        size_t remaining = bytes.load(std::memory_order_relaxed);
        while (FreeBlock* block = heads[cls]) {
            heads[cls] = block->next;
#ifdef TOMO_RL_CACHE_DEBUG
            dbg_leave(address(block, class_nodes[cls]), block->allocation, cls);
#endif
            remaining -= block->allocation;
            dispose(address(block, class_nodes[cls]--), block->allocation);
        }
        class_nodes[cls] = 0;
        bytes.store(remaining, std::memory_order_relaxed);
    }
    uint32_t maintenance_passes = 0;
    uint64_t class_takes[kClasses]{};
    uint64_t sampled_takes[kClasses]{};
    bool previous_requested[kClasses]{};

    static bool eligible(size_t allocation) { return allocation >= sizeof(FreeBlock); }

#ifdef TOMO_RL_CACHE_DEBUG
    // DEBUG-BUILD INVARIANTS (not compiled into the shipped binary).
    //
    // The two laws this cache rests on are (1) it is owner-private -- one thread, no lock -- and
    // (2) a block is resident exactly once. Both are violated silently: a cross-thread splice or a
    // double return corrupts the list, and the damage only surfaces at some LATER take() as a wild
    // head. These checks name the violation at the instant it happens, with the block address and
    // both thread ids, instead of leaving a segfault three hundred operations downstream.
    long dbg_owner_tid = 0;
    std::unordered_set<void*> dbg_resident;

    // `fatal` is false for release_all only: the graceful-shutdown path legitimately drains every
    // owner's queue from the main thread AFTER pool.join(), so that one crossing is single-threaded
    // by construction. It is still reported because the same entry point is reachable from
    // FLUSH and from maxmemory pressure, where a crossing would NOT be benign.
    void dbg_check_owner(const char* op, bool fatal = true) {
        const long tid = static_cast<long>(::syscall(SYS_gettid));
        if (!dbg_owner_tid) {
            dbg_owner_tid = tid;
            return;
        }
        if (dbg_owner_tid != tid) {
            std::fprintf(stderr, "\nRLCACHE-%s owner: %s on cache %p from tid %ld, owner tid %ld\n",
                         fatal ? "VIOLATION" : "CROSSING", op, static_cast<void*>(this), tid,
                         dbg_owner_tid);
            std::fflush(stderr);
            if (fatal) std::abort();
        }
    }
    void dbg_enter(void* memory, size_t allocation, uint32_t cls) {
        if (!dbg_resident.insert(memory).second) {
            std::fprintf(stderr,
                         "\nRLCACHE-VIOLATION double-put: block %p allocation %zu class %u already "
                         "resident (cache %p, class_nodes %u, bytes %zu)\n",
                         memory, allocation, cls, static_cast<void*>(this), class_nodes[cls],
                         bytes.load(std::memory_order_relaxed));
            std::fflush(stderr);
            std::abort();
        }
    }
    void dbg_leave(void* memory, size_t allocation, uint32_t cls) {
        if (dbg_resident.erase(memory) != 1) {
            std::fprintf(
                stderr,
                "\nRLCACHE-VIOLATION take-of-nonresident: block %p allocation %zu class %u "
                "(cache %p, class_nodes %u, bytes %zu)\n",
                memory, allocation, cls, static_cast<void*>(this), class_nodes[cls],
                bytes.load(std::memory_order_relaxed));
            std::fflush(stderr);
            std::abort();
        }
    }
    // The list a class actually holds must match its counter, and every block on it must carry
    // the class's own request size. A clobbered `next` is caught HERE, on the operation after the
    // write that clobbered it, rather than when it is finally dereferenced.
    uint64_t dbg_walk_countdown = 0;
    // Sample the O(list length) walk once per 1024 calls to limit diagnostic interference with
    // reclamation timing. O(1) residency checks remain on each operation.
    void dbg_walk(uint32_t cls, size_t allocation, const char* op) {
        if (dbg_walk_countdown--) return;
        dbg_walk_countdown = 1023;
        uint32_t seen = 0;
        for (FreeBlock* b = heads[cls]; b; b = b->next) {
            if (!dbg_resident.count(address(b, class_nodes[cls] - seen))) {
                std::fprintf(stderr,
                             "\nRLCACHE-VIOLATION %s: class %u list holds non-resident block %p at "
                             "depth %u (cache %p)\n",
                             op, cls, static_cast<void*>(b), seen, static_cast<void*>(this));
                std::fflush(stderr);
                std::abort();
            }
            if (b->allocation != allocation) {
                std::fprintf(
                    stderr,
                    "\nRLCACHE-VIOLATION %s: class %u block %p carries allocation %zu, class "
                    "size %zu, depth %u (cache %p)\n",
                    op, cls, static_cast<void*>(b), b->allocation, allocation, seen,
                    static_cast<void*>(this));
                std::fflush(stderr);
                std::abort();
            }
            if (++seen > class_nodes[cls]) {
                std::fprintf(stderr,
                             "\nRLCACHE-VIOLATION %s: class %u list longer than its counter %u "
                             "(cycle or lost update; cache %p)\n",
                             op, cls, class_nodes[cls], static_cast<void*>(this));
                std::fflush(stderr);
                std::abort();
            }
        }
        if (seen != class_nodes[cls]) {
            std::fprintf(
                stderr,
                "\nRLCACHE-VIOLATION %s: class %u list length %u != counter %u (cache %p)\n", op,
                cls, seen, class_nodes[cls], static_cast<void*>(this));
            std::fflush(stderr);
            std::abort();
        }
    }
#endif

    // `allocation` is already good_size()-rounded by the caller, so the class identifies exactly
    // one request size and the returned block needs no header decode. Returns null on a miss; the
    // caller can then allocate through alloc_raw.
    void* take(size_t allocation) {
        const uint32_t cls = kv_block_class(allocation);
        if (cls >= kClasses) return nullptr;
#ifdef TOMO_RL_CACHE_DEBUG
        dbg_check_owner("take");
        dbg_walk(cls, allocation, "take-entry");
#endif
        FreeBlock* block = heads[cls];
        if (!block) return nullptr;
        const size_t cached_bytes = bytes.load(std::memory_order_relaxed);
        if (block->allocation != allocation || !class_nodes[cls] || cached_bytes < allocation)
            std::abort();
        void* memory = address(block, class_nodes[cls]);
#ifdef TOMO_RL_CACHE_DEBUG
        dbg_leave(memory, allocation, cls);
#endif
        heads[cls] = block->next;
        class_nodes[cls]--;
        hint_next(top(cls), allocation);
        bytes.store(cached_bytes - allocation, std::memory_order_relaxed);
        if (history) last_use[cls] = completed;
        ++class_takes[cls];
        return memory;
    }

    // A graced string returns one header and optionally one payload.
    // Share one byte check only when BOTH blocks would be admitted by
    // put(), in payload-then-header order. link() also arms idle expiry
    // on first use, identically for single and paired returns.
    bool return_string(void* header, const StringRetirement& r, size_t ceiling) {
        if (!history || !ceiling || !eligible(r.capacity)) return false;
        const auto h = kv_block_class(r.capacity);
        if (h >= kClasses || class_nodes[h] >= 2 * window) return false;
        const size_t ext = r.external ? r.external_bytes : 0;
        const auto v = kv_block_class(ext);
        if (r.external &&
            (!eligible(ext) || v == h || v >= kClasses || class_nodes[v] >= 2 * window))
            return false;
        const auto held = bytes.load(std::memory_order_relaxed);
        const auto total = r.capacity + ext;
        if (held > graced_bytes || held + total > std::min(ceiling, headroom)) return false;
        if (top(h) == header || (r.external && top(v) == r.external)) std::abort();
#ifdef TOMO_RL_CACHE_DEBUG
        dbg_check_owner("return_string");
        if (r.external) {
            dbg_walk(v, ext, "return-payload");
            dbg_enter(r.external, ext, v);
        }
        dbg_walk(h, r.capacity, "return-header");
        dbg_enter(header, r.capacity, h);
#endif
        if (r.external) link(v, r.external, ext);
#ifdef TOMO_RLWRITE_RECLAIM_STORE_WITNESS
        if (class_nodes[h] >= kDirect) TOMO_RLWRITE_RECLAIM_STORE_WITNESS(header, r.capacity);
#endif
        link(h, header, r.capacity);
        current_bytes += total;
        graced_bytes += total;
        bytes.store(held + total, std::memory_order_relaxed);
        owner_counters[Puts] += 1 + unsigned(r.external != nullptr);
        return true;
    }

    // Post-grace return. `ceiling` is the caller's own admission clause (see kMaxBytes above);
    // false leaves ownership with the caller, which must free or otherwise retain the block.
    bool put(void* memory, size_t allocation, size_t ceiling) {
        if (history) {
            current_bytes += allocation;
            graced_bytes += allocation;
        }
        if (!eligible(allocation)) return false;
        const uint32_t cls = kv_block_class(allocation);
        if (cls >= kClasses) return false;
        if (class_nodes[cls] >= 2 * window) {
            count(RejectBound);
            return false;
        }
        const size_t limit = ceiling < byte_limit() ? ceiling : byte_limit();
        const size_t cached_bytes = bytes.load(std::memory_order_relaxed);
        if (allocation > limit - (cached_bytes < limit ? cached_bytes : limit)) {
            count(RejectBound);
            return false;
        }
        // An immediate double-return would splice the list into a self-loop, which take() would
        // notice later when class_nodes reaches zero with a non-null head. Detect that duplicate
        // immediately on reclamation, before writing the intrusive node.
        if (top(cls) == memory) std::abort();
#ifdef TOMO_RL_CACHE_DEBUG
        dbg_check_owner("put");
        dbg_walk(cls, allocation, "put-entry");
        dbg_enter(memory, allocation, cls);
#endif
        link(cls, memory, allocation);
        bytes.store(cached_bytes + allocation, std::memory_order_relaxed);
        count(Puts);
        return true;
    }

    // Return all cached blocks on the physical owner, or during teardown after workers join.
    void release_all() {
#ifdef TOMO_RL_CACHE_DEBUG
        dbg_check_owner("release_all", false);
#endif
        if (!bytes.load(std::memory_order_relaxed)) return;
        for (uint32_t cls = 0; cls < kClasses; cls++) release_class(cls);
        bytes.store(0, std::memory_order_relaxed);
        publish_counters();
    }

    FreeBlock* heads[kClasses] = {};
    uint32_t class_nodes[kClasses] = {};
    // Only the owner writes; INFO may sample concurrently. No atomic RMW is needed.
    std::atomic<size_t> bytes{0};
};

}  // namespace tomo
