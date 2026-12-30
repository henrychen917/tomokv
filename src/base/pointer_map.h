// Records of one thread, found by the address of what they belong to. It is for look-ups that
// happen several times per command: the table of positions is small, and no entry is an allocation
// of its own. Insertion and removal may move entries, so keep no reference across either.
#pragma once
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

namespace tomo {

template <class T>
class PointerMap {
public:
    struct Entry {
        const void* first;
        [[no_unique_address]] T second;
    };
    // An entry on its way between two maps.
    class node_type {
        friend class PointerMap;
        Entry entry_{};

    public:
        bool empty() const { return !entry_.first; }
        T& mapped() { return entry_.second; }
    };
    using iterator = Entry*;
    using const_iterator = const Entry*;

    size_t size() const { return entries_.size(); }
    bool empty() const { return entries_.empty(); }
    iterator begin() { return entries_.data(); }
    iterator end() { return entries_.data() + entries_.size(); }
    const_iterator begin() const { return entries_.data(); }
    const_iterator end() const { return entries_.data() + entries_.size(); }

    iterator find(const void* key) { return begin() + position(key); }
    const_iterator find(const void* key) const { return begin() + position(key); }
    bool contains(const void* key) const { return position(key) != size(); }
    T& at(const void* key) {
        const auto it = find(key);
        if (it == end()) throw std::out_of_range("PointerMap::at");
        return it->second;
    }

    std::pair<iterator, bool> try_emplace(const void* key, T value = {}) {
        if (const auto it = find(key); it != end()) return {it, false};
        reserve(size() + 1);
        entries_.push_back({key, std::move(value)});
        slots_[free_slot(slots_, key)] = static_cast<uint32_t>(size());
        return {end() - 1, true};
    }
    T& operator[](const void* key) { return try_emplace(key).first->second; }

    size_t erase(const void* key) {
        const size_t at = position(key);
        if (at == size()) return 0;
        remove(at);
        return 1;
    }
    node_type extract(const void* key) {
        node_type node;
        if (const size_t at = position(key); at != size()) {
            node.entry_ = std::move(entries_[at]);
            remove(at);
        }
        return node;
    }
    struct Insertion {
        iterator position;
        bool inserted;
    };
    Insertion insert(node_type&& node) {
        const auto [it, inserted] = try_emplace(node.entry_.first, std::move(node.entry_.second));
        if (inserted) node.entry_.first = nullptr;
        return {it, inserted};
    }

    // At most every second slot is taken.
    void reserve(size_t n) {
        if (slots_.size() >= 2 * n) return;
        std::vector<uint32_t> slots(std::bit_ceil(std::max<size_t>(16, 2 * n)));
        entries_.reserve(slots.size() / 2);
        for (size_t i = 0; i < size(); ++i)
            slots[free_slot(slots, entries_[i].first)] = static_cast<uint32_t>(i + 1);
        slots_ = std::move(slots);
    }
    void clear() {
        entries_.clear();
        std::fill(slots_.begin(), slots_.end(), 0u);
    }
    void swap(PointerMap& other) noexcept {
        entries_.swap(other.entries_);
        slots_.swap(other.slots_);
    }

private:
    using Slots = std::vector<uint32_t>;  // position + 1, or 0; a power of two, probed in order

    static size_t home(const Slots& slots, const void* key) {
        return (reinterpret_cast<uintptr_t>(key) >> 4) * 0x9E3779B97F4A7C15u >>
               (64 - std::countr_zero(slots.size()));
    }
    static size_t free_slot(const Slots& slots, const void* key) {
        size_t slot = home(slots, key);
        while (slots[slot]) slot = (slot + 1) & (slots.size() - 1);
        return slot;
    }
    size_t slot_of(size_t at) const {
        size_t slot = home(slots_, entries_[at].first);
        while (slots_[slot] != at + 1) slot = (slot + 1) & (slots_.size() - 1);
        return slot;
    }
    size_t position(const void* key) const {
        if (entries_.empty()) return 0;
        for (size_t slot = home(slots_, key); slots_[slot]; slot = (slot + 1) & (slots_.size() - 1))
            if (entries_[slots_[slot] - 1].first == key) return slots_[slot] - 1;
        return size();
    }
    void remove(size_t at) {
        const size_t mask = slots_.size() - 1;
        size_t hole = slot_of(at);
        // Whoever was pushed past the hole moves up, so that no search ends too early.
        for (size_t slot = (hole + 1) & mask; slots_[slot]; slot = (slot + 1) & mask) {
            const size_t from = home(slots_, entries_[slots_[slot] - 1].first);
            if (((slot - from) & mask) < ((slot - hole) & mask)) continue;
            slots_[hole] = slots_[slot];
            hole = slot;
        }
        slots_[hole] = 0;
        // The last entry takes the place that has become free.
        if (const size_t last = size() - 1; at != last) {
            slots_[slot_of(last)] = static_cast<uint32_t>(at + 1);
            entries_[at] = std::move(entries_[last]);
        }
        entries_.pop_back();
    }

    std::vector<Entry> entries_;
    Slots slots_;
};

class PointerSet {
    struct None {};
    PointerMap<None> map_;

public:
    bool empty() const { return map_.empty(); }
    size_t size() const { return map_.size(); }
    bool contains(const void* key) const { return map_.contains(key); }
    void insert(const void* key) { map_.try_emplace(key); }
    void erase(const void* key) { map_.erase(key); }
    void clear() { map_.clear(); }
};

}  // namespace tomo
