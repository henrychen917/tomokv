#pragma once
#include "txn_key_queue.h"
#include <memory>
#include <utility>

namespace tomo {

// The owner looks up a line by physical key. Reuse vacated positions, even
// when the next command names entirely different keys. The bucket directory
// and the flat array grow together. Neither has a per-name allocation.
class TxnKeyTable {
    using Row = std::pair<TxnKeyName, TxnKeyQueue>;
    static constexpr size_t none = SIZE_MAX;
    struct Slot {
        Row row;
        size_t chain;           // next in this hash bucket
        size_t prev, next;      // live list, or free list when unoccupied
    };
    std::vector<Slot> slots_;
    std::unique_ptr<size_t[]> buckets_;
    size_t first_ = none;
    size_t free_ = none;
    size_t size_ = 0;

    size_t bucket(uint64_t hash) const {
        // Shards use low bits. As in WatchIndex, use the other half here.
        return (hash >> 32) & (slots_.size() - 1);
    }
    [[gnu::noinline]] void grow() {
        // A full table needs one more position. Doubling amortizes the
        // reindex over as many insertions as there are positions to move.
        if (size_ > slots_.max_size() / 2) throw std::bad_alloc();
        const size_t count = size_ ? size_ * 2 : 1;
        auto heads = std::make_unique_for_overwrite<size_t[]>(count);
        std::fill_n(heads.get(), count, none);
        static_assert(std::is_nothrow_move_constructible_v<Slot>);
        slots_.resize(count);
        buckets_ = std::move(heads);
        // All possible throws precede the move. These are the only pointers
        // into the array that survive one operation, all owned by this shard.
        for (size_t i = 0; i < size_; ++i) {
            auto& s = slots_[i];
            auto& head = buckets_[bucket(s.row.first.hash())];
            s.chain = std::exchange(head, i);
            auto& q = s.row.second;
            for (auto& r : q.held)
                if (r.handle) r.handle->queue = &q;
            for (auto* w = q.head; w; w = w->next) w->queue = &q;
        }
        for (size_t i = count; i-- > size_;) slots_[i].next = std::exchange(free_, i);
    }

    size_t lookup(const TxnKeyName& key) const {
        if (empty()) return none;
        for (auto i = buckets_[bucket(key.hash())]; i != none; i = slots_[i].chain) {
            const auto& name = slots_[i].row.first;
            if (name.hash() == key.hash() && name == key) return i;
        }
        return none;
    }

    template <class Item>
    struct Cursor {
        Item* data;
        size_t index;
        auto& operator*() const { return data[index].row; }
        auto* operator->() const { return &**this; }
        Cursor& operator++() {
            index = data[index].next;
            return *this;
        }
        bool operator==(const Cursor&) const = default;
    };

public:
    bool empty() const { return size_ == 0; }
    size_t size() const { return size_; }
    auto begin() { return Cursor<Slot>{slots_.data(), first_}; }
    auto end() { return Cursor<Slot>{slots_.data(), none}; }
    auto begin() const { return Cursor<const Slot>{slots_.data(), first_}; }
    auto end() const { return Cursor<const Slot>{slots_.data(), none}; }
    auto find(const TxnKeyName& key) { return Cursor<Slot>{slots_.data(), lookup(key)}; }
    auto find(const TxnKeyName& key) const { return Cursor<const Slot>{slots_.data(), lookup(key)}; }
    const TxnKeyQueue& at(const TxnKeyName& key) const {
        auto it = find(key);
        if (it == end()) std::abort();
        return it->second;
    }
    TxnKeyQueue& operator[](const TxnKeyName& key) { return open(key, false); }
    TxnKeyQueue& open(const TxnKeyName& key, bool pinned) {
        if (auto it = find(key); it != end()) {
            // A second claimant, waiter or mark can outlive the original.
            // Own the name before adding it. On OOM the old pin still holds.
            if (it->first.borrows_name()) it->first = key;
            return it->second;
        }
        if (free_ == none) grow();
        const size_t i = free_;
        auto& s = slots_[i];
        // Only a freshly placed, immediately held packed name can borrow.
        // Its owner anchor finishes the claim before it releases the bytes.
        if (pinned && !key.empty())
            s.row.first = TxnKeyName::borrowed(key.slice(), key.hash());
        else
            s.row.first = key;  // May throw before publication.
        free_ = s.next;
        s.chain = std::exchange(buckets_[bucket(key.hash())], i);
        s.prev = none;
        s.next = std::exchange(first_, i);
        if (s.next != none) slots_[s.next].prev = i;
        ++size_;
        return s.row.second;
    }
    Cursor<Slot> erase(Cursor<Slot> it) {
        auto& s = slots_[it.index];
        TOMO_ASSERT(s.row.second.empty());
        auto* link = &buckets_[bucket(s.row.first.hash())];
        while (*link != it.index) link = &slots_[*link].chain;
        *link = s.chain;
        if (s.next != none) slots_[s.next].prev = s.prev;
        (s.prev == none ? first_ : slots_[s.prev].next) = s.next;
        const auto next = s.next;
        s.next = std::exchange(free_, it.index);
        --size_;
        s.row.first = TxnKeyName{};
        return {slots_.data(), next};
    }
    void erase(const TxnKeyName& key) {
        if (auto it = find(key); it != end()) erase(it);
    }
};
}  // namespace tomo
