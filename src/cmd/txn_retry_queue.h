#pragma once
#include "../core/cost_table.h"
#include "../core/thread.h"
#include "../net/conn.h"
#include "multi.h"
#include <atomic>
#include "../base/tomo_assert.h"
namespace tomo {
struct /* TOMO_TOOL_BIND TxnRetryQueues */ TxnRetryQueues;
struct /* TOMO_TOOL_BIND MultiOwnerRetryNode */ MultiOwnerRetryNode {
    MultiOwnerRetryNode *prev = nullptr, *next = nullptr;
    // A shard may move while its old owner still has a forwarded retry. Only
    // the named lane may read the links; foreign-owner promotion is a no-op.
    std::atomic<TxnRetryQueues*> lane{nullptr};
    Task task;
    bool fast = false;
    bool markless = false;
    uint8_t wait_reason = 255;  // owner-private, in existing node padding
    // In the alignment gap. Only this participant uses these between turns.
    uint8_t key_phase = 0;
    uint32_t key_cursor = 0;
    MultiOwnerRetryNode *ready_prev = nullptr, *ready_next = nullptr;
    TxnRetryLine* line = nullptr;  // only while standing behind an older claim
    bool runnable = false;
    bool wait_rings = false;  // whoever ends the wait rings, although wait_reason does not say so
    uint32_t key_hint = 0;    // preserve duplicate notification order across slices
    cost::Ticket measured;    // the time of the steps so far, if this fragment is measured
    ~MultiOwnerRetryNode() { TOMO_ASSERT(!lane.load(std::memory_order_relaxed)); }
};
struct TxnRetryQueues {
    MultiOwnerRetryNode *fast_head = nullptr, *fast_tail = nullptr;
    MultiOwnerRetryNode *rotation_head = nullptr, *rotation_tail = nullptr;
    uint32_t count = 0, fast_count = 0;  // polled nodes only
    // Keep every ordinary ExLoop field at its PRE offset (std::deque<Task>).
    MultiOwnerRetryNode *ready_head = nullptr, *ready_tail = nullptr;
    uint32_t markless_count = 0;
    uint32_t in_line : 24 = 0;  // not polled: they stand in `lines`
    bool chaining = false;
    TxnRetryLine* lines = nullptr;
    MultiOwnerRetryNode* joined = nullptr;  // last join, for the resume ownership check
    bool empty() const { return count == 0 && !lines; }
    uint32_t standing() const { return count + in_line; }

