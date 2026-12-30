// alloc.h — allocation, sized deallocation and per-thread jemalloc arena binding.
// Included by store/object headers, read-local reclamation, worker startup and INFO code;
// no translation-unit-specific include point is required.
// Callers own returned blocks and provide the matching request size when freeing them.
//
// Exposing allocator size classes lets callers reuse capacity without storing it in each object.
// The helpers provide allocator access; object pools and reclamation belong to their callers.
//
// THE THREE JEMALLOC CALLS THAT MATTER
//
//   nallocx(n)          the size class n WILL land in, computed WITHOUT allocating.
//   mallocx(n, flags)   allocate with arena/tcache control.
//   sdallocx(p, n, f)   SIZED free. Ordinary free() must first look up how big the block was;
//                       sdallocx is told, so it skips that lookup entirely. Every KvObj free knows
//                       its own size, so the caller can supply it directly.
//
// WHY THE SIZE CLASS IS THE INTERESTING ONE. Asking for 88 bytes gets 96 — the extra 8 are already
// paid for. Exposing that turns "same-size overwrite" into "same-size-CLASS overwrite", which is a
// much wider fast path: a SET whose value grew by a few bytes still needs no allocation. And because
// good_size() is a pure deterministic function of the request, the capacity does not have to be
// STORED on the object; it is recomputed. That keeps KvObj's header at 8 bytes.
//
// Worker startup binds a thread-local arena. Allocation ownership is not enforced here: fused
// dispatch prebuilds large SET values for a foreign owner (l4prebuild.cc), and migration and
// post-join shutdown hand objects across threads. Those objects can be freed directly or through
// deferred reclamation on another thread. jemalloc supports remote frees; callers still enforce
// object lifetimes.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>

#if defined(TOMO_JEMALLOC)
#include <jemalloc/jemalloc.h>
#endif

