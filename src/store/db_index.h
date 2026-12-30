// db_index.h -- where ONE database has its keys, in the order in which a scan cursor passes them.
//
// The databases of a server share one table per shard, so a walk through the table costs the keys
// of all of them. A scan cursor is a position in the order of bit-reversed hashes; that order does
// not depend on the size of the table. This index holds the 32-bit positions of the keys of one
// database, sorted, one entry per key and nothing else: a walk asks it for the next position that
// has a key and looks into the shared table only there. A resize of the table, a replaced value
// and a shard move change no entry. See docs/design/tables-and-collections.md; FlatStore keeps and uses it.
//
// The owner of the shard alone touches it. It is never needed for a correct answer: whoever cannot
// get memory for an entry drops the whole index, and walks go through the table again.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

#include "../base/alloc.h"

namespace tomo {

// A B-tree of two levels: leaves of sorted positions, and a sorted list of the leaves. Two keys can
// have one position; both have an entry, and entries of one position are always in one leaf.
class DbIndex {
public:
    static constexpr uint64_t kEnd = uint64_t{1} << 32;  // after the last position

    DbIndex() = default;
    DbIndex(const DbIndex&) = delete;
    DbIndex& operator=(const DbIndex&) = delete;
    ~DbIndex() {
        while (release_leaf()) {
        }
    }

    // Which slots of the shard's two tables the index has seen: the keys of its database in the
    // slots of table t below seen[t] have their entries, the others have none. An index that starts
    // with the first key of its database has seen everything. One that starts later gets there by a
    // pass over the slots (FlatStore::see_slots), and by the moves of a resize.
    static constexpr uint32_t kAll = UINT32_MAX;
    uint32_t seen[2] = {kAll, kAll};
    bool complete() const { return seen[0] == kAll && seen[1] == kAll; }

    uint32_t size() const { return count_; }
    size_t bytes() const {
        size_t total = good_size(sizeof(*this)) + good_size(low_.capacity() * sizeof(uint32_t)) +
                       good_size(leaf_.capacity() * sizeof(Leaf*));
        for (const Leaf* leaf : leaf_) total += sizeof(Leaf) + leaf->room * sizeof(uint32_t);
        return total;
    }

    // False: no memory, or a leaf full of entries of one position. The index is then to be dropped.
    bool add(uint32_t position) try {
        if (leaf_.empty()) {
            low_.reserve(1);
            leaf_.reserve(1);
            Leaf* const first = resize(nullptr, kFirstBytes);
            if (!first) return false;
            low_.push_back(0);
            leaf_.push_back(first);
        }
        size_t i = leaf_of(position);
        if (leaf_[i]->count == leaf_[i]->room) {
            if (!make_room(i)) return false;
            i = leaf_of(position);
        }
        Leaf& leaf = *leaf_[i];
        uint32_t* const end = leaf.entries() + leaf.count;
        uint32_t* const at = std::lower_bound(leaf.entries(), end, position);
        std::memmove(at + 1, at, static_cast<size_t>(end - at) * sizeof(uint32_t));
        *at = position;
        ++leaf.count;
        ++count_;
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }

    // False: there is no such entry.
    bool remove(uint32_t position) {
        if (leaf_.empty()) return false;
        const size_t i = leaf_of(position);
        Leaf& leaf = *leaf_[i];
        uint32_t* const end = leaf.entries() + leaf.count;
        uint32_t* const at = std::lower_bound(leaf.entries(), end, position);
        if (at == end || *at != position) return false;
        std::memmove(at, at + 1, static_cast<size_t>(end - at - 1) * sizeof(uint32_t));
        --leaf.count;
        --count_;
        if (leaf_.size() > 1 && leaf.count < kFull / 4) join(i);
        return true;
    }

    // The first entry at or after `position`; kEnd when there is none.
    uint64_t next(uint64_t position) const {
        if (position >= kEnd || leaf_.empty()) return kEnd;
        const size_t i = leaf_of(static_cast<uint32_t>(position));
        const Leaf& leaf = *leaf_[i];
        const uint32_t* const end = leaf.entries() + leaf.count;
        const uint32_t* const at =
            std::lower_bound(leaf.entries(), end, static_cast<uint32_t>(position));
        if (at != end) return *at;
        // Only a lonely leaf can be empty.
        return i + 1 < leaf_.size() ? leaf_[i + 1]->entries()[0] : kEnd;
    }

    // With no edits during this call, seek once and read the leaves in order.
    // Equal entries never cross a leaf boundary. Visit each position with its
    // multiplicity, returning the successor on a pause and zero at the end.
    template <class Visit>
    uint32_t visit_positions(uint32_t from, Visit&& visit) const {
        if (leaf_.empty()) return 0;
        for (size_t i = leaf_of(from); i < leaf_.size(); ++i) {
            const Leaf& leaf = *leaf_[i];
            const auto* at = leaf.entries();
            const auto* end = at + leaf.count;
            if (from) at = std::lower_bound(at, end, from);
            from = 0;
            while (at != end) {
                const auto* first = at++;
                while (at != end && *at == *first) ++at;
                if (!visit(*first, static_cast<uint32_t>(at - first))) return *first + 1;
            }
        }
        return 0;
    }

