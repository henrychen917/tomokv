// stream_pending.h -- the pending rows of a consumer group and each consumer's own index of them.
//
// A group keeps ONE map of pending entries by ID: XACK and XCLAIM look an ID up in it, XPENDING,
// XAUTOCLAIM and a save walk it in ID order. A consumer's own questions (how many are mine, which
// of mine follow this ID, drop all of mine) used to walk that whole map, so XINFO CONSUMERS cost
// consumers x pending and stopped its worker for seconds. Each consumer now has an index of its
// own rows, kept by the same owner thread that keeps the map.
#pragma once

#include <cstdint>
#include <string>
#include <utility>

#include "../store/flatstore.h"
#include "../store/typeval.h"

namespace tomo {

struct StreamConsumer;
struct StreamPending;
// The nodes of two maps of a group: its consumers by name and its pending entries by ID. A map
// node never moves, also when one map hands it to another, so the rows can point at each other.
using StreamConsumerRow = std::pair<const std::string, StreamConsumer>;
using StreamPendingRow = std::pair<const StreamID, StreamPending>;

struct StreamPending {
    // Who holds the entry. XGROUP DELCONSUMER drops a consumer's rows before the consumer.
    StreamConsumerRow* consumer = nullptr;
    int64_t delivery_time = 0;
    uint64_t delivery_count = 0;
    // The row's place in its consumer's index (ConsumerPending). They mean nothing in a row that
    // is in no index, such as a staged copy.
    StreamPendingRow* up = nullptr;
    StreamPendingRow* low = nullptr;
    StreamPendingRow* high = nullptr;
};

// The pending rows of ONE consumer in ID order: a count, the first row at or after an ID, the next
// row, insert and erase, each in the logarithm of the consumer's own rows.
//
// It allocates nothing. It is a search tree threaded through the rows of the group's map by the
// three links above; a row is 96 bytes with them and 80 without, where a second map of IDs would
// have cost 48 bytes more per pending entry and an allocation that can fail in a commit.
//
// The tree is a treap: a search tree in ID order and at the same time a heap in the order of a
// second number per row. While that number has nothing to do with the ID, the depth stays
// logarithmic whatever the order of inserts and erases; IDs arrive ascending, which is the worst
// case of a plain search tree. The number is a seeded hash of the row's own address. It needs no
// room in the row and no state, it is fixed for the row's life, and a client that chooses every
// ID still chooses neither the seed nor where the allocator puts a row.
class ConsumerPending {
public:
    using Row = StreamPendingRow;

    uint64_t size() const { return count_; }

    // `row` is in no index, and no row of this index has its ID (IDs are unique in the group).
    void insert(Row* row) {
        Row* parent = nullptr;
        Row** link = &root_;
        while (*link) {
            parent = *link;
            link = before(row->first, parent->first) ? &parent->second.low : &parent->second.high;
        }
        row->second.up = parent;
        row->second.low = row->second.high = nullptr;
        *link = row;
        const uint64_t mine = rank(row);
        while (row->second.up && mine > rank(row->second.up)) lift(row);
        ++count_;
    }

    // `row` is in this index. A row with two children sinks below the higher-ranked one until
    // it has at most one, which then takes its place.
    void erase(Row* row) {
        while (row->second.low && row->second.high)
            lift(rank(row->second.low) > rank(row->second.high) ? row->second.low
                                                                : row->second.high);
        Row* child = row->second.low ? row->second.low : row->second.high;
        Row* parent = row->second.up;
        if (child) child->second.up = parent;
        if (!parent)
            root_ = child;
        else if (parent->second.low == row)
            parent->second.low = child;
        else
            parent->second.high = child;
        row->second.up = row->second.low = row->second.high = nullptr;
        --count_;
    }

    Row* first() const {
        Row* row = root_;
        while (row && row->second.low) row = row->second.low;
        return row;
    }

    // The first row whose ID is not below `id`; null when there is none.
    Row* from(const StreamID& id) const {
        Row* found = nullptr;
        for (Row* row = root_; row;) {
            if (before(row->first, id)) {
                row = row->second.high;
            } else {
                found = row;
                row = row->second.low;
            }
        }
        return found;
    }

    // The first row whose ID is above `id`; null when there is none.
    Row* after(const StreamID& id) const {
        Row* found = nullptr;
        for (Row* row = root_; row;) {
            if (before(id, row->first)) {
                found = row;
                row = row->second.low;
            } else {
                row = row->second.high;
            }
        }
        return found;
    }

    // The row that follows `row` in ID order; null after the last.
    static Row* next(Row* row) {
        if (Row* below = row->second.high) {
            while (below->second.low) below = below->second.low;
            return below;
        }
        Row* parent = row->second.up;
        while (parent && parent->second.high == row) {
            row = parent;
            parent = parent->second.up;
        }
        return parent;
    }

    // For tests: the root, to check the shape from outside.
    const Row* root() const { return root_; }
    static uint64_t rank(const Row* row) {
        return mix64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(row)) ^ g_hash_seed);
    }

private:
    static bool before(const StreamID& a, const StreamID& b) {
        return a.ms != b.ms ? a.ms < b.ms : a.seq < b.seq;
    }

    // `row` takes the place of its parent, which becomes its child on the other side. The order
    // of IDs is the same before and after.
    void lift(Row* row) {
        Row* parent = row->second.up;
        Row* above = parent->second.up;
        if (parent->second.low == row) {
            Row* inner = row->second.high;
            parent->second.low = inner;
            if (inner) inner->second.up = parent;
            row->second.high = parent;
        } else {
            Row* inner = row->second.low;
            parent->second.high = inner;
            if (inner) inner->second.up = parent;
            row->second.low = parent;
        }
        parent->second.up = row;
        row->second.up = above;
        if (!above)
            root_ = row;
        else if (above->second.low == parent)
            above->second.low = row;
        else
            above->second.high = row;
    }

    Row* root_ = nullptr;
    uint64_t count_ = 0;
};

struct StreamConsumer {
    int64_t seen_time = -1;
    int64_t active_time = -1;
    ConsumerPending pending;
};

}  // namespace tomo
