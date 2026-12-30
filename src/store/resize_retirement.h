// resize_retirement.h — table-retirement records and the owner's deferred FIFO, included by
// read_local_reclaim.h and used by FlatStore and ReadLocalDeferredQueue.
// A resize reserves its retirement record before publishing a second table. Completion can
// therefore unlink the old table without allocation or a wait for the object-retirement ring.
// Records follow their store until handoff, then belong only to the retiring owner's QSBR FIFO.
#pragma once
#include <cstdint>
#include <cstdlib>

namespace tomo {

// The owner initializes a pair once and retires it with the first table
// detached from that pair. Normally this is the source. During a snapshot
// the destination can be replaced repeatedly while the source stays frozen.
struct ReadLocalTable {
    const uint64_t* slots;
    uint32_t cap;
    uint32_t mask;
};
struct ReadLocalTopology {
    ReadLocalTable tables[2];
};

// Owns table once handed to ResizeRetireQueue; its destructor frees that table. Before handoff
// FlatStore owns the record with table null. The record must not be copied or freed while queued.
struct ResizeRetirement {
    uint64_t* table = nullptr;
    uint64_t stamp = 0;
    ResizeRetirement* next = nullptr;
    ReadLocalTopology lookup{};
    ~ResizeRetirement() { std::free(table); }
};

// Takes ownership of records/tables without allocating. The accepting physical owner pushes
// nondecreasing stamps and drains below a caller-proven grace floor; no atomics establish grace
// here. head_stamp requires a nonempty queue. drain_all/destruction require reader quiescence
// (including post-join shutdown), since they bypass stamps. No bounded-capacity refusal or wait.
class ResizeRetireQueue {
public:
    ~ResizeRetireQueue() { drain_all(); }
    bool empty() const { return head_ == nullptr; }
    uint32_t size() const { return count_; }
    uint64_t head_stamp() const { return head_->stamp; }

    void push(ResizeRetirement* record, uint64_t* table, uint64_t stamp) {
        record->table = table;
        record->stamp = stamp;
        record->next = nullptr;
        if (tail_)
            tail_->next = record;
        else
            head_ = record;
        tail_ = record;
        count_++;
    }

    uint32_t drain_below(uint64_t floor) {
        uint32_t drained = 0;
        while (head_ && head_->stamp < floor) {
            pop();
            drained++;
        }
        return drained;
    }
    uint32_t drain_all() {
        const uint32_t drained = count_;
        while (head_) pop();
        return drained;
    }

private:
    void pop() {
        ResizeRetirement* retired = head_;
        head_ = retired->next;
        if (!head_) tail_ = nullptr;
        count_--;
        delete retired;
    }
    ResizeRetirement* head_ = nullptr;
    ResizeRetirement* tail_ = nullptr;
    uint32_t count_ = 0;
};

}  // namespace tomo