namespace tomo {

// Blocks of this size and larger go back to the system the moment they are freed, page by page: a tenth of
// a millisecond for each megabyte, in the free() that nobody expects to take any time.
inline size_t freed_to_system() {
#if defined(TOMO_JEMALLOC)
    static const size_t threshold = [] {
        size_t bytes = 0, len = sizeof(bytes);
        return mallctl("opt.oversize_threshold", &bytes, &len, nullptr, 0) || !bytes ? SIZE_MAX
                                                                                     : bytes;
    }();
    return threshold;
#else
    return size_t{128} * 1024;  // glibc's M_MMAP_THRESHOLD at its start
#endif
}

// ---- size classes --------------------------------------------------------------------------
// Must be DETERMINISTIC and identical for a given request everywhere in the process, because the
// capacity of a KvObj is recomputed from it rather than stored.
// Arithmetic avoids an allocator call for each KvObj capacity/accounting query. The size classes
// are 8, then multiples of 16 through 128, then four classes per power of two (including page
// groups). At boot check both ends of each class through the allocator's largest extent.
// Inputs must leave room for rounding in size_t.
inline size_t good_size(size_t n) {
    if (n == 0) return 0;
    if (n <= 8) return 8;
    if (n <= 128) return (n + 15) & ~size_t(15);
    const int k = 63 - __builtin_clzll(static_cast<unsigned long long>(n - 1));  // floor(log2(n-1))
    const size_t step = size_t(1) << (k - 2);                                    // group / 4
    return (n + step - 1) & ~(step - 1);
}

inline bool good_size_matches_allocator() {
#if defined(TOMO_JEMALLOC)
    // Get an independent upper bound. A premature zero from nallocx is a mismatch.
    unsigned count;
    size_t len = sizeof(count);
    if (mallctl("arenas.nlextents", &count, &len, nullptr, 0) || !count) return false;
    size_t mib[4];  // arenas.lextent.<index>.size
    len = sizeof(mib) / sizeof(*mib);
    if (mallctlnametomib("arenas.lextent.0.size", mib, &len) || len != 4) return false;
    mib[2] = count - 1;
    size_t maximum, bytes = sizeof(maximum);
    if (mallctlbymib(mib, len, &maximum, &bytes, nullptr, 0) || !maximum || maximum > PTRDIFF_MAX)
        return false;

    // Both round-up functions are monotone. Equal values at the first and last
    // request prove the whole interval, including non-power-of-two transitions.
    for (size_t first = 1; first <= maximum;) {
        const size_t last = good_size(first);
        if (last < first || last > maximum || nallocx(first, 0) != last || nallocx(last, 0) != last)
            return false;
        first = last + 1;
    }
#endif
    return true;
}

// ---- allocate / free -------------------------------------------------------------------------
// Slot words reserve the upper bits for the hash tag and tombstone. The view
// directory uses the same address range as the store slots.
inline constexpr unsigned kStoreAddressBits = 48;
inline constexpr uintptr_t kStorePointerMask = (uintptr_t{1} << kStoreAddressBits) - 1;

// Sized free: n must match the allocation request, which KvObj callers already round to a class.
// jemalloc derives the class from n. Passing a size from a different class is invalid; derive it
// from the same layout/rounding calculation that reserved the block.
inline void free_sized(void* p, size_t n) {
    if (!p) return;
#if defined(TOMO_JEMALLOC)
    sdallocx(p, n, 0);
#else
    (void)n;
    std::free(p);
#endif
}

// Validate every block before construction, pool admission or publication. A successful
// startup probe says nothing about the next arena. Reject the complete span if it crosses
// the encoding boundary, returning it with exactly the request passed to the allocator.
inline void* alloc_raw(size_t n) {
    if (!n || n > kStorePointerMask + 1) return nullptr;
#if defined(TOMO_JEMALLOC)
    void* p = mallocx(n, 0);
#else
    void* p = std::malloc(n);
#endif
    if (reinterpret_cast<uintptr_t>(p) > kStorePointerMask + 1 - n) [[unlikely]] {
        free_sized(p, n);
        return nullptr;
    }
    return p;
}

// ---- zeroed tables -----------------------------------------------------------------------------
// calloc takes a large block from the allocator's stock like malloc, but it does not write zeros: it
// gives the pages back to the kernel and takes fresh ones. That is a system call, a TLB flush on every
// worker and a fault per page, many times what the zeros cost, and a collection that is built and thrown
// away again and again paid it for every table on the way. So a table that fits the own cache of a core is
// zeroed here; its lines are then where the members that move in are written. A larger one stays with the
// kernel: its zeros would push out what the core works with, and stop it for as long as they take.
// Until boot() knows the cache, and on a machine that does not name it, the smallest that cores have.
inline std::atomic<size_t> zeroed_here_bytes{256 * 1024};
inline void zeroed_here_boot(uint64_t own_cache) {
    if (own_cache) zeroed_here_bytes.store(own_cache, std::memory_order_relaxed);
}
inline size_t own_cache_bytes() { return zeroed_here_bytes.load(std::memory_order_relaxed); }
inline void* alloc_zeroed(size_t count, size_t width) {
    if (width && count > SIZE_MAX / width) return nullptr;
    const size_t bytes = count * width;
    if (bytes > own_cache_bytes()) return std::calloc(count, width);
    void* p = std::malloc(bytes);
    if (p) std::memset(p, 0, bytes);
    return p;
}

// ---- per-thread arena --------------------------------------------------------------------------
// Worker startup calls after pinning to bind the calling thread's arena. Returns false on either
// mallctl failure, or without jemalloc; it does not roll back an arena already created.
// Production callers ignore the result; failure only loses arena isolation.
inline bool bind_thread_arena() {
#if defined(TOMO_JEMALLOC)
    unsigned arena = 0;
    size_t sz = sizeof(arena);
    if (mallctl("arenas.create", &arena, &sz, nullptr, 0) != 0) return false;
    if (mallctl("thread.arena", nullptr, nullptr, &arena, sizeof(arena)) != 0) return false;
    return true;
#else
    return false;
#endif
}

// ---- memory that was freed ---------------------------------------------------------------------
// The allocator keeps freed pages for the next request and gives back to the system what was not used
// again within `dirty_decay_ms` (10 seconds), a part at a time. But it looks at the clock only while
// somebody allocates and frees in that arena. So what the workers had freed last stayed resident for as
// long as nobody asked them for anything, after a mass expiry for good.
// Whoever has freed memory looks after it now until it has gone back, on the beat of its cron, which
// does not rest before (IoLoop::upkeep_left). It has the allocator look at the clock for its own arena,
// and for those whose worker is at rest: what a worker frees can lie there, as when a shard has moved.
class ArenaDecay {
public:
    // On the thread whose arena it is, behind bind_thread_arena().
    void bind() {
#if defined(TOMO_JEMALLOC)
        if (own_) return;
        unsigned arena = 0;
        ssize_t decay_ms = 0;
        size_t size = sizeof(arena), parts = 3;
        if (mallctl("thread.arena", &arena, &size, nullptr, 0)) return;
        if (mallctlnametomib("arena.0.dirty_decay_ms", look_, &parts)) return;
        look_[1] = arena;
        size = sizeof(decay_ms);
        // 0: given back at once. -1: never.
        if (mallctlbymib(look_, parts, &decay_ms, &size, nullptr, 0) || decay_ms <= 0) return;
        parts = 3;
        if (mallctlnametomib("arena.0.decay", look_, &parts)) return;
        size = sizeof(freed_);
        if (mallctl("thread.deallocatedp", &freed_, &size, nullptr, 0)) return;
        decay_ms_ = uint64_t(decay_ms);
        // The arenas last as long as the process, and so do these.
        own_ = new (std::nothrow) Arena{arena, all_.load(std::memory_order_relaxed)};
        while (own_ && !all_.compare_exchange_weak(own_->next, own_, std::memory_order_release,
                                                   std::memory_order_relaxed)) {
        }
#endif
    }
    void beat(uint64_t now_ms, uint64_t beat_ms) {
        if (!own_) return;
        if (const uint64_t freed = *freed_; freed != seen_) {
            seen_ = freed;
            // The allocator counts a page from the first look behind its release, in steps of its own. That
            // look and the last one can each be two beats late in an arena whose worker has gone to rest.
            until_ms_ = now_ms + decay_ms_ + 2 * (decay_ms_ / kSteps + 1) + 4 * beat_ms;
        } else if (!until_ms_)
            return;
        for (Arena* a = all_.load(std::memory_order_acquire); a; a = a->next) {
            uint64_t last = a->looked_ms.load(std::memory_order_relaxed);
            if (a != own_ &&
                (now_ms < last + 2 * beat_ms ||
                 !a->looked_ms.compare_exchange_strong(last, now_ms, std::memory_order_relaxed)))
                continue;
            if (a == own_) a->looked_ms.store(now_ms, std::memory_order_relaxed);
#if defined(TOMO_JEMALLOC)
            look_[1] = a->index;
            (void)mallctlbymib(look_, 3, nullptr, nullptr, nullptr, 0);
#endif
        }
        if (now_ms >= until_ms_) until_ms_ = 0;
    }
    // Memory that this worker has freed has not all gone back.
    bool left() const { return own_ && (until_ms_ || *freed_ != seen_); }

private:
    struct Arena {
        size_t index;
        Arena* next;
        // When somebody last had the allocator look at it. Written once per beat.
        alignas(64) std::atomic<uint64_t> looked_ms{0};
    };
    // In how many steps jemalloc divides the decay time (its SMOOTHSTEP_NSTEPS).
    static constexpr uint64_t kSteps = 200;
    inline static std::atomic<Arena*> all_{nullptr};
    Arena* own_ = nullptr;
    const uint64_t* freed_ = nullptr;  // jemalloc's count of the bytes that this thread has freed
    uint64_t seen_ = 0, until_ms_ = 0, decay_ms_ = 0;
    [[maybe_unused]] size_t look_[3] = {};
};

inline const char* alloc_backend() {
#if defined(TOMO_JEMALLOC)
    return "jemalloc";
#else
    return "libc-malloc";
#endif
}

}  // namespace tomo