    // The last entry. Not on an empty index: only a lonely leaf can be empty.
    uint32_t last() const { return leaf_.back()->entries()[leaf_.back()->count - 1]; }

    // A random entry, each as likely as any other. `below(n)` draws from [0, n). Not on an empty
    // index. A place in a random leaf is drawn as if every leaf were full, and drawn again when
    // the leaf ends before it. Neighbours that are a quarter full are joined, so that is rare.
    template <class Below>
    uint32_t draw(Below&& below) const {
        for (;;) {
            const Leaf& leaf = *leaf_[below(leaf_.size())];
            const uint64_t place = below(leaf_.size() == 1 ? leaf.count : kFull);
            if (place < leaf.count) return leaf.entries()[place];
        }
    }

    template <class Fn>
    void for_each(Fn&& fn) const {
        for (const Leaf* leaf : leaf_)
            for (uint32_t i = 0; i < leaf->count; ++i) fn(leaf->entries()[i]);
    }

    // An index of a large database is taken down one leaf at a time. False after the last one.
    bool release_leaf() {
        if (leaf_.empty()) return false;
        std::free(leaf_.back());
        leaf_.pop_back();
        low_.pop_back();
        return !leaf_.empty();
    }

    DbIndex* aside = nullptr;  // the next index that is out of use
    uint8_t database = 0;      // of an index that leads a reclaim to the keys of a flush

private:
    struct Leaf {
        uint32_t count, room;
        uint32_t* entries() { return reinterpret_cast<uint32_t*>(this + 1); }
        const uint32_t* entries() const { return reinterpret_cast<const uint32_t*>(this + 1); }
    };
    // The size of a B-tree leaf. An insert moves half a leaf, some hundred bytes, and a split of
    // the list of leaves moves an entry per 250 keys: both stay well below the cache miss that
    // finds the leaf, for any size near this one, so nothing would be gained by measuring it. The
    // first leaf starts with one cache line, for the databases that keep a few keys in a shard.
    static constexpr uint32_t kFirstBytes = 64, kLeafBytes = 1024;
    static constexpr uint32_t kFull = (kLeafBytes - sizeof(Leaf)) / sizeof(uint32_t);

    static Leaf* resize(Leaf* leaf, uint32_t bytes) {
        auto* const next = static_cast<Leaf*>(std::realloc(leaf, bytes));
        if (!next) return nullptr;
        if (!leaf) next->count = 0;
        next->room = (bytes - sizeof(Leaf)) / sizeof(uint32_t);
        return next;
    }

    // The leaf whose range holds `position`: the last one that does not begin after it.
    size_t leaf_of(uint32_t position) const {
        const auto after = std::upper_bound(low_.begin(), low_.end(), position);
        return static_cast<size_t>(after - low_.begin()) - 1;
    }

    // A lonely leaf doubles up to the full size. A full one is cut in two near the middle, where
    // the position changes.
    bool make_room(size_t i) {
        Leaf* const leaf = leaf_[i];
        if (leaf->room < kFull) {
            const uint32_t bytes = sizeof(Leaf) + leaf->room * sizeof(uint32_t);
            Leaf* const larger = resize(leaf, bytes * 2);
            if (larger) leaf_[i] = larger;
            return larger != nullptr;
        }
        const uint32_t* const at = leaf->entries();
        uint32_t cut = leaf->count / 2;
        while (cut < leaf->count && at[cut] == at[cut - 1]) ++cut;
        if (cut == leaf->count) {
            for (cut = leaf->count / 2; cut && at[cut] == at[cut - 1];) --cut;
            if (!cut) return false;
        }
        low_.reserve(low_.size() + 1);
        leaf_.reserve(leaf_.size() + 1);
        Leaf* const upper = resize(nullptr, kLeafBytes);
        if (!upper) return false;
        upper->count = leaf->count - cut;
        std::memcpy(upper->entries(), at + cut, upper->count * sizeof(uint32_t));
        low_.insert(low_.begin() + static_cast<ptrdiff_t>(i) + 1, at[cut]);
        leaf_.insert(leaf_.begin() + static_cast<ptrdiff_t>(i) + 1, upper);
        leaf->count = cut;
        return true;
    }

    // Leaf i has become small. It takes in, or goes into, a neighbour if the two then leave half a
    // leaf free: the next few inserts must not cut it again. An empty leaf always goes.
    void join(size_t i) {
        const size_t left = i + 1 < leaf_.size() ? i : i - 1, right = left + 1;
        Leaf& into = *leaf_[left];
        Leaf& from = *leaf_[right];
        if (into.count && from.count && into.count + from.count > kFull / 2) return;
        if (!into.count && from.count) {
            // The range of the empty leaf goes to the one after it.
            std::free(leaf_[left]);
            leaf_[left] = leaf_[right];
        } else {
            std::memcpy(into.entries() + into.count, from.entries(), from.count * sizeof(uint32_t));
            into.count += from.count;
            std::free(leaf_[right]);
        }
        leaf_.erase(leaf_.begin() + static_cast<ptrdiff_t>(right));
        low_.erase(low_.begin() + static_cast<ptrdiff_t>(right));
    }

    // low_[i] is where the range of leaf_[i] begins; low_[0] is 0.
    std::vector<uint32_t> low_;
    std::vector<Leaf*> leaf_;
    uint32_t count_ = 0;
};

}  // namespace tomo