    // Insert once in the shard's part of the list, retaining the old poll priority for
    // the first blind record. No allocation, and no search on promotion or departure.
    void stand(MultiOwnerRetryNode& node, const Task& task, bool fast, TxnRetryLine& line) {
        TOMO_ASSERT(!node.lane.load(std::memory_order_relaxed) && !node.markless);
        if (!line.head) {
            line.shard = task.shard;
            line.lane = this;
            line.next = lines;
            if (lines) lines->prev = &line;
            lines = &line;
        }
        TOMO_ASSERT(line.lane == this && line.shard == task.shard);
        node.task = task;
        node.fast = fast;
        node.line = &line;
        node.prev = line.tail;
        node.next = nullptr;
        if (line.tail)
            line.tail->next = &node;
        else
            line.head = &node;
        joined = line.tail = &node;
        ++in_line;
        node.lane.store(this, std::memory_order_release);
    }
    void /* TOMO_TOOL_BIND link */ link(MultiOwnerRetryNode& node, bool fast) {
        TOMO_ASSERT(!node.lane.load(std::memory_order_relaxed));
        auto*& head = fast ? fast_head : rotation_head;
        auto*& tail = fast ? fast_tail : rotation_tail;
        node.prev = tail;
        node.next = nullptr;
        node.fast = fast;
        if (tail)
            tail->next = &node;
        else
            head = &node;
        tail = &node;
        ++count;
        fast_count += fast;
        markless_count += node.markless;
        node.lane.store(this, std::memory_order_release);
    }
    void /* TOMO_TOOL_BIND unlink */ unlink(MultiOwnerRetryNode& node) {
        TOMO_ASSERT(node.lane.load(std::memory_order_relaxed) == this);
        auto* line = node.line;
        auto*& head = line ? line->head : node.fast ? fast_head : rotation_head;
        auto*& tail = line ? line->tail : node.fast ? fast_tail : rotation_tail;
        if (node.prev)
            node.prev->next = node.next;
        else
            head = node.next;
        if (node.next)
            node.next->prev = node.prev;
        else
            tail = node.prev;
        if (line) {
            --in_line;
            if (joined == &node) joined = nullptr;
            if (!head) {
                if (line->prev)
                    line->prev->next = line->next;
                else
                    lines = line->next;
                if (line->next) line->next->prev = line->prev;
                *line = {};
            }
            node.line = nullptr;
        } else {
            --count;
            fast_count -= node.fast;
            markless_count -= node.markless;
        }
        if (node.runnable) {
            if (node.ready_prev)
                node.ready_prev->ready_next = node.ready_next;
            else
                ready_head = node.ready_next;
            if (node.ready_next)
                node.ready_next->ready_prev = node.ready_prev;
            else
                ready_tail = node.ready_prev;
            node.ready_prev = node.ready_next = nullptr;
            node.runnable = false;
        }
        node.prev = node.next = nullptr;
        node.lane.store(nullptr, std::memory_order_release);  // last access before forwarding
    }
    void enqueue(MultiOwnerRetryNode& node, const Task& task, bool fast) {
        node.task = task;
        link(node, fast);
    }
    void poll_again(TxnRetryLine& line) {
        while (auto* node = line.head) {
            unlink(*node);
            link(*node, node->fast);
        }
    }
    void promote(MultiOwnerRetryNode& node) {
        if (node.lane.load(std::memory_order_acquire) != this || (node.fast && !node.line)) return;
        unlink(node);
        link(node, true);
    }
    void make_runnable(MultiOwnerRetryNode& node) {
        if (node.lane.load(std::memory_order_acquire) != this) return;
        promote(node);
        if (node.runnable) return;
        node.runnable = true;
        node.ready_prev = ready_tail;
        node.ready_next = nullptr;
        if (ready_tail)
            ready_tail->ready_next = &node;
        else
            ready_head = &node;
        ready_tail = &node;
    }
    void clear_runnable(MultiOwnerRetryNode& node) {
        if (node.ready_prev)
            node.ready_prev->ready_next = node.ready_next;
        else
            ready_head = node.ready_next;
        if (node.ready_next)
            node.ready_next->ready_prev = node.ready_prev;
        else
            ready_tail = node.ready_prev;
        node.ready_prev = node.ready_next = nullptr;
        node.runnable = false;
    }
    Task pop_runnable() {
        auto& node = *ready_head;
        const Task task = node.task;
        unlink(node);
        return task;
    }
    // The fast head still waits. Give it the same place and clear the same
    // hint as pop + enqueue, without giving up ownership or copying its task.
    void rotate_fast() {
        auto& node = *fast_head;
        if (node.runnable) clear_runnable(node);
        if (&node == fast_tail) return;
        fast_head = node.next;
        fast_head->prev = nullptr;
        fast_tail->next = &node;
        node.prev = fast_tail;
        node.next = nullptr;
        fast_tail = &node;
    }
    Task pop(bool fast) {
        auto& node = *(fast ? fast_head : rotation_head);
        const Task task = node.task;
        unlink(node);
        return task;
    }
};
static_assert(sizeof(TxnRetryQueues) == sizeof(std::deque<Task>));
static_assert(alignof(TxnRetryQueues) == alignof(std::deque<Task>));
// The pointer is compared only while the queue owns the task/ROB lifetime.
// Foreign-owner promotion naturally misses; forwarding still checks the gate.
inline bool txn_promote_deferred_writer(std::deque<Task>& tasks, const void* token, int32_t sid) {
    for (auto it = tasks.begin(); it != tasks.end(); ++it) {
        if (!it->client) continue;
        auto& op = it->client->rob().at(it->op_id);
        if (&op != token || (it->shard >= 0 ? it->shard : op.shard) != sid) continue;
        if (it == tasks.begin()) return false;
        std::rotate(tasks.begin(), it, it + 1);
        return true;
    }
    return false;
}
}  // namespace tomo
