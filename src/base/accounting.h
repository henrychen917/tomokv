// Counts that say how much there is: the bytes of a limit, connections, gauges of INFO.
//
// If one of them would go below zero, something was given back twice or was never counted. That is
// a bug, but no reason to stop the server: the abort that stood at such places took every connection
// with it, and without persistence all data, because the figure of one connection was wrong. In a
// release build the count is put to zero, the log names it, INFO counts it (accounting_errors), and
// if it belongs to a connection, that connection closes. A build for tests stops at the first error:
// make ACCOUNTING_ABORT=1, the sanitizer images, the images with test hooks and all unit fixtures.
//
// Not for counts that keep something alive, in order or whole: references, reorder slots, claims,
// open write groups, buffers that the kernel may write to. When one of those is wrong nobody knows
// what else is, and to go on could hand out freed memory or half a write. They stay std::abort().
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <type_traits>
#include <utility>

namespace tomokv_accounting {

// The main() of the release server clears this. A unit fixture has a main() of its own and keeps the
// stop, whatever objects it links.
inline bool fatal = true;
inline std::atomic<uint64_t> errors{0};

[[gnu::cold, gnu::noinline]] inline void error(const char* counter, uint64_t held, uint64_t returned) {
    errors.fetch_add(1, std::memory_order_relaxed);
    std::fprintf(stderr, "Accounting error: %s: %llu held, %llu given back. This is a bug, please report it.\n",
                 counter, static_cast<unsigned long long>(held), static_cast<unsigned long long>(returned));
    if (fatal) std::abort();
}

// `n` leaves a count that one thread writes. False: it held less, and is zero now.
[[gnu::always_inline]] inline bool take_off(uint64_t& count, uint64_t n, const char* counter) {
    if (n <= count) [[likely]] {
        count -= n;
        return true;
    }
    error(counter, std::exchange(count, 0), n);
    return false;
}

template <class T>
[[gnu::cold, gnu::noinline]] void below_zero(std::atomic<T>& count, T held, T n, const char* counter) {
    // Others may add and take meanwhile. Whoever sees it below zero puts it there.
    T now = count.load(std::memory_order_relaxed);
    while (std::make_signed_t<T>(now) < 0 &&
           !count.compare_exchange_weak(now, 0, std::memory_order_relaxed)) {}
    error(counter, std::make_signed_t<T>(held) < 0 ? 0 : held, n);
}

// The same for a count that several threads write.
template <class T>
[[gnu::always_inline]] inline bool take_off(std::atomic<T>& count, std::type_identity_t<T> n,
                                            const char* counter,
                                            std::memory_order order = std::memory_order_relaxed) {
    const T held = count.fetch_sub(n, order);
    if (std::make_signed_t<T>(held) >= std::make_signed_t<T>(n)) [[likely]] return true;
    below_zero(count, held, n, counter);
    return false;
}

}  // namespace tomokv_accounting
