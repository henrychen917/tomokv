// What a producer of a storage stream has in memory: the line of frames of a shard, and the account
// that they are charged to. The rules of waiting are in storage_io.h.
#pragma once
#include "../core/round.h"
#include "../core/signal.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>

namespace tomo::storage {

// What a stream has in memory: from the moment a frame is complete until its last reference is
// gone, also across a runtime disable with late device buffers. The same bytes change hands from
// producer to channel to writer without a copy, so they are charged once.
//
// The limit is a budget, not a wall. What is charged here is allocated already and belongs to a
// write that has happened, or to the old value of one that is about to: the account cannot refuse
// it. It answers a different question, asked before new work is taken: is there room for more
// (full)? The budget follows the machine: whoever asks reads it again, unless that would cost
// more than a hundredth of the time since the last reading. The hundredth is a share of the time of
// an owner that is being held up by its writer. It says how fresh the answer is on this machine
// (some milliseconds), and nothing about how much memory or how fast a device there is.
struct Account {
    explicit Account(uint64_t limit) : limit(limit) {}
    std::atomic<uint64_t> limit;
    std::atomic<uint64_t> used{0}, peak{0};
    std::atomic<uint64_t> read_at{0}, read_cost{0};  // nanoseconds

    // Nothing in memory is never too much, also when the budget is zero (Limits::derive).
    bool over() const {
        const uint64_t now = used.load(std::memory_order_relaxed);
        return now && now >= limit.load(std::memory_order_relaxed);
    }
    template<class Budget>
    bool full(Budget budget) {
        const uint64_t now = now_ns(), cost = read_cost.load(std::memory_order_relaxed);
        uint64_t last = read_at.load(std::memory_order_relaxed);
        if (now - last >= rounds::multiply<uint64_t>(cost, 100) &&
            read_at.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
            limit.store(budget(used.load(std::memory_order_relaxed)), std::memory_order_relaxed);
            read_cost.store(now_ns() - now, std::memory_order_relaxed);
        }
        return over();
    }
};

class Charge {
    std::shared_ptr<Account> account_;
    uint64_t bytes_ = 0;
public:
    Charge() = default;
    Charge(const Charge&) = delete;
    Charge& operator=(const Charge&) = delete;
    ~Charge() {
        if (account_) account_->used.fetch_sub(bytes_, std::memory_order_relaxed);
    }
    // What the holder has allocated by now. A later call names the new size, the difference moves.
    // Returns the whole stream's sum, if it has grown.
    uint64_t set(const std::shared_ptr<Account>& account, uint64_t bytes) {
        uint64_t used = 0;
        if (!account_) account_ = account;
        if (bytes > bytes_) {
            const uint64_t more = bytes - bytes_;
            used = account_->used.fetch_add(more, std::memory_order_relaxed) + more;
            auto peak = account_->peak.load(std::memory_order_relaxed);
            while (peak < used &&
                   !account_->peak.compare_exchange_weak(peak, used, std::memory_order_relaxed)) {}
        } else if (bytes < bytes_) {
            account_->used.fetch_sub(bytes_ - bytes, std::memory_order_relaxed);
        }
        bytes_ = bytes;
        return used;
    }
    uint64_t bytes() const { return bytes_; }
};

// The frames of one shard that its channel has not taken yet, oldest first. A unit is one frame, or
// all frames of a record larger than one: the first owns the others (Chunk::next) and they travel
// together. Both ends are at hand in constant time, whatever has piled up behind a slow device. The
// first unit knows the last one (Chunk::last), so that a line is one pointer: it lives in FlatStore,
// whose layout is pinned.
template<class Chunk>
class Line {
    std::unique_ptr<Chunk> head_;
public:
    Line() = default;
    Line(Line&&) = default;
    Line& operator=(Line&&) = delete;
    ~Line() { clear(); }
    bool empty() const { return !head_; }
    const Chunk* front() const { return head_.get(); }
    Chunk* front() { return head_.get(); }
    Chunk* back() { return head_ ? head_->last : nullptr; }
    void push(std::unique_ptr<Chunk> unit) {
        Chunk* const added = unit.get();
        if (head_)
            head_->last->after = std::move(unit);
        else
            head_ = std::move(unit);
        head_->last = added;
    }
    std::unique_ptr<Chunk> pop() {
        std::unique_ptr<Chunk> first = std::move(head_);
        if (first) {
            head_ = std::move(first->after);
            if (head_) head_->last = first->last;
        }
        return first;
    }
    // Hands the first unit to `take`. False: it was not taken, and it keeps its place.
    template<class Take>
    bool pass(Take take) {
        std::unique_ptr<Chunk> first = pop();
        if (take(first)) return true;
        Chunk* const last = head_ ? head_->last : first.get();
        first->after = std::move(head_);
        first->last = last;
        head_ = std::move(first);
        return false;
    }
    // One after the other: a long line must not be destroyed by recursion.
    void clear() {
        while (head_) head_ = std::move(head_->after);
    }
};

}  // namespace tomo::storage
