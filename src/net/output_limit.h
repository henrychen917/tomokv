// Output has two different units. A borrowed payload pins existing storage and
// has a wire length. Only newly allocated storage consumes allocation credit.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <malloc.h>
#include <string>
#include <new>
#include "../base/accounting.h"
#include "../base/alloc.h"
#include "memory_room.h"
#include "reply_shortage.h"

namespace tomo::output_limit {

// Called after discovery, before worker creation.
template <class Facts>
void boot(const Facts& f, const char* fixture = nullptr) {
    memory_room::system.open(f, fixture ? fixture : "");
    follow(memory_room::system.now());
}

// On every beat of the client cron, by the worker that comes to it first.
inline std::atomic<uint64_t> next_reading_ms{0};
inline void beat(uint64_t now_ms, uint64_t period_ms, uint64_t connections) {
    uint64_t due = next_reading_ms.load(std::memory_order_relaxed);
    if (now_ms < due || !memory_room::system.opened() ||
        !next_reading_ms.compare_exchange_strong(due, now_ms + period_ms, std::memory_order_relaxed))
        return;
    const uint64_t can_give = memory_room::system.now();
    follow(can_give);
    shortage.relief(can_give);
    memory_room::share(can_give, connections);
}

// Each thread keeps a small part of the storage credit at hand. Workers would otherwise meet on one
// line for every reply that does not fit its slot. All parts together are a small share of the whole.
struct LocalCredit {
    uint64_t spare = 0;
    static uint64_t step() { return storage.capacity.load(std::memory_order_relaxed) >> 14; }
    // `ask`: the reading may be old, and others may have to go for it. Not for a working buffer.
    bool take(size_t n, bool ask = true) {
        if (n > spare) {
            const uint64_t more = n + step();
            if (storage.take(more)) spare += more;
            else if (storage.take(n) || (ask && take_now(n))) spare += n;
            else return false;
        }
        spare -= n;
        return true;
    }
    // The figure is up to a beat old. Ask again before a connection pays for it. The one that pays
    // is the largest: until it has gone, its memory is lent to whoever needs it now.
    [[gnu::cold, gnu::noinline]] static bool take_now(size_t n) {
        if (!memory_room::system.opened()) return false;
        if (!shortage.round.load(std::memory_order_relaxed)) {
            const uint64_t can_give = memory_room::system.now();
            follow(can_give);
            shortage.relief(can_give);
            if (storage.take(n)) return true;
        }
        return shortage.lend(n);
    }
    void give(size_t n) {
        spare += n;
        if (spare > 2 * step()) {
            storage.give(spare - step());
            spare = step();
        }
    }
};
inline constinit thread_local LocalCredit credit;
// What this thread's blocks hold (unit fixtures run on one).
inline uint64_t outstanding() { return storage.used.load(std::memory_order_relaxed) - credit.spare; }

inline size_t allocated(const void* p) {
    return ::malloc_usable_size(const_cast<void*>(p));
}

// The memory limit is for replies that pile up. A buffer that a command or a connection works in,
// one per slot or connection and less than a page, the least that a system gives or takes, has room
// in any case: `working` says so. Without this a system that reports nothing available closed every
// connection that asked for a hundred bytes, and kept the one that held all the memory.
inline const size_t kWorkingBuffer = ::getpagesize();
[[gnu::noinline]] inline void* allocate(size_t n, bool working = false) {
    if (!n || n > PTRDIFF_MAX) return nullptr;
    const size_t bytes = good_size(n);
    const bool small = working && n <= kWorkingBuffer;
    if (!credit.take(bytes, !small)) {
        if (!small) return nullptr;
        // Nobody has to go for it, so it is not lent: the limit makes room.
        storage.capacity.fetch_add(bytes, std::memory_order_relaxed);
        storage.used.fetch_add(bytes, std::memory_order_relaxed);
    }
    void* p = std::malloc(n);
#if defined(TOMO_JEMALLOC)
    if (!p) credit.give(bytes);  // a block has the size of its class (good_size_matches_allocator)
#else
    const size_t actual = p ? allocated(p) : 0;
    if (actual > bytes && !credit.take(actual - bytes)) {
        std::free(p);
        p = nullptr;
    }
    if (!p || actual < bytes) credit.give(p ? bytes - actual : bytes);
#endif
    return p;
}
inline void free_block(const void* p) {
    const size_t bytes = allocated(p);
    std::free(const_cast<void*>(p));
    credit.give(bytes);
}
// The caller knows what it asked for.
inline void free_block(const void* p, [[maybe_unused]] size_t asked) {
#if defined(TOMO_JEMALLOC)
    const size_t bytes = good_size(asked);
    sdallocx(const_cast<void*>(p), bytes, 0);
    credit.give(bytes);
#else
    free_block(p);
#endif
}

// Deferred pushes can outlive many complete ROB windows. Reserve their
// capacity (including spare bytes) through the same allocator as spill.
template <typename T>
struct Allocator {
    using value_type = T;
    T* allocate(size_t count) {
        if (count > PTRDIFF_MAX / sizeof(T)) throw std::bad_alloc();
        auto* p = static_cast<T*>(output_limit::allocate(count * sizeof(T)));
        if (!p) throw std::bad_alloc();
        return p;
    }
    void deallocate(T* ptr, size_t) { free_block(ptr); }
    bool operator==(const Allocator&) const = default;
};
using Frame = std::basic_string<char, std::char_traits<char>, Allocator<char>>;
inline size_t frame_heap(const Frame& frame) {
    return frame.capacity() > Frame{}.capacity() ? allocated(frame.data()) : 0;
}

// A push frame that waits for earlier replies, with the receipt for what its connection was charged.
// That is what goes back, whatever has become of the bytes meanwhile.
struct HeldFrame {
    Frame bytes;
    // std::bad_alloc: nothing was appended, and nothing charged.
    template <class C>
    void append(C& client, const char* a, size_t an, const char* b = nullptr, size_t bn = 0) {
        if (an > bytes.max_size() - bytes.size() || bn > bytes.max_size() - bytes.size() - an)
            throw std::bad_alloc();
        bytes.reserve(bytes.size() + an + bn);
        bytes.append(a, an);
        if (bn) bytes.append(b, bn);
        const size_t heap = frame_heap(bytes);
        client.hold_push(an + bn, heap - heap_);
        charged_ += an + bn;
        heap_ = heap;
    }
    template <class C>
    void release(C& client) {
        client.release_push(std::exchange(charged_, 0), std::exchange(heap_, 0));
    }

private:
    size_t charged_ = 0, heap_ = 0;
};

// What of a connection's output the limits do not count: Redis's PROTO_REPLY_CHUNK_BYTES.
inline constexpr uint64_t kUncounted = 16 * 1024;

// A connection has one IO owner, and up to one builder per ROB slot. Only
// builders on a finite hard limit share the atomic debit. The IO subtotal
// changes at staging boundaries, never when a frame just changes location.
//
// Every byte is charged once and given back once, by the way the numbers travel:
// - The sink of a reply takes, and writes down in the op what it took (Op::receipt). Only that
//   amount moves on to `settled` or comes back, never the size of a buffer. Nobody but the sink
//   can write reply bytes (ReplyBytes in op.h), so none go out that were not taken.
// - `settled` is always set to the total of what the connection has staged (settle), as a figure
//   of its state and not as the sum of events.
// So `charged` is `settled` and the receipts of the replies under way, and cannot fall below.
struct Account {
    std::atomic<uint64_t> charged{0};
    std::atomic<uint64_t> hard{0};
    uint64_t settled = 0;
    uint64_t soft = 0;
    uint64_t held = 0;
    uint32_t tls = 0;
    // Why nothing more is granted: a grant over the limit, or a count that was wrong.
    static constexpr uint8_t kLimit = 1, kBroken = 2;
    std::atomic<uint8_t> refused{0};
    bool reported = false;
    bool timing = false;
    bool more_input = false;

    bool take(size_t n) {
        uint64_t old = charged.load(std::memory_order_relaxed);
        do {
            const uint64_t cap = hard.load(std::memory_order_relaxed);
            if (refused.load(std::memory_order_relaxed) || n > UINT64_MAX - old ||
                (cap && (n >= cap || old >= cap - n))) {
                refused.fetch_or(kLimit, std::memory_order_release);
                return false;
            }
        } while (!charged.compare_exchange_weak(old, old + n, std::memory_order_relaxed));
        return true;
    }
    void give(size_t n) {
        if (n && !tomokv_accounting::take_off(charged, n, "unsent reply bytes of a client")) broken();
    }
    // A count of this connection was wrong. It closes at its next visit (client_obuf_check).
    void broken() { refused.fetch_or(kBroken, std::memory_order_release); }
    void settle(uint64_t bytes) {
        if (bytes > settled) charged.fetch_add(bytes - settled, std::memory_order_relaxed);
        else give(settled - bytes);
        settled = bytes;
    }
};
static_assert(sizeof(Account) == 48);

} // namespace tomo::output_limit
