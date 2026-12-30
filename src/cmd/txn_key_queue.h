#pragma once
// Owner-local claim index. Nodes live in immutable-after-publication claim slots.
#include <array>
#include "txn_key_name.h"
#include <atomic>
#include "../base/tomo_assert.h"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <vector>
namespace tomo {
class Client;
struct /* TOMO_TOOL_BIND TxnWaiter */ TxnWaiter;
struct TxnKeyQueue;
struct TxnReservation {
    const void* token = nullptr;
    std::atomic<uint64_t>* epoch = nullptr;
    std::atomic<bool>* aborted = nullptr;
    std::atomic<uint32_t>* refs = nullptr;
    Client* writer = nullptr;
    uint64_t writer_generation = 0;
    bool mutates = false;
    // Does this reservation make another unit WAIT?
    //
    // A reservation from the EXEC validate path carries an ORDERING claim: the transaction has
    // validated its WATCH on this key, so no foreign write may commit ahead of its decision.
    // A writer therefore has to wait for it, and that wait is bounded because the transaction
    // is already fanned out and decides on its own.
    //
    // A reservation from the atomic-group WRITE path carries no such claim. It exists only to
    // defer THIS group's watcher-dirtying to its own commit decision. Making it exclusive --
    // one slot per key, everybody else waits -- turned it into a cross-shard lock taken in
    // arbitrary order, and two groups that each hold a key the other needs is a wait-for cycle
    // with no timeout and no detector: tests/watchlive.py wedged 6/6 on it. Group reservations
    // now coexist on a key (the map holds a list) and block nobody.
    bool blocking = false;
    uint8_t unit_kind = 0;   // 1 EXEC, 2 read-dependent group
    uint8_t unit_mode = 0;   // TxnClaimMode
    uint8_t entry_kind = 0;  // 0 validation/dirty deferral, 1 claim, 2 writer, 3 waiter
    // A swap-containing EXEC can write the same physical key while it names
    // different logical databases. Keep the identities at each write, not
    // the mapping at reservation retirement. WATCH state is cold/heap-owned.
    std::array<uint64_t, 4> dirty_databases{};
};

struct TxnWaiter {
    TxnWaiter *prev = nullptr, *next = nullptr;
    TxnWaiter *wprev = nullptr, *wnext = nullptr;
    TxnWaiter *eprev = nullptr, *enext = nullptr;  // EXEC-only FIFO (D-F2)
    TxnReservation entry;
    TxnKeyQueue* queue = nullptr;
    bool waiting = false;
    TxnWaiter() = default;
    // Claim vectors are built/capped before publication. Copies are new claims,
    // never another owner of a linked node (retire_claims is such a copy).
    TxnWaiter(const TxnWaiter&) {}
    TxnWaiter& operator=(const TxnWaiter&) {
        TOMO_ASSERT(!queue);
        return *this;
    }
    TxnWaiter(TxnWaiter&& other) noexcept { TOMO_ASSERT(!other.queue); }
    TxnWaiter& operator=(TxnWaiter&& other) noexcept {
        TOMO_ASSERT(!queue && !other.queue);
        return *this;
    }
    ~TxnWaiter() { TOMO_ASSERT_SALT(!queue, 1); }
};
struct TxnHeld : TxnReservation {
    TxnWaiter* handle = nullptr;
    TxnHeld(const TxnReservation& r, TxnWaiter* node = nullptr) : TxnReservation(r), handle(node) {}
};

// The first holder is the uncontested case. Keep it in the slot itself.
// Only coexisting reservations (including shared reads) need a list.
class TxnHolders {
    std::optional<TxnHeld> one_;
    std::vector<TxnHeld> many_;

public:
    bool empty() const { return !one_ && many_.empty(); }
    size_t size() const { return one_ ? 1 : many_.size(); }
    const TxnHeld* begin() const { return one_ ? &*one_ : many_.data(); }
    const TxnHeld* end() const { return begin() + size(); }
    TxnHeld* begin() { return one_ ? &*one_ : many_.data(); }
    TxnHeld* end() { return begin() + size(); }
    TxnHeld& operator[](size_t i) { return begin()[i]; }
    const TxnHeld& front() const { return *begin(); }
    TxnHeld& back() { return end()[-1]; }
    void emplace_back(const TxnReservation& r, TxnWaiter* node) {
        if (empty()) {
            one_.emplace(r, node);
            return;
        }
        if (one_) {
            // Leave the first pin intact on allocation failure.
            many_.reserve(2);
            many_.push_back(*one_);
            one_.reset();
        }
        many_.emplace_back(r, node);
    }
    void erase(size_t i) {
        if (one_)
            one_.reset();
        else
            many_.erase(many_.begin() + i);
    }
    void keep(size_t n) {
        if (one_) {
            if (!n) one_.reset();
        } else {
            many_.erase(many_.begin() + n, many_.end());
        }
    }
    template <class Predicate>
    void erase_if(Predicate drop) {
        if (one_) {
            if (drop(*one_)) one_.reset();
        } else {
            std::erase_if(many_, drop);
        }
    }
};
struct TxnKeyQueue {
    TxnHolders held;
    TxnWaiter *head = nullptr, *tail = nullptr;
    TxnWaiter *whead = nullptr, *wtail = nullptr;
    TxnWaiter *ehead = nullptr, *etail = nullptr;
    std::vector<TxnReservation> marks;
    uint32_t waiters = 0;
    bool empty() const { return held.empty() && !head && marks.empty(); }
    size_t size() const { return held.size() + waiters + marks.size(); }
    const TxnReservation& front() const {
        return !held.empty() ? held.front() : head ? head->entry : marks.front();
    }
};
}  // namespace tomo
