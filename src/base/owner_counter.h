// One writer, any number of observers. A migration transfers the writer
// under the existing owner fence. Never use this for shared increments.
#pragma once
#include <atomic>
#include <cstdint>

namespace tomo {
class OwnerCounter {
    std::atomic<uint64_t> value_{0};
public:
    OwnerCounter() = default;
    OwnerCounter(const OwnerCounter& other) : value_(other.load()) {}
    OwnerCounter& operator=(const OwnerCounter& other) { return *this = other.load(); }

    uint64_t load() const { return value_.load(std::memory_order_acquire); }
    operator uint64_t() const { return load(); }
    OwnerCounter& operator=(uint64_t value) {
        value_.store(value, std::memory_order_release);
        return *this;
    }
    OwnerCounter& operator+=(uint64_t n) { return *this = load() + n; }
    OwnerCounter& operator-=(uint64_t n) { return *this = load() - n; }
    OwnerCounter& operator++() { return *this += 1; }
    OwnerCounter& operator--() { return *this -= 1; }
    uint64_t operator++(int) { auto old = load(); *this = old + 1; return old; }
    uint64_t operator--(int) { auto old = load(); *this = old - 1; return old; }
};
static_assert(sizeof(OwnerCounter) == sizeof(uint64_t));
static_assert(std::atomic<uint64_t>::is_always_lock_free);

// FlatStore also accepts caller-owned raw words for optional bindings.
inline uint64_t owner_load(const uint64_t& value) {
    return std::atomic_ref(value).load(std::memory_order_relaxed);
}
inline void owner_increment(uint64_t& value, uint64_t delta = 1) {
    std::atomic_ref(value).store(owner_load(value) + delta, std::memory_order_relaxed);
}
}  // namespace tomo
